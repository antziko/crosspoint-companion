#!/usr/bin/env python3
"""List the katakana words a Japanese EPUB repeats, for word select on the device.

Names, loanwords and ・ compounds the dictionary lacks (ダーズリー, ハリー・ポッター) are
otherwise cut into dictionary-sized pieces. The list is written next to the book as
"<book>.katakana"; copy it onto the SD card beside the EPUB. One word per line, "#" starts a
comment, so the file can be edited by hand.

A line may carry a note: "ダンブルドア = Dumbledore, Hogwarts headmaster". Regenerating a list
keeps its notes. --notes-dict gathers the notes of every list given into one StarDict
dictionary, "booknotes-ja-en", which the reader searches like any other Japanese dictionary when
the main one misses a word (dictionary fallback setting on).

    # make or refresh lists; mark words no dictionary in DIR has with "no-dict"
    python3 scripts/katakana_words.py BOOK.epub [FOLDER ...] [--min 3] [--check-dict DIR ...]
    # build the notes dictionary from the lists of these books
    python3 scripts/katakana_words.py BOOK.epub [FOLDER ...] --notes-dict /path/to/.dictionaries
"""

import argparse
import collections
import html
import importlib.util
import re
import sys
import zipfile
from pathlib import Path

# Katakana letters, the long-vowel mark and the iteration marks; ・ joins parts.
KANA = "[ァ-ヺーヽヾ]"
RUN = re.compile(f"{KANA}+(?:・{KANA}+)*")
NAKAGURO = "・"
# Keep in step with BookKatakanaWords::kMaxChars on the device.
MAX_CHARS = 16
NOTES_DICT = "booknotes-ja-en"
NO_DICT = "no-dict"


def book_text(epub_path):
    parts = []
    with zipfile.ZipFile(epub_path) as z:
        for name in z.namelist():
            if not name.lower().endswith((".xhtml", ".html", ".htm")):
                continue
            s = z.read(name).decode("utf-8", "ignore")
            s = re.sub(r"<rt[^>]*>.*?</rt>", "", s, flags=re.S)
            s = re.sub(r"<rp[^>]*>.*?</rp>", "", s, flags=re.S)
            s = re.sub(r"<[^>]+>", "", s)
            parts.append(html.unescape(s))
    return "\n".join(parts)


def is_word(w):
    return 2 <= len(w) <= MAX_CHARS and w.strip("ー") != ""


def count_words(text):
    counts = collections.Counter()
    for run in RUN.findall(text):
        pieces = run.split(NAKAGURO)
        if len(pieces) > 1 and is_word(run):
            counts[run] += 1
        for p in pieces:
            if is_word(p):
                counts[p] += 1
    return counts


def parse_line(line):
    """(word, note) of a list line; word is "" for a comment or blank line."""
    body = line.split("#", 1)[0].strip()
    word, _, note = body.partition("=")
    return word.strip(), note.strip()


def read_list(path):
    """{word: note} of an existing list, in file order."""
    out = {}
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            word, note = parse_line(line)
            if word:
                out[word] = note
    return out


def dict_headwords(folder):
    """Every headword of the StarDict dictionaries under `folder` (a dictionary or a parent)."""
    words = set()
    for idx in Path(folder).rglob("*.idx"):
        if idx.parent.name == NOTES_DICT:
            continue  # the notes are what is being decided
        if not idx.with_suffix(".ifo").exists():
            continue  # not StarDict (/.dictionaries/jp/*.idx is matcha's own format)
        data = idx.read_bytes()
        pos = 0
        while pos < len(data):
            end = data.index(b"\0", pos)
            words.add(data[pos:end].decode("utf-8", "ignore"))
            pos = end + 9
    return words


def has_entry(word, headwords):
    if word in headwords:
        return True
    parts = word.split(NAKAGURO)
    return len(parts) > 1 and all(p in headwords for p in parts if len(p) >= 2)


def list_path_for(epub_path):
    return epub_path.with_suffix(".katakana")


def write_list(epub_path, out_path, min_count, headwords):
    counts = count_words(book_text(epub_path))
    notes = read_list(out_path)
    kept = [(w, n) for w, n in counts.items() if n >= min_count]
    # Words given a note by hand stay even when they fall under --min.
    kept += [(w, counts.get(w, 0)) for w, note in notes.items() if note and counts.get(w, 0) < min_count]
    kept.sort(key=lambda wn: (-wn[1], wn[0]))
    missing = 0
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"# katakana words seen at least {min_count} times in {epub_path.name}\n")
        f.write("# word = note   (a note goes into the booknotes-ja-en dictionary)\n")
        for w, n in kept:
            note = notes.get(w, "")
            tag = ""
            if headwords is not None and not has_entry(w, headwords):
                tag = f" {NO_DICT}"
                missing += 1
            head = f"{w} = {note}" if note else w
            f.write(f"{head}  # {n}{tag}\n")
    noted = sum(1 for w, _ in kept if notes.get(w))
    extra = f", {missing} with no dictionary entry" if headwords is not None else ""
    print(f"{out_path}: {len(kept)} words, {noted} with notes{extra}")


