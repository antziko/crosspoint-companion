"""Share immutable built-in font tables and compact their glyph records.

Also emits builtin_font_check::FACES: per face, the glyph count, bitmap size and an FNV-1a
fingerprint of the original full glyph records, so the firmware can prove on the device that
the compact records expand back exactly (src/util/BuiltinFontCheck).
"""

import argparse
import hashlib
from pathlib import Path
import re
import tempfile

# Match fontconvert.py's static arrays, not arbitrary C++ objects. Keep the
# declared element type and the entire normalized initializer in the key.
TABLE = re.compile(
    r"^static const (EpdUnicodeInterval|EpdLigaturePair|(?:u?int(?:8|16)_t)) "
    r"(\w+(?:Intervals|Kern(?:Left|Right)(?:Codepoints|ClassIds)|"
    r"KernRowOffsets|KernSparse(?:Cols|Values)|LigaturePairs))"
    r"\[\] = \{\n(.*?)^\};",
    re.MULTILINE | re.DOTALL,
)
FACE_INCLUDE = re.compile(r"^#include <builtinFonts/(\w+\.h)>$", re.MULTILINE)
COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)


GLYPHS = re.compile(r"^static const EpdGlyph (\w+Glyphs)\[\] = \{\n(.*?)^\};", re.M | re.S)
GLYPH_ROW = re.compile(r"\s*\{\s*(-?\d+(?:,\s*-?\d+){6})\s*\},\s*(?://[^\n]*)?")
DESCRIPTOR = re.compile(r"^(static (?:constexpr|const) EpdFontData \w+ = )\{\n(.*?)^\};", re.M | re.S)


def compact_glyphs(name, face):
    glyphs = GLYPHS.search(face)
    if not glyphs:
        return face
    descriptor = DESCRIPTOR.search(face)
    fields = [field.strip() for field in COMMENT.sub("", descriptor[2]).split(",")] if descriptor else []
    if len(fields) < 8 or fields[1] != glyphs[1] or fields[7] not in ("true", "false"):
        raise ValueError(f"{name}: unrecognized built-in font descriptor")
    per_byte = 4 if fields[7] == "true" else 8
    rows = []
    for line in glyphs[2].splitlines():
        match = GLYPH_ROW.fullmatch(line)
        if not match:
            raise ValueError(f"{name}: invalid glyph record: {line}")
        w, h, advance, left, top, length, offset = map(int, match[1].split(","))
        if not (0 <= w <= 255 and 0 <= h <= 255 and 0 <= advance <= 65535
                and -128 <= left <= 127 and -128 <= top <= 127 and 0 <= offset <= 65535
                and length == (w * h + per_byte - 1) // per_byte):
            # Future larger faces can still use the original full-width representation.
            return face
        rows.append(f"    {{ {w}, {h}, {advance}, {left}, {top}, {offset} }},")
    compact = f"static const EpdBuiltinGlyph {glyphs[1]}[] = {{\n" + "\n".join(rows) + "\n};"
    fields_text = descriptor[2].replace(glyphs[1] + ",", "nullptr,", 1)
    wrapped = f"{descriptor[1]}withBuiltinGlyphs({{\n{fields_text}}}, {glyphs[1]});"
    return face.replace(glyphs[0], compact).replace(descriptor[0], wrapped)


DESCRIPTOR_NAME = re.compile(r"^static (?:constexpr|const) EpdFontData (\w+) = ", re.M)
BITMAP_SIZE = re.compile(r"^static const uint8_t \w+Bitmaps\[(\d+)\]", re.M)


def glyph_fingerprint(glyph_rows):
    """FNV-1a over each record as bytes: width, height, advanceX(le16), left, top,
    dataLength(le16), dataOffset(le32). Must match BuiltinFontCheck.cpp."""
    h = 0x811C9DC5
    for w, hgt, advance, left, top, length, offset in glyph_rows:
        data = bytes([w & 0xFF, hgt & 0xFF]) + advance.to_bytes(2, "little") + bytes([left & 0xFF, top & 0xFF])
        data += length.to_bytes(2, "little") + offset.to_bytes(4, "little")
        for b in data:
            h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h


def face_check(name, face):
    """(descriptor symbol, glyph count, bitmap size, fingerprint) of the original face."""
    glyphs = GLYPHS.search(face)
    descriptor = DESCRIPTOR_NAME.search(face)
    bitmap = BITMAP_SIZE.search(face)
    if not glyphs or not descriptor or not bitmap:
        raise ValueError(f"{name}: cannot read glyphs, descriptor or bitmap size")
    rows = []
    for line in glyphs[2].splitlines():
        match = GLYPH_ROW.fullmatch(line)
        if not match:
            raise ValueError(f"{name}: invalid glyph record: {line}")
        rows.append(tuple(map(int, match[1].split(","))))
    return descriptor[1], len(rows), int(bitmap[1]), glyph_fingerprint(rows)


def write_changed(path, text):
    if not path.exists() or path.read_text(encoding="utf-8") != text:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=path.parent, delete=False
        ) as output:
            temp_path = Path(output.name)
            try:
                output.write(text)
                output.close()
                temp_path.replace(path)
            finally:
                temp_path.unlink(missing_ok=True)


