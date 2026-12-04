#!/usr/bin/env python3
"""
dict_tools.py — Offline StarDict dictionary tools for CrossPoint Reader.

Subcommands:
  prep   — Pre-process a dictionary (decompress, generate offset files)
  lookup — Look up a word in a prepared dictionary
  merge  — Merge multiple StarDict dictionaries into one
  pinyin — Prefix JMdict kanji headwords with their Mandarin pinyin

Run 'python3 scripts/dictionary_tools.py <subcommand> --help' for details.
"""

import argparse
import re
import gzip
import shutil
import struct
import sys
from pathlib import Path

# ---------------------------------------------------------------------------
# .oft constants — matches StarDict cache format and DictPrepareActivity
# ---------------------------------------------------------------------------

_OFT_HEADER = b"StarDict's Cache, Version: 0.2" + b"\xc1\xd1\xa4\x51\x00\x00\x00\x00"
assert len(_OFT_HEADER) == 38
_STRIDE = 32


def _build_oft(data: bytes, skip_bytes_after_null: int) -> bytes:
    """Build .oft index bytes for .idx (skip=8) or .syn (skip=4)."""
    offsets = []
    entry_count = 0
    pos = 0
    while pos < len(data):
        null = data.index(b"\x00", pos)
        pos = null + 1 + skip_bytes_after_null
        entry_count += 1
        if entry_count % _STRIDE == 0:
            offsets.append(pos)
    offsets.append(len(data))  # sentinel: total byte size of the source file
    result = _OFT_HEADER
    for off in offsets:
        result += struct.pack("<I", off)
    return result


# ---------------------------------------------------------------------------
# .cspt constants — CrossPoint optimized index
# ---------------------------------------------------------------------------

_CSPT_MAGIC = b"CSPT"
_CSPT_VERSION = 1
_CSPT_PREFIX_LEN = 16
_CSPT_STRIDE = 16
_CSPT_HEADER_SIZE = 12
_CSPT_ENTRY_SIZE = _CSPT_PREFIX_LEN + 4  # 20 bytes


def _build_cspt(src_data: bytes, oft_data: bytes, skip_per_entry: int = 8) -> bytes:
    """Build .cspt from .idx/.syn data and matching .oft data.

    skip_per_entry: bytes after the null-terminated word in src_data
    (8 for .idx = offset+size; 4 for .syn = original_word_index).
    """
    # Parse OFT: header (38 bytes) + LE uint32 page offsets + sentinel.
    table_bytes = oft_data[len(_OFT_HEADER):]
    # Last entry is sentinel (total file size); preceding entries are page boundaries.
    num_oft_entries = len(table_bytes) // 4
    if num_oft_entries > 0:
        num_oft_entries -= 1  # exclude sentinel

    # Collect page start offsets: page 0 is implicit at byte 0,
    # remaining pages from OFT entries.
    page_offsets = [0]
    for i in range(num_oft_entries):
        off = struct.unpack_from("<I", table_bytes, i * 4)[0]
        page_offsets.append(off)

    # Walk each 32-entry page and sample entries at positions 0 and 16.
    entries = []
    for page_off in page_offsets:
        pos = page_off
        # Sub-entry 0: first word of the page.
        if pos >= len(src_data):
            break
        try:
            null = src_data.index(b"\x00", pos)
        except ValueError:
            break
        word = src_data[pos:null]
        prefix = word[:_CSPT_PREFIX_LEN].ljust(_CSPT_PREFIX_LEN, b"\x00")
        entries.append(prefix + struct.pack("<I", pos))

        # Skip 16 entries to reach sub-entry 1.
        scan_pos = pos
        for _ in range(16):
            try:
                null = src_data.index(b"\x00", scan_pos)
            except ValueError:
                scan_pos = len(src_data)
                break
            scan_pos = null + 1 + skip_per_entry
        if scan_pos >= len(src_data):
            continue
        try:
            null = src_data.index(b"\x00", scan_pos)
        except ValueError:
            continue
        word = src_data[scan_pos:null]
        prefix = word[:_CSPT_PREFIX_LEN].ljust(_CSPT_PREFIX_LEN, b"\x00")
        entries.append(prefix + struct.pack("<I", scan_pos))

    # Build header.
    entry_count = len(entries)
    hdr = _CSPT_MAGIC
    hdr += struct.pack("<B", _CSPT_VERSION)
    hdr += struct.pack("<B", _CSPT_PREFIX_LEN)
    hdr += struct.pack("<H", _CSPT_STRIDE)
    hdr += struct.pack("<I", entry_count)

    return hdr + b"".join(entries)


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

def _parse_all_idx(idx_data: bytes) -> list[tuple[str, int, int]]:
    """Parse all entries from .idx data. Returns [(word, offset, size), ...]."""
    entries = []
    pos = 0
    while pos < len(idx_data):
        null = idx_data.index(b"\x00", pos)
        word = idx_data[pos:null].decode("utf-8")
        offset, size = struct.unpack_from(">II", idx_data, null + 1)
        entries.append((word, offset, size))
        pos = null + 1 + 8
    return entries


def _parse_all_syn(syn_data: bytes) -> list[tuple[str, int]]:
    """Parse all entries from .syn data. Returns [(synonym, word_index), ...]."""
    entries = []
    pos = 0
    while pos < len(syn_data):
        null = syn_data.index(b"\x00", pos)
        word = syn_data[pos:null].decode("utf-8")
        (idx,) = struct.unpack_from(">I", syn_data, null + 1)
        entries.append((word, idx))
        pos = null + 1 + 4
    return entries


def _parse_ifo(ifo_path: Path) -> dict[str, str]:
    """Parse .ifo file into a dict of key=value pairs."""
    result = {}
    for line in ifo_path.read_text(encoding="utf-8").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            result[k] = v
    return result