def book_title(list_path):
    """"(x) ハリー・ポッターと賢者の石 - Harry Potter ... -" -> "ハリー・ポッターと賢者の石"."""
    title = re.sub(r"^\(x\)\s*", "", list_path.stem)
    return title.split(" - ")[0].strip() or title


def load_dictionary_tools():
    path = Path(__file__).resolve().parent / "dictionary_tools.py"
    spec = importlib.util.spec_from_file_location("dictionary_tools", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def notes_pinyin_reader(tools, dictionaries_dir, cedict, unihan):
    """The gloss box draws pinyin over a kanji word only from "[pinyin]" on the entry's first line."""
    if cedict is None:
        found = sorted(p for p in Path(dictionaries_dir).glob("st-mdbg-cc-cedict*") if p.is_dir())
        cedict = found[0] if found else None
    if cedict is None or not Path(unihan).exists():
        print("no CC-CEDICT folder or Unihan data: notes built without pinyin (see --cedict/--unihan)")
        return None
    return tools.kanji_pinyin_reader(Path(cedict), Path(unihan))


def build_notes_dict(list_paths, dictionaries_dir, cedict=None, unihan="/usr/share/unicode"):
    entries = collections.defaultdict(list)
    for path in list_paths:
        title = book_title(path)
        for word, note in read_list(path).items():
            if note:
                entries[word].append(f"{note} ({title})")
    if not entries:
        print("no notes in the lists: nothing to build")
        return
    tools = load_dictionary_tools()
    out = Path(dictionaries_dir) / NOTES_DICT
    out.mkdir(parents=True, exist_ok=True)
    words = sorted(entries, key=lambda w: (w.lower(), w))  # dictionary_tools.merge order
    word_pinyin = notes_pinyin_reader(tools, dictionaries_dir, cedict, unihan)
    dict_bytes = bytearray()
    idx_bytes = bytearray()
    with_pinyin = 0
    for w in words:
        body = "\n".join(entries[w])
        reading = word_pinyin(w) if word_pinyin else None
        if reading:
            body = f"[{reading}]\n{body}"
            with_pinyin += 1
        body = body.encode("utf-8")
        idx_bytes += w.encode("utf-8") + b"\0" + len(dict_bytes).to_bytes(4, "big") + len(body).to_bytes(4, "big")
        dict_bytes += body
    idx_bytes = bytes(idx_bytes)
    (out / f"{NOTES_DICT}.dict").write_bytes(dict_bytes)
    (out / f"{NOTES_DICT}.idx").write_bytes(idx_bytes)
    tools._write_ifo(out / f"{NOTES_DICT}.ifo", {
        "bookname": "Book notes (Japanese-English)",
        "wordcount": str(len(words)),
        "idxfilesize": str(len(idx_bytes)),
        "sametypesequence": "m",
    })
    # Rebuilt every time: a stale page index would point past the new entries.
    oft = tools._build_oft(idx_bytes, skip_bytes_after_null=8)
    (out / f"{NOTES_DICT}.idx.oft").write_bytes(oft)
    (out / f"{NOTES_DICT}.idx.oft.cspt").write_bytes(tools._build_cspt(idx_bytes, oft, skip_per_entry=8))
    print(f"{out}: {len(words)} words ({with_pinyin} with pinyin) from {len(list_paths)} list(s)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("books", nargs="+", type=Path, help="EPUB files, their .katakana lists, or folders")
    ap.add_argument("--min", type=int, default=3, help="keep words seen at least this often (default 3)")
    ap.add_argument("--out", type=Path, help="output file (one book only)")
    ap.add_argument("--check-dict", type=Path, nargs="+", metavar="DIR",
                    help=f"mark words none of these StarDict dictionaries has with '{NO_DICT}'")
    ap.add_argument("--notes-dict", type=Path, metavar="DIR",
                    help=f"build DIR/{NOTES_DICT} from the notes in the books' lists (lists are not regenerated)")
    ap.add_argument("--cedict", type=Path, help="CC-CEDICT folder for the notes' pinyin "
                    "(default: st-mdbg-cc-cedict* inside the --notes-dict folder)")
    ap.add_argument("--unihan", type=Path, default=Path("/usr/share/unicode"), help="folder holding Unihan_*.txt[.bz2]")
    args = ap.parse_args()

    books = []
    for p in args.books:
        if p.is_dir():
            books.extend(sorted(p.rglob("*.katakana" if args.notes_dict else "*.epub")))
        else:
            books.append(p)

    if args.notes_dict:
        lists = [b if b.suffix == ".katakana" else list_path_for(b) for b in books]
        build_notes_dict([p for p in lists if p.exists()], args.notes_dict, args.cedict, args.unihan)
        return

    if args.out and len(books) != 1:
        ap.error("--out takes exactly one book")
    headwords = None
    if args.check_dict:
        headwords = set()
        for d in args.check_dict:
            headwords |= dict_headwords(d)
    for epub in books:
        try:
            write_list(epub, args.out or list_path_for(epub), args.min, headwords)
        except (zipfile.BadZipFile, OSError) as e:
            print(f"{epub}: {e}", file=sys.stderr)


if __name__ == "__main__":
    main()