def generate(source, output, compact=True):
    """Generate a profile-local aggregate and return the number of shared tables."""
    manifest = (source / "all.h").read_text(encoding="utf-8")
    names = FACE_INCLUDE.findall(manifest)
    if not names:
        raise ValueError("no built-in font faces in all.h")
    faces = {name: (source / name).read_text(encoding="utf-8") for name in names}
    tables = {}
    keys = {}

    for name, face in faces.items():
        for match in TABLE.finditer(face):
            element_type, symbol, initializer = match.groups()
            normalized = re.sub(r"\s+", "", COMMENT.sub("", initializer))
            key = element_type, normalized
            keys[name, symbol] = key
            count, _ = tables.get(key, (0, initializer))
            tables[key] = count + 1, initializer

    shared = {}
    declarations = []
    for key, (count, initializer) in sorted(tables.items()):
        if count < 2:
            continue
        element_type, normalized = key
        digest = hashlib.sha256(f"{element_type}:{normalized}".encode()).hexdigest()
        symbol = f"table_{digest[:24]}"
        shared[key] = symbol
        declarations.append(f"static const {element_type} {symbol}[] = {{\n{initializer}}};\n")

    output.mkdir(parents=True, exist_ok=True)
    write_changed(
        output / "BuiltinFontTables.generated.h",
        "#pragma once\n#include <EpdFontData.h>\n\n"
        "namespace builtin_font_tables {\n\n"
        + "\n".join(declarations)
        + "\n}  // namespace builtin_font_tables\n",
    )
    for name, face in faces.items():
        def replace(match):
            symbol = match[2]
            shared_symbol = shared.get(keys[name, symbol])
            if shared_symbol is None:
                return match[0]
            return f"static constexpr auto& {symbol} = builtin_font_tables::{shared_symbol};"

        shared_face = TABLE.sub(replace, face)
        write_changed(output / name, compact_glyphs(name, shared_face) if compact else shared_face)

    checks = []
    for name, face in faces.items():
        symbol, count, bitmap_size, fingerprint = face_check(name, face)
        checks.append(f'    {{"{symbol}", &{symbol}, {count}, {bitmap_size}, 0x{fingerprint:08X}u}},')

    manifest = FACE_INCLUDE.sub(r'#include "\1"', manifest)
    write_changed(
        output / "BuiltinFontsShared.generated.h",
        '#pragma once\n#include "BuiltinFontTables.generated.h"\n'
        + manifest.removeprefix("#pragma once\n")
        + "\n#include <BuiltinFontCheck.h>\n\nnamespace builtin_font_check {\n"
        + "static const BuiltinFontCheckFace FACES[] = {\n" + "\n".join(checks) + "\n};\n"
        + "}  // namespace builtin_font_check\n",
    )
    return len(shared)


try:
    Import("env")  # PlatformIO/SCons
except NameError:
    if __name__ == "__main__":
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("source", type=Path)
        parser.add_argument("output", type=Path)
        parser.add_argument("--no-compact", dest="compact", action="store_false",
                            help="keep full glyph records")
        args = parser.parse_args()
        print(f"Shared {generate(args.source, args.output, args.compact)} built-in font tables")
else:
    source = Path(env.subst("$PROJECT_DIR")) / "lib/EpdFont/builtinFonts"
    output = Path(env.subst("$BUILD_DIR")) / "builtin_fonts"
    # platformio.ini: custom_builtin_glyph_compaction = no keeps the full glyph records, to tell a
    # compaction bug from anything else. Table sharing stays on either way.
    compact = env.GetProjectOption("custom_builtin_glyph_compaction", "yes").strip().lower() not in ("no", "0", "false")
    generate(source, output, compact)
    print(f"Built-in glyph compaction: {'on' if compact else 'off'}")
    env.Append(CPPPATH=[str(output)], CPPDEFINES=["CROSSPOINT_PACKED_BUILTIN_FONTS"])