def _write_ifo(path: Path, fields: dict[str, str]) -> None:
    """Write a StarDict .ifo file."""
    lines = ["StarDict's dict ifo file", "version=2.4.2"]
    for k, v in fields.items():
        lines.append(f"{k}={v}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def _find_stem(folder: Path) -> str:
    """Return the StarDict stem by locating the .ifo file in the folder."""
    ifo_files = list(folder.glob("*.ifo"))
    if not ifo_files:
        print(f"ERROR: no .ifo file found in {folder}", file=sys.stderr)
        sys.exit(1)
    if len(ifo_files) > 1:
        print(f"ERROR: multiple .ifo files in {folder} -- cannot determine stem", file=sys.stderr)
        sys.exit(1)
    return ifo_files[0].stem


def _decompress(src: Path, dst: Path) -> None:
    """Gzip-decompress src into dst."""
    with gzip.open(src, "rb") as f_in, open(dst, "wb") as f_out:
        shutil.copyfileobj(f_in, f_out)


# ---------------------------------------------------------------------------
# prep subcommand
# ---------------------------------------------------------------------------

def prep(source_folder: Path) -> None:
    if not source_folder.is_dir():
        print(f"ERROR: not a directory: {source_folder}", file=sys.stderr)
        sys.exit(1)

    stem = _find_stem(source_folder)
    out_dir = source_folder

    print(f"Preparing {source_folder}")

    steps_run = 0

    # Step 1: Extract .dict.dz -> .dict
    dz    = out_dir / f"{stem}.dict.dz"
    dict_ = out_dir / f"{stem}.dict"
    if dz.exists() and not dict_.exists():
        print(f"  Extracting {dz.name} -> {dict_.name} ...", end=" ", flush=True)
        _decompress(dz, dict_)
        print(f"{dict_.stat().st_size / 1024 / 1024:.2f} MB")
        steps_run += 1

    # Step 2: Extract .syn.dz -> .syn
    syn_dz = out_dir / f"{stem}.syn.dz"
    syn    = out_dir / f"{stem}.syn"
    if syn_dz.exists() and not syn.exists():
        print(f"  Extracting {syn_dz.name} -> {syn.name} ...", end=" ", flush=True)
        _decompress(syn_dz, syn)
        print(f"{syn.stat().st_size / 1024 / 1024:.2f} MB")
        steps_run += 1

    # Step 3: Generate .idx.oft
    idx     = out_dir / f"{stem}.idx"
    idx_oft = out_dir / f"{stem}.idx.oft"
    idx_oft_regenerated = False
    if idx.exists() and not idx_oft.exists():
        print(f"  Generating {idx_oft.name} ...", end=" ", flush=True)
        idx_oft.write_bytes(_build_oft(idx.read_bytes(), skip_bytes_after_null=8))
        print(f"{idx_oft.stat().st_size} bytes")
        steps_run += 1
        idx_oft_regenerated = True

    # Step 4: Generate .syn.oft (.syn may have just been created in step 2)
    syn_oft = out_dir / f"{stem}.syn.oft"
    syn_oft_regenerated = False
    if syn.exists() and not syn_oft.exists():
        print(f"  Generating {syn_oft.name} ...", end=" ", flush=True)
        syn_oft.write_bytes(_build_oft(syn.read_bytes(), skip_bytes_after_null=4))
        print(f"{syn_oft.stat().st_size} bytes")
        steps_run += 1
        syn_oft_regenerated = True

    # Step 5: Generate .idx.oft.cspt (requires .idx and .idx.oft).
    # Regenerate if .cspt is missing OR if .idx.oft was just rebuilt this run
    # (stale .cspt). Mirrors DictPrepareActivity::detectSteps on-device.
    idx_cspt = out_dir / f"{stem}.idx.oft.cspt"
    if idx.exists() and idx_oft.exists() and (not idx_cspt.exists() or idx_oft_regenerated):
        if idx_cspt.exists():
            idx_cspt.unlink()
        print(f"  Generating {idx_cspt.name} ...", end=" ", flush=True)
        idx_cspt.write_bytes(_build_cspt(idx.read_bytes(), idx_oft.read_bytes(), skip_per_entry=8))
        print(f"{idx_cspt.stat().st_size} bytes")
        steps_run += 1

    # Step 6: Generate .syn.oft.cspt (requires .syn and .syn.oft).
    # Regenerate if .cspt is missing OR if .syn.oft was just rebuilt this run.
    syn_cspt = out_dir / f"{stem}.syn.oft.cspt"
    if syn.exists() and syn_oft.exists() and (not syn_cspt.exists() or syn_oft_regenerated):
        if syn_cspt.exists():
            syn_cspt.unlink()
        print(f"  Generating {syn_cspt.name} ...", end=" ", flush=True)
        syn_cspt.write_bytes(_build_cspt(syn.read_bytes(), syn_oft.read_bytes(), skip_per_entry=4))
        print(f"{syn_cspt.stat().st_size} bytes")
        steps_run += 1

    if steps_run == 0:
        print("  No preparation steps needed -- dictionary already processed.")
    else:
        print(f"  Done. {steps_run} step(s) completed.")
    print(f"  Output: {out_dir}")


# ---------------------------------------------------------------------------
# lookup subcommand
# ---------------------------------------------------------------------------

def _scan_idx(idx_data: bytes, idx_oft_path: Path, word: str) -> tuple[int, int] | None:
    """
    Search idx_data for an exact match of word.
    Returns (dict_offset, size) on match, None if not found.
    Uses .idx.oft.cspt if present, then .idx.oft as fallback.
    """
    target = word.encode("utf-8")
    start_pos = 0
    end_pos = len(idx_data)

    # Try .cspt first; on bad magic / truncation, fall through to .oft.
    cspt_used = False
    cspt_path = Path(str(idx_oft_path) + ".cspt")
    if cspt_path.exists():
        cspt_data = cspt_path.read_bytes()
        if len(cspt_data) >= _CSPT_HEADER_SIZE and cspt_data[:4] == _CSPT_MAGIC:
            prefix_len = cspt_data[4 + 1]  # byte 5
            entry_count = struct.unpack_from("<I", cspt_data, 8)[0]
            entry_size = prefix_len + 4

            if entry_count > 0:
                lo, hi = 0, entry_count - 1
                while lo < hi:
                    mid = lo + (hi - lo + 1) // 2
                    off = _CSPT_HEADER_SIZE + mid * entry_size
                    prefix = cspt_data[off:off + prefix_len].rstrip(b"\x00")
                    if prefix.lower() > target.lower():
                        hi = mid - 1
                    else:
                        lo = mid

                off = _CSPT_HEADER_SIZE + lo * entry_size
                start_pos = struct.unpack_from("<I", cspt_data, off + prefix_len)[0]
                if lo + 1 < entry_count:
                    next_off = _CSPT_HEADER_SIZE + (lo + 1) * entry_size
                    end_pos = struct.unpack_from("<I", cspt_data, next_off + prefix_len)[0]
                else:
                    end_pos = len(idx_data)
            cspt_used = True

    if not cspt_used and idx_oft_path.exists():
        oft_data = idx_oft_path.read_bytes()
        table_bytes = oft_data[len(_OFT_HEADER):]
        count = len(table_bytes) // 4
        best = 0
        for i in range(count):
            pos = struct.unpack_from("<I", table_bytes, i * 4)[0]
            if pos >= len(idx_data):
                break
            try:
                null = idx_data.index(b"\x00", pos)
            except ValueError:
                break
            if idx_data[pos:null].lower() <= target.lower():
                best = pos
            else:
                break
        start_pos = best

    pos = start_pos
    while pos < end_pos:
        try:
            null = idx_data.index(b"\x00", pos)
        except ValueError:
            break
        entry_word = idx_data[pos:null]
        entry_offset, entry_size = struct.unpack_from(">II", idx_data, null + 1)
        pos = null + 1 + 8

        if entry_word == target:
            return entry_offset, entry_size

    return None


def lookup(folder: Path, word: str) -> None:
    if not folder.is_dir():
        print(f"ERROR: not a directory: {folder}", file=sys.stderr)
        sys.exit(1)

    stem = _find_stem(folder)
    dict_path     = folder / f"{stem}.dict"
    dict_dz_path  = folder / f"{stem}.dict.dz"
    idx_path      = folder / f"{stem}.idx"
    idx_oft_path  = folder / f"{stem}.idx.oft"

    if not dict_path.exists():
        if dict_dz_path.exists():
            print(
                f"ERROR: dictionary is still compressed. "
                f"Run: python3 scripts/dict_tools.py prep {folder}",
                file=sys.stderr,
            )
        else:
            print(f"ERROR: {dict_path.name} not found in {folder}", file=sys.stderr)
        sys.exit(1)

    if not idx_path.exists():
        print(f"ERROR: {idx_path.name} not found in {folder}", file=sys.stderr)
        sys.exit(1)

    result = _scan_idx(idx_path.read_bytes(), idx_oft_path, word)

    if result is None:
        print(f"Not found: {word}", file=sys.stderr)
        sys.exit(1)

    entry_offset, entry_size = result
    with open(dict_path, "rb") as f:
        f.seek(entry_offset)
        print(f.read(entry_size).decode("utf-8"))


# ---------------------------------------------------------------------------
# merge subcommand
# ---------------------------------------------------------------------------

def merge(sources: list[Path], output: Path) -> None:
    """Merge multiple StarDict dictionaries into a single dictionary."""
    if len(sources) < 2:
        print("ERROR: merge requires at least 2 source folders", file=sys.stderr)
        sys.exit(1)

    # Dict-based merge: accumulate definitions per headword (no sort needed)
    # word -> list of (src_idx, word_idx) for definition retrieval + synonym remapping
    word_entries: dict[str, list[tuple[int, int]]] = {}
    all_syns: list[tuple[str, int, int]] = []  # (synonym, orig_word_idx, src_idx)
    source_dicts: list[bytes] = []
    source_offsets: list[list[tuple[int, int]]] = []
    sametypesequence: str | None = None

    for src_idx, src_folder in enumerate(sources):
        if not src_folder.is_dir():
            print(f"ERROR: not a directory: {src_folder}", file=sys.stderr)
            sys.exit(1)

        stem = _find_stem(src_folder)
        idx_path = src_folder / f"{stem}.idx"
        dict_path = src_folder / f"{stem}.dict"
        dict_dz = src_folder / f"{stem}.dict.dz"
        syn_path = src_folder / f"{stem}.syn"
        ifo_path = src_folder / f"{stem}.ifo"

        if not dict_path.exists():
            if dict_dz.exists():
                print(
                    f"ERROR: {dict_path.name} not found but .dict.dz exists in {src_folder}. "
                    f"Run: python3 scripts/dictionary_tools.py prep {src_folder}",
                    file=sys.stderr,
                )
            else:
                print(f"ERROR: {dict_path.name} not found in {src_folder}", file=sys.stderr)
            sys.exit(1)

        if not idx_path.exists():
            print(f"ERROR: {idx_path.name} not found in {src_folder}", file=sys.stderr)
            sys.exit(1)

        if ifo_path.exists():
            ifo = _parse_ifo(ifo_path)
            sts = ifo.get("sametypesequence", "")
            if sametypesequence is None:
                sametypesequence = sts
            elif sts and sts != sametypesequence:
                print(
                    f"WARNING: sametypesequence mismatch: "
                    f"'{sametypesequence}' vs '{sts}' in {src_folder}",
                    file=sys.stderr,
                )

        idx_data = idx_path.read_bytes()
        dict_data = dict_path.read_bytes()
        entries = _parse_all_idx(idx_data)

        source_dicts.append(dict_data)
        source_offsets.append([(offset, size) for _, offset, size in entries])

        for word_idx, (word, _, _) in enumerate(entries):
            word_entries.setdefault(word, []).append((src_idx, word_idx))

        if syn_path.exists():
            for syn_word, target_idx in _parse_all_syn(syn_path.read_bytes()):
                all_syns.append((syn_word, target_idx, src_idx))

    # Sort headwords once (just strings, no payloads)
    sorted_words = sorted(word_entries.keys(), key=lambda w: (w.lower(), w))

    # Build merged output
    merged_defs: list[bytes] = []
    index_remap: dict[tuple[int, int], int] = {}

    for new_idx, word in enumerate(sorted_words):
        parts: list[bytes] = []
        for src_idx, orig_idx in word_entries[word]:
            index_remap[(src_idx, orig_idx)] = new_idx
            offset, size = source_offsets[src_idx][orig_idx]
            parts.append(source_dicts[src_idx][offset:offset + size])
        merged_defs.append(b"".join(parts))

    # Write output
    output.mkdir(parents=True, exist_ok=True)
    out_stem = output.name

    # .dict
    dict_bytes = bytearray()
    dict_offsets: list[tuple[int, int]] = []
    for defn in merged_defs:
        dict_offsets.append((len(dict_bytes), len(defn)))
        dict_bytes += defn
    (output / f"{out_stem}.dict").write_bytes(dict_bytes)

    # .idx
    idx_parts: list[bytes] = []
    for word, (offset, size) in zip(sorted_words, dict_offsets):
        idx_parts.append(word.encode("utf-8") + b"\x00" + struct.pack(">II", offset, size))
    idx_bytes = b"".join(idx_parts)
    (output / f"{out_stem}.idx").write_bytes(idx_bytes)

    # .syn (with remapped indices, sorted)
    syn_count = 0
    if all_syns:
        remapped: list[tuple[str, int]] = []
        for syn_word, orig_target, src_idx in all_syns:
            new_target = index_remap.get((src_idx, orig_target))
            if new_target is not None:
                remapped.append((syn_word, new_target))
        remapped.sort(key=lambda e: (e[0].lower(), e[0]))
        if remapped:
            syn_bytes = b""
            for syn_word, target in remapped:
                syn_bytes += syn_word.encode("utf-8") + b"\x00" + struct.pack(">I", target)
            (output / f"{out_stem}.syn").write_bytes(syn_bytes)
            syn_count = len(remapped)

    # .ifo
    ifo_fields = {
        "bookname": out_stem,
        "wordcount": str(len(sorted_words)),
        "idxfilesize": str(len(idx_bytes)),
    }
    if sametypesequence:
        ifo_fields["sametypesequence"] = sametypesequence
    if syn_count:
        ifo_fields["synwordcount"] = str(syn_count)
    _write_ifo(output / f"{out_stem}.ifo", ifo_fields)

    # .oft files + .cspt files
    idx_oft_bytes = _build_oft(idx_bytes, skip_bytes_after_null=8)
    (output / f"{out_stem}.idx.oft").write_bytes(idx_oft_bytes)
    (output / f"{out_stem}.idx.oft.cspt").write_bytes(
        _build_cspt(idx_bytes, idx_oft_bytes, skip_per_entry=8)
    )
    if syn_count:
        syn_data = (output / f"{out_stem}.syn").read_bytes()
        syn_oft_bytes = _build_oft(syn_data, skip_bytes_after_null=4)
        (output / f"{out_stem}.syn.oft").write_bytes(syn_oft_bytes)
        (output / f"{out_stem}.syn.oft.cspt").write_bytes(
            _build_cspt(syn_data, syn_oft_bytes, skip_per_entry=4)
        )

    print(f"Merged {len(sources)} dictionaries -> {output}")
    print(f"  Words: {len(sorted_words)}, Synonyms: {syn_count}")
    print(f"  Dict: {len(dict_bytes)} bytes, Idx: {len(idx_bytes)} bytes")


# ---------------------------------------------------------------------------
# pinyin subcommand
# ---------------------------------------------------------------------------

_TONE_MARKS = {
    "a": "āáǎà", "e": "ēéěè", "i": "īíǐì", "o": "ōóǒò", "u": "ūúǔù", "ü": "ǖǘǚǜ",
}


def _is_kanji(ch: str) -> bool:
    cp = ord(ch)
    return (0x4E00 <= cp <= 0x9FFF or 0x3400 <= cp <= 0x4DBF or 0xF900 <= cp <= 0xFAFF
            or 0x20000 <= cp <= 0x3FFFF or cp == 0x3005)  # 々 repeats the kanji before it


def _numbered_to_marked(syllable: str) -> str:
    """'lu:4' / 'lv4' / 'qi4' -> 'lǜ' / 'qì'. Tone 5 or no digit -> unmarked."""
    s = syllable.lower().replace("u:", "ü").replace("v", "ü")
    if not s or not s[-1].isdigit():
        return s
    tone, s = int(s[-1]), s[:-1]
    if not 1 <= tone <= 4:
        return s
    # Standard placement: a/e take the mark, then the o of "ou", else the last vowel.
    for target in ("a", "e"):
        if target in s:
            i = s.index(target)
            break
    else:
        if "ou" in s:
            i = s.index("o")
        else:
            i = max((s.rfind(v) for v in "iouü"), default=-1)
            if i < 0:
                return s
    return s[:i] + _TONE_MARKS[s[i]][tone - 1] + s[i + 1:]


def _load_unihan(unihan_dir: Path) -> tuple[dict[str, str], dict[str, list[str]]]:
    """Return (char -> most customary Mandarin reading, char -> variant chars)."""
    import bz2

    def lines(name: str):
        path = unihan_dir / name
        if not path.exists():
            path = unihan_dir / (name + ".bz2")
        opener = bz2.open if path.suffix == ".bz2" else open
        with opener(path, "rt", encoding="utf-8") as f:
            for line in f:
                if line.startswith("U+"):
                    yield line.rstrip("\n").split("\t")

    # kMandarin is most customary first, but that can be a neutral-tone particle reading
    # (地 "de dì") or only that (的 "de", 了 "le"): a kanji in a Japanese word wants a toned one.
    # Fallbacks: the most frequent toned kHanyuPinlu reading (的 dì 157 > dí 84), then the first
    # toned kHanyuPinyin / kXHC1983 / kTGHZ2013 reading.
    customary: dict[str, list[str]] = {}
    alternates: dict[str, list[str]] = {}
    for cp, field, value in lines("Unihan_Readings.txt"):
        ch = chr(int(cp[2:], 16))
        if field == "kMandarin":
            customary[ch] = value.split()
        elif field == "kHanyuPinlu":
            ranked = sorted(value.split(), key=lambda v: -int(v[v.index("(") + 1:-1]))
            alternates.setdefault(ch, [])[:0] = [v[:v.index("(")] for v in ranked]
        elif field in ("kHanyuPinyin", "kXHC1983", "kTGHZ2013"):
            for tok in value.split():
                alternates.setdefault(ch, []).extend(tok.split(":", 1)[-1].split(","))
    mandarin: dict[str, str] = {}
    for ch, values in customary.items():
        toned = [v for v in values + alternates.get(ch, []) if not v.isascii()]
        mandarin[ch] = toned[0] if toned else values[0]
    variants: dict[str, list[str]] = {}
    for cp, field, value in lines("Unihan_Variants.txt"):
        if field in ("kTraditionalVariant", "kSimplifiedVariant", "kZVariant", "kSemanticVariant",
                     "kSpecializedSemanticVariant"):
            for tok in value.split():
                variants.setdefault(chr(int(cp[2:], 16)), []).append(chr(int(tok.split("<")[0][2:], 16)))
    return mandarin, variants


def _load_joyo(unihan_dir: Path) -> set[str]:
    """The Jōyō kanji (Unihan kJoyoKanji), for preferring the everyday spelling of a word."""
    import bz2

    path = unihan_dir / "Unihan_OtherMappings.txt"
    if not path.exists():
        path = unihan_dir / "Unihan_OtherMappings.txt.bz2"
    opener = bz2.open if path.suffix == ".bz2" else open
    out: set[str] = set()
    with opener(path, "rt", encoding="utf-8") as f:
        for line in f:
            parts = line.split("\t")
            if len(parts) >= 2 and parts[1] == "kJoyoKanji":
                out.add(chr(int(parts[0][2:], 16)))
    return out


def _load_cedict_chars(cedict: Path) -> dict[str, str]:
    """Single-character CC-CEDICT headwords -> first reading (tone-marked)."""
    stem = _find_stem(cedict)
    dict_data = (cedict / f"{stem}.dict").read_bytes()
    out: dict[str, str] = {}
    for word, offset, size in _parse_all_idx((cedict / f"{stem}.idx").read_bytes()):
        if len(word) != 1 or word in out:
            continue
        text = dict_data[offset:offset + size].decode("utf-8", "replace")
        if text.startswith("[") and "]" in text:
            reading = text[1:text.index("]")].split()[0] if text[1:text.index("]")].split() else ""
            # st-zh-cedict writes "miǎn3": drop the redundant digit when a mark is already there.
            if any(c in reading for marks in _TONE_MARKS.values() for c in marks):
                reading = reading.rstrip("12345")
            else:
                reading = _numbered_to_marked(reading)
            if reading:
                out[word] = reading
    return out


# The は-row is the one kana row with three forms (は/ば/ぱ): ゛ and ゜ are hard to tell apart at
# gloss size, so these get a romaji hint. Two-form rows (か/が, さ/ざ, た/だ) read fine and would
# only crowd the box.
_HANDAKUTEN_ROMAJI = {}
for _row, _romaji in (
    ("ばびぶべぼ", ("ba", "bi", "bu", "be", "bo")),
    ("ぱぴぷぺぽ", ("pa", "pi", "pu", "pe", "po")),
):
    for _kana, _r in zip(_row, _romaji):
        _HANDAKUTEN_ROMAJI[_kana] = _r
        _HANDAKUTEN_ROMAJI[chr(ord(_kana) + 0x60)] = _r  # katakana is hiragana + 0x60


def _handakuten_hint(body: bytes) -> bytes:
    """' (bi, pu)' for the は-row ゛/゜ syllables in the entry's leading 【furigana】, in order, once each."""
    text = body[:256].decode("utf-8", "ignore")
    start = text.find("【")
    end = text.find("】", start + 1)
    if start < 0 or end < 0 or "\n" in text[:start] or "\n" in text[start:end]:
        return b""
    small_y = {"ゃ": "a", "ゅ": "u", "ょ": "o", "ャ": "a", "ュ": "u", "ョ": "o"}
    kana = text[start + 1:end]
    seen: list[str] = []
    for i, ch in enumerate(kana):
        r = _HANDAKUTEN_ROMAJI.get(ch)
        if r is None:
            continue
        if r[-1] == "i" and i + 1 < len(kana) and kana[i + 1] in small_y:
            # ぴょ -> pyo, びゃ -> bya
            r = r[:-1] + "y" + small_y[kana[i + 1]]
        if r not in seen:
            seen.append(r)
    return (" (" + ", ".join(seen) + ")").encode() if seen else b""


def _insert_after_furigana(body: bytes, hint: bytes) -> bytes:
    close = body.find("】".encode())
    return body[:close + 3] + hint + body[close + 3:]


_JMDICT_FOOTER = re.compile(r"JMdict(?: \| Tatoeba)?(?: ?\[\d+\])*(?:\n\n|(?=【)|$)")
_EXPLANATION = re.compile(r"(\] )?Explanation")


def _split_subentries(text: str) -> list[str]:
    """A merged JMdict entry as its sub-entries, each keeping its own footer."""
    parts: list[str] = []
    pos = 0
    for m in _JMDICT_FOOTER.finditer(text):
        parts.append(text[pos:m.end()])
        pos = m.end()
    if pos < len(text):
        parts.append(text[pos:])
    return [p for p in parts if p.strip()]


def _sub_body(sub: str) -> str:
    """Sub-entry text without its 【reading】 header and footer, for matching kana to kanji forms."""
    if sub.startswith("【"):
        sub = sub[sub.index("】") + 1:]
    return _JMDICT_FOOTER.sub("", sub).strip()


_EXAMPLE_LINE = re.compile(r"^ (?!→)[^\n]*[\u3040-\u30ff\u4e00-\u9fff]", re.M)


def _example_count(sub: str) -> int:
    """Tatoeba example sentences in a sub-entry: indented Japanese lines, not '→ Note' lines."""
    return len(_EXAMPLE_LINE.findall(sub))


_AFFIX_TAGS = {"suffix", "prefix", "counter"}
_TITLE_KANJI = {"氏", "様", "殿", "君", "嬢"}
_POS_TAGS = {"noun", "pronoun", "adverb", "adjective", "adjectival", "na-adj", "no-adj", "1-dan", "5-dan",
             "suru", "kuru", "interjection", "conjunction", "particle", "exp", "numeric"}


def _is_affix_only(sub: str) -> bool:
    """The sub-entry's first tag line is only suffix/prefix/counter (方 さま "Mr", 頭 とう "counter"):
    a reading of the kanji inside a compound, not of the word on its own."""
    for line in sub.split("\n"):
        line = line.strip()
        if not line or line.startswith("【") or line.startswith("= "):
            continue
        tags = set(re.findall(r"\[([^\]]+)\]", line))
        # An affix tag and no part of speech; register tags ([honorific], [colloquial]) don't count.
        return line.startswith("[") and bool(tags & _AFFIX_TAGS) and not (tags & _POS_TAGS)
    return False


def _fix_explanation(text: str) -> str:
    # The conversion glued JMdict's sense explanation onto its text: "Explanationadds force".
    return _EXPLANATION.sub(lambda m: (m.group(1) or "").rstrip() + "\n※ " if m.group(1) else "※ ", text)


def _reorder_kana_entry(word: str, text: str, kanji_of: dict[tuple[str, str], str]) -> str:
    """Kana headword: kana-written words first (particles, [kana]-tagged), kanji words labelled,
    each group most-exemplified first.

    な is 菜, 七, 名, the particle な ...; written in kana on a page it is almost always the
    particle, and the gloss shows the first sub-entry. A kanji word gets a 【kanji】 label so
    the reader can see which word it is; the firmware also reads that label as "this kana
    word is not normally written this way" and tries the conjugated reading (はいた -> 履く).
    """
    subs = _split_subentries(text)
    ranked = []
    for i, sub in enumerate(subs):
        kanji = kanji_of.get((word, _sub_body(sub)))
        # "= 七" opens a cross-reference to a kanji word: not a kana word either.
        kana_usage = "[kana]" in sub or (kanji is None and not sub.startswith("= "))
        if kanji is not None and not kana_usage and not sub.startswith("【"):
            sub = f"【{kanji}】\n" + sub
        # Within each group, more Tatoeba examples first: this JMdict carries no frequency data,
        # and example count tracks it well (いる: 居る 3 > 要る 1; よむ: 読む 3 > 詠む 1).
        ranked.append((0 if kana_usage else 1, -_example_count(sub), i, sub))
    ranked.sort()
    out = ""
    for _, _, _, sub in ranked:
        if out and not out.endswith("\n\n"):
            out += "\n\n"
        out += sub
    return out


def kanji_pinyin_reader(cedict: Path, unihan_dir: Path):
    """word -> "qīn1 zǐ3" (each kanji's most common Mandarin reading), or None when a kanji has none.

    The missing-kanji tally is the function's ``missing`` attribute.
    """
    mandarin, variants = _load_unihan(unihan_dir)
    cedict_chars = _load_cedict_chars(cedict)

    import unicodedata

    def lookup_char(ch: str) -> str | None:
        ch = unicodedata.normalize("NFC", ch)  # JMdict uses CJK compatibility forms (U+F9xx/FAxx)
        if ch in mandarin:
            return mandarin[ch]
        for v in variants.get(ch, []):
            if v in mandarin:
                return mandarin[v]
        return cedict_chars.get(ch)

    def char_pinyin(ch: str) -> str | None:
        """Tone mark plus tone number, as st-zh-cedict writes it: "qì4", neutral "de5"."""
        py = lookup_char(ch)
        if py is None:
            return None
        tone = next((i + 1 for marks in _TONE_MARKS.values() for i, c in enumerate(marks) if c in py), 5)
        return py + str(tone)

    missing: dict[str, int] = {}

    def word_pinyin(word: str) -> str | None:
        syllables: list[str] = []
        for ch in word:
            if not _is_kanji(ch):
                continue
            py = syllables[-1] if ch == "々" and syllables else char_pinyin(ch)
            if py is None:
                missing[ch] = missing.get(ch, 0) + 1
                return None
            syllables.append(py)
        return " ".join(syllables) if syllables else None

    word_pinyin.missing = missing
    return word_pinyin


def _prefix_pinyin(body: bytes, reading: str) -> bytes:
    """"[qì4 chí2]" on line 1, beside JMdict's 【furigana】 when the entry opens on one."""
    text = body.decode("utf-8", "replace")
    # A variant spelling opens "= 気持\n【きもち】": its 【reading】 moves up beside the pinyin.
    xref = re.match(r"(= [^\n]*)\n(【[^】\n]*】)", text)
    if xref:
        return (f"[{reading}] {xref.group(2)}\n{xref.group(1)}" + text[xref.end():]).encode()
    sep = b" " if body.startswith("【".encode()) else b"\n"
    return b"[" + reading.encode() + b"]" + sep + body


def _write_stardict(output: Path, stem: str, ifo: dict, words_bodies) -> None:
    out_dict = bytearray()
    idx_parts: list[bytes] = []
    for word, body in words_bodies:
        idx_parts.append(word.encode() + b"\x00" + struct.pack(">II", len(out_dict), len(body)))
        out_dict += body
    output.mkdir(parents=True, exist_ok=True)
    idx_bytes = b"".join(idx_parts)
    (output / f"{stem}.dict").write_bytes(out_dict)
    (output / f"{stem}.idx").write_bytes(idx_bytes)
    ifo["idxfilesize"] = str(len(idx_bytes))
    ifo.pop("version", None)
    _write_ifo(output / f"{stem}.ifo", ifo)
    idx_oft = _build_oft(idx_bytes, skip_bytes_after_null=8)
    (output / f"{stem}.idx.oft").write_bytes(idx_oft)
    (output / f"{stem}.idx.oft.cspt").write_bytes(_build_cspt(idx_bytes, idx_oft, skip_per_entry=8))


def pinyin_prefix_only(src: Path, cedict: Path, unihan_dir: Path, output: Path) -> None:
    """Pinyin on line 1 of each kanji headword, nothing else changed (names, notes)."""
    word_pinyin = kanji_pinyin_reader(cedict, unihan_dir)
    stem = _find_stem(src)
    dict_data = (src / f"{stem}.dict").read_bytes()
    entries = _parse_all_idx((src / f"{stem}.idx").read_bytes())
    annotated = 0
    out = []
    for word, offset, size in entries:
        body = dict_data[offset:offset + size]
        reading = word_pinyin(word)
        if reading is not None and not body.startswith(b"["):
            body = _prefix_pinyin(body, reading)
            annotated += 1
        out.append((word, body))
    _write_stardict(output, stem, _parse_ifo(src / f"{stem}.ifo"), out)
    print(f"Pinyin on {annotated} of {len(entries)} headwords -> {output}")
    if word_pinyin.missing:
        top = sorted(word_pinyin.missing.items(), key=lambda kv: -kv[1])[:30]
        print("  Unknown kanji: " + " ".join(f"{c}({n})" for c, n in top))


def pinyin_annotate(src: Path, cedict: Path, unihan_dir: Path, output: Path) -> None:
    """Prefix each kanji headword's entry with the Mandarin reading of its kanji."""
    word_pinyin = kanji_pinyin_reader(cedict, unihan_dir)

    stem = _find_stem(src)
    dict_data = (src / f"{stem}.dict").read_bytes()
    entries = _parse_all_idx((src / f"{stem}.idx").read_bytes())
    ifo = _parse_ifo(src / f"{stem}.ifo")

    # (kana reading, sense text) -> kanji headword, from every kanji entry's 【reading】 sub-entries.
    # Several spellings share one sense (言う / 云う): the one with the most Jōyō kanji wins.
    joyo = _load_joyo(unihan_dir)

    def spelling_rank(w: str) -> tuple[int, int]:
        return (-sum(1 for c in w if c in joyo), len(w))

    kanji_of: dict[tuple[str, str], str] = {}
    for word, offset, size in entries:
        if not any(_is_kanji(c) for c in word):
            continue
        for sub in _split_subentries(dict_data[offset:offset + size].decode("utf-8", "replace")):
            if sub.startswith("【") and "】" in sub:
                key = (sub[1:sub.index("】")], _sub_body(sub))
                if key not in kanji_of or spelling_rank(word) < spelling_rank(kanji_of[key]):
                    kanji_of[key] = word

    out_dict = bytearray()
    reordered = 0
    idx_parts: list[bytes] = []
    annotated = missing_words = hinted = 0
    for word, offset, size in entries:
        body = dict_data[offset:offset + size]
        text = _fix_explanation(body.decode("utf-8", "replace"))
        if any(_is_kanji(c) for c in word):
            # Readings most-exemplified first (頭: あたま before とう, 中: なか before じゅう): the
            # first sub-entry supplies the furigana, the hint and the gloss box's meaning.
            subs = _split_subentries(text)
            if len(subs) > 1:
                # Title kanji follow a name on the page (ダーズリー氏): there the suffix IS the word.
                demote = word not in _TITLE_KANJI
                ordered = [sub for *_, sub in sorted(
                    (demote and _is_affix_only(x), -_example_count(x), i, x) for i, x in enumerate(subs))]
                if ordered != subs:
                    out = ""
                    for sub in ordered:
                        if out and not out.endswith("\n\n"):
                            out += "\n\n"
                        out += sub
                    text = out
        else:
            new_text = _reorder_kana_entry(word, text, kanji_of)
            if new_text != text:
                reordered += 1
            text = new_text
        body = text.encode("utf-8")
        reading = word_pinyin(word)
        if reading is not None:
            # Same line as JMdict's 【furigana】 so the firmware reads both from line 1.
            body = _prefix_pinyin(body, reading)
            annotated += 1
        elif any(_is_kanji(c) for c in word):
            missing_words += 1
        hint = _handakuten_hint(body) if any(_is_kanji(c) for c in word) else b""
        if hint:
            body = _insert_after_furigana(body, hint)
            hinted += 1
        idx_parts.append(word.encode() + b"\x00" + struct.pack(">II", len(out_dict), len(body)))
        out_dict += body

    output.mkdir(parents=True, exist_ok=True)
    idx_bytes = b"".join(idx_parts)
    (output / f"{stem}.dict").write_bytes(out_dict)
    (output / f"{stem}.idx").write_bytes(idx_bytes)
    ifo["idxfilesize"] = str(len(idx_bytes))
    ifo.pop("version", None)
    _write_ifo(output / f"{stem}.ifo", ifo)
    idx_oft = _build_oft(idx_bytes, skip_bytes_after_null=8)
    (output / f"{stem}.idx.oft").write_bytes(idx_oft)
    (output / f"{stem}.idx.oft.cspt").write_bytes(_build_cspt(idx_bytes, idx_oft, skip_per_entry=8))

    print(f"Annotated {annotated} of {len(entries)} headwords -> {output}")
    print(f"  Kanji words without pinyin: {missing_words}; は-row romaji hints: {hinted}")
    print(f"  Kana headwords reordered/labelled: {reordered}")
    if word_pinyin.missing:
        top = sorted(word_pinyin.missing.items(), key=lambda kv: -kv[1])[:30]
        print("  Unknown kanji: " + " ".join(f"{c}({n})" for c, n in top))


_PINYIN_SYLLABLE = re.compile(r"^[A-Za-zÀ-ɏüÜ]+$")


def _syllable_tone(syllable: str) -> int:
    """Tone of a tone-marked syllable (capitals too), 5 for none."""
    import unicodedata
    low = unicodedata.normalize("NFC", syllable.lower())
    return next((i + 1 for marks in _TONE_MARKS.values() for i, c in enumerate(marks) if c in low), 5)


def _numbered_reading(reading: str) -> str | None:
    """"Sān guó zhì" -> "sān1 guó2 zhì4"; None unless every word is a pinyin syllable without a digit."""
    words = reading.split()
    # Separators (·  ,) and numerals (11 Qū) pass through; everything else must be a syllable.
    passthrough = {"·", ",", "-", "–"}
    if not any(_PINYIN_SYLLABLE.match(w) for w in words):
        return None
    if not all(_PINYIN_SYLLABLE.match(w) or w in passthrough or w.isdigit() for w in words):
        return None
    # Lowercase, as st-zh-cedict writes it: a capital with every digit after an accented vowel
    # ("Hā1 lì4") reads as a place tag to the firmware (DictGloss::isTagToken) and is dropped.
    return " ".join(w.lower() + str(_syllable_tone(w)) if _PINYIN_SYLLABLE.match(w) else w for w in words)


def tone_numbers(src: Path, output: Path) -> None:
    """Rewrite each entry's first-line pinyin as st-zh-cedict writes it: "[sān1 guó2]".

    CC-CEDICT names opens entries with 【Sān guó zhì】; xhzd with [kǒu]. Without the tone digit and
    the ASCII brackets the firmware takes neither for a reading (DictGloss::findReading/isTagToken).
    """
    stem = _find_stem(src)
    dict_data = (src / f"{stem}.dict").read_bytes()
    entries = _parse_all_idx((src / f"{stem}.idx").read_bytes())
    ifo = _parse_ifo(src / f"{stem}.ifo")
    out_dict = bytearray()
    idx_parts: list[bytes] = []
    changed = 0
    for word, offset, size in entries:
        text = dict_data[offset:offset + size].decode("utf-8", "replace")
        m = re.match(r"(【|\[)([^\]】\n]*)(】|\])", text)
        if m and (m.group(1) == "【") == (m.group(3) == "】"):
            numbered = _numbered_reading(m.group(2))
            if numbered is not None:
                text = f"[{numbered}]" + text[m.end():]
                changed += 1
        body = text.encode("utf-8")
        idx_parts.append(word.encode() + b"\x00" + struct.pack(">II", len(out_dict), len(body)))
        out_dict += body
    output.mkdir(parents=True, exist_ok=True)
    idx_bytes = b"".join(idx_parts)
    (output / f"{stem}.dict").write_bytes(out_dict)
    (output / f"{stem}.idx").write_bytes(idx_bytes)
    ifo["idxfilesize"] = str(len(idx_bytes))
    ifo.pop("version", None)
    _write_ifo(output / f"{stem}.ifo", ifo)
    idx_oft = _build_oft(idx_bytes, skip_bytes_after_null=8)
    (output / f"{stem}.idx.oft").write_bytes(idx_oft)
    (output / f"{stem}.idx.oft.cspt").write_bytes(_build_cspt(idx_bytes, idx_oft, skip_per_entry=8))
    print(f"Numbered the reading of {changed} of {len(entries)} entries -> {output}")


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------

def main() -> None:
    parser = argparse.ArgumentParser(
        description="Offline StarDict dictionary tools for CrossPoint Reader.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_prep = sub.add_parser("prep", help="Pre-process a dictionary folder")
    p_prep.add_argument("folder", help="Path to the dictionary folder to process")

    p_lookup = sub.add_parser("lookup", help="Look up a word in a prepared dictionary")
    p_lookup.add_argument("folder", help="Path to the prepared dictionary folder")
    p_lookup.add_argument("word", help="Word to look up (exact match, case-sensitive)")

    p_merge = sub.add_parser("merge", help="Merge multiple StarDict dictionaries into one")
    p_merge.add_argument(
        "--source", action="append", required=True, dest="sources",
        help="Path to a source dictionary folder (specify multiple times)",
    )
    p_merge.add_argument(
        "--output", required=True,
        help="Path to the output dictionary folder",
    )

    p_py = sub.add_parser("pinyin", help="Prefix kanji headwords with their Mandarin pinyin (JMdict)")
    p_py.add_argument("folder", help="Source dictionary folder (e.g. jmdict-ja-en)")
    p_py.add_argument("--cedict", required=True, help="CC-CEDICT folder, fallback for kanji Unihan lacks")
    p_py.add_argument("--unihan", default="/usr/share/unicode", help="Folder holding Unihan_*.txt[.bz2]")
    p_py.add_argument("--prefix-only", action="store_true",
                      help="only add the pinyin (names, notes): no JMdict reordering, hints or ※")
    p_py.add_argument("--output", required=True, help="Output folder (keep the source folder name on the SD)")

    p_tn = sub.add_parser("tonenumbers", help="Rewrite first-line pinyin as [sān1 guó2] (CEDICT names, xhzd)")
    p_tn.add_argument("folder", help="Source dictionary folder (e.g. st-zh-cedict-names)")
    p_tn.add_argument("--output", required=True, help="Output folder (keep the source folder name on the SD)")

    args = parser.parse_args()

    if args.command == "prep":
        prep(Path(args.folder))
    elif args.command == "lookup":
        lookup(Path(args.folder), args.word)
    elif args.command == "merge":
        merge([Path(s) for s in args.sources], Path(args.output))
    elif args.command == "pinyin":
        annotate = pinyin_prefix_only if args.prefix_only else pinyin_annotate
        annotate(Path(args.folder), Path(args.cedict), Path(args.unihan), Path(args.output))
    elif args.command == "tonenumbers":
        tone_numbers(Path(args.folder), Path(args.output))


if __name__ == "__main__":
    main()
