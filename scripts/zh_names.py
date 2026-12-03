#!/usr/bin/env python3
"""List the names and coined terms of a Chinese EPUB, for word select on the device.

Word select segments Chinese with the zh dictionaries (CC-CEDICT vocab + names). A name neither
has (邓布利多, 赫敏, 斯内普) is cut into single characters, and a name joined by · (哈利·波特) is
always split at the ·. This finds both kinds and writes "<book>.names" beside the EPUB; copy it
onto the SD card beside the book. One name per line, "#" starts a comment, "name = note" carries
a note, and regenerating a list keeps its notes and any line added by hand.

Two sources, each in its own section of the list:
- glossary: a book with a name glossary ("瓦提·海里斯 / Warty Harris / 首次出现...") gives every
  name and coined term (小天狼星, 摄魂怪, 魂器) with its English name as the note. A ·-joined
  name's parts are listed too when the book uses them alone (阿不思 = Albus).
- scan: runs of the characters translations use for foreign sounds (斯 尔 德 利 格 多 ...), seen
  at least --min times, that are "closed": no longer run holds most of their occurrences (雷德
  is almost always inside 弗雷德, so only 弗雷德 is kept). Review these; they carry no note.
Words the dictionaries already have are dropped, since word select already takes them whole.
A line "!word" drops that word for good: regenerating keeps it out.

    python3 scripts/zh_names.py BOOK.epub [--min 5] --dict DIR [DIR ...]
    # build the notes dictionary from the notes of these books' lists
    python3 scripts/zh_names.py BOOK.epub [BOOK ...] --notes-dict /path/to/.dictionaries

The notes dictionary, "zh-booknotes-en", is one StarDict shared by every Chinese book. Its "zh-"
prefix puts it in the Chinese group, which the reader searches when the main dictionary misses a
word (dictionary fallback setting on).
"""

import argparse
import collections
import html
import re
import sys
import zipfile
from pathlib import Path

# Characters common in transliterated names (Xinhua's foreign-name table plus the usual extras).
TRANSLIT = set(
    "阿埃艾爱安昂奥澳巴芭拜班邦包保鲍贝本比彼毕庇宾波玻伯勃博布查达黛戴丹道德登迪蒂狄丁东杜"
    "敦顿多厄恩尔法范菲费芬丰冯佛弗福夫盖甘冈高戈哥格葛根贡古瓜哈海汉豪赫黑亨胡华怀霍基吉季"
    "加嘉贾杰捷金津卡凯坎康柯科克肯库夸奎拉腊莱赖兰朗劳勒雷蕾黎里理丽莉利厉林琳伦龙隆卢鲁路"
    "露伦罗萝洛马玛迈麦曼芒梅美门蒙米密敏明莫默姆穆纳娜奈南楠内妮尼涅宁纽诺欧帕派潘庞佩彭皮"
    "珀普奇齐乔琼丘屈萨塞赛桑瑟森沙莎山尚绍舍什史士斯松苏索塔泰坦汤唐特滕提汀廷通图托瓦万威"
    "韦维温文沃乌伍西希锡夏谢辛欣休许雅亚扬耶伊因英尤约詹珍朱兹佐思薇蒂芙妮丝翠娃奥邓格礼"
    "茨楚契彻舒昆秋琦姬娅妲黛缇修留泽凡俄农切朵斐拜柯蓬"
)
# Characters that end a phrase, not a name: a name never starts or ends with one (哈利·波特的).
NOT_NAME_EDGE = set("的地得了着过和与及或在是这那他她它们说把被给对向从也都就又还而之吗呢吧啊个不一要必著正")
# Never at a name's start: 比哈利 is 比 + 哈利 (but 多比 is a name).
NOT_NAME_START = set("比")
# The book's own English slips, fixed in the notes.
EN_FIXES = {"Horcux": "Horcrux", "Narauder's": "Marauder's", "Amoungst": "Amongst", "Owels": "Owls"}
# Never inside a name: 名鼎鼎的哈利·波特, 乔治和李·乔丹 are phrases.
NOT_IN_NAME = set("的和与了着说是在")
# A name plus one of these is a place phrase (霍格沃茨里, 森林里), not a longer name.
PLACE_TAIL = set("里上中下内外边旁")
DOT = "·"
DOTS = "·•‧・"  # spellings of the name dot; all read as ·
# Keep in step with the device loader's limit.
MAX_CHARS = 16
MAX_PART = 6  # characters in one part of a name
CLOSE = 0.75  # an extension holding this share of a name's occurrences replaces it
CROSS = 0.5   # a name a dictionary word crosses this often is not taken as a name
NO_DICT = "no-dict"
NOTES_DICT = "zh-booknotes-en"


def book_text(epub_path):
    parts = []
    with zipfile.ZipFile(epub_path) as z:
        for name in z.namelist():
            if not name.lower().endswith((".xhtml", ".html", ".htm")):
                continue
            s = z.read(name).decode("utf-8", "ignore")
            s = re.sub(r"<rt[^>]*>.*?</rt>", "", s, flags=re.S)
            s = re.sub(r"<[^>]+>", "\n", s)  # tags break runs
            parts.append(html.unescape(s))
    text = "\n".join(parts)
    return re.sub(f"[{DOTS}]", DOT, text)


def dict_headwords(folders):
    """(vocab, names): headwords of the StarDict dictionaries under `folders`; a dictionary whose
    folder or title says "names" counts as a names dictionary."""
    vocab, names = set(), set()
    for folder in folders:
        for idx in Path(folder).rglob("*.idx"):
            ifo = idx.with_suffix(".ifo")
            if not ifo.exists():
                continue
            is_names = "names" in idx.parent.name.lower() or "names" in ifo.read_text("utf-8", "ignore").lower()
            target = names if is_names else vocab
            data = idx.read_bytes()
            pos = 0
            while pos < len(data):
                end = data.index(b"\0", pos)
                target.add(data[pos:end].decode("utf-8", "ignore"))
                pos = end + 9
    return vocab, names


def has_vocab_word(part, n, vocab, names, text, cache):
    """True when `part` (of a name seen n times) holds a vocabulary word that is not a name and
    that the book uses far more often on its own: 森林 in 森林里, 小姐 in 赫敏·格兰杰小姐. 利多
    in 邓布利多 is a word too, but the book hardly uses it outside the name."""
    for i in range(len(part)):
        for j in range(i + 2, min(len(part), i + 4) + 1):
            w = part[i:j]
            if w in vocab and w not in names:
                for k in (w, part):
                    if k not in cache:
                        cache[k] = text.count(k)
                # Uses of w outside this part: 利多 is nearly always inside 邓布利多.
                if cache[w] - cache[part] * part.count(w) >= 3 * n:
                    return True
    return False


def name_runs(text):
    """Runs of transliteration characters, and names joined by · (whose parts may hold any
    character: 阿不思·邓布利多)."""
    cls = "".join(sorted(TRANSLIT))
    runs = re.findall(f"[{cls}]+", text)
    dotted = re.findall(f"[\u4e00-\u9fff]{{1,{MAX_PART}}}(?:{DOT}[\u4e00-\u9fff]{{1,{MAX_PART}}})+", text)
    return runs, dotted


def count_grams(runs, counts, dotted_only=False):
    """Every substring of every run, up to MAX_PART chars a part, not starting or ending at ·.
    dotted_only keeps the substrings holding a ·."""
    for run in runs:
        n = len(run)
        for i in range(n):
            if run[i] == DOT:
                continue
            for j in range(i + 2, min(n, i + MAX_CHARS) + 1):
                g = run[i:j]
                if g[-1] == DOT:
                    continue
                if max(len(p) for p in g.split(DOT)) > MAX_PART:
                    break
                if dotted_only and DOT not in g:
                    continue
                counts[g] += 1


def extension_counts(counts):
    """For each substring, the count of its commonest one-character extension."""
    best = collections.Counter()
    for g, n in counts.items():
        for core in (g[1:], g[:-1]):
            if best[core] < n:
                best[core] = n
    return best


def standalone_counts(runs, names, words):
    """How often each name is a word of the fewest-words split of the book's runs into names and
    dictionary words, the way word select splits them: 斯莱 inside 韦斯莱 or 斯莱特林 counts for
    those, not for itself. Also returns, per name, how often a lone name character sits beside
    it: 金斯 beside 希 or 乔 is the tail of rarer names (希金斯, 乔金斯), not a name."""
    vocab = set(names) | {w for w in words if len(w) >= 2}
    longest = max(len(w) for w in names)
    out = collections.Counter()
    beside = collections.Counter()
    for run in runs:
        if not any(ch in TRANSLIT for ch in run):
            continue
        n = len(run)
        best = [0] * (n + 1)  # fewest words for run[i:]
        step = [1] * (n + 1)
        for i in range(n - 1, -1, -1):
            best[i] = best[i + 1] + 1
            step[i] = 1
            for j in range(i + 2, min(n, i + longest) + 1):
                if run[i:j] in vocab and best[j] + 1 < best[i] or (best[j] + 1 == best[i] and j - i > step[i] and run[i:j] in vocab):
                    best[i] = best[j] + 1
                    step[i] = j - i
        tokens = []
        i = 0
        while i < n:
            tokens.append(run[i:i + step[i]])
            i += step[i]
        for k, w in enumerate(tokens):
            if w in names:
                out[w] += 1
                near = [tokens[x] for x in (k - 1, k + 1) if 0 <= x < len(tokens)]
                if any(len(t) == 1 and t in TRANSLIT for t in near):
                    beside[w] += 1
    return out, beside


def crossed_share(text, g, words):
    """Share of g's occurrences that a dictionary word of 2+ chars straddles (大理 in 大理石)."""
    total = crossed = 0
    start = text.find(g)
    while start >= 0:
        end = start + len(g)
        total += 1
        hit = False
        for k in range(max(0, start - 3), end):  # word starts before or inside g
            for j in range(k + 2, min(len(text), k + 5) + 1):
                inside = start <= k and j <= end
                if inside or j <= start or (k <= start and j >= end):
                    continue  # within g, before it, or covering it whole
                if text[k:j] in words:
                    hit = True
                    break
            if hit:
                break
        crossed += hit
        start = text.find(g, start + 1)
    return crossed / total if total else 0.0


def parse_line(line):
    body = line.split("#", 1)[0].strip()
    word, _, note = body.partition("=")
    return word.strip(), note.strip()


def read_list(path):
    out = {}
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            word, note = parse_line(line)
            if word:
                out[word] = note
    return out


def find_names(text, min_count, vocab, dict_names):
    words = vocab | dict_names
    runs, dotted = name_runs(text)
    counts = collections.Counter()
    count_grams(runs, counts)
    count_grams(dotted, counts, dotted_only=True)
    ext = extension_counts(counts)
    names = set()
    word_counts = {}
    for g, n in counts.items():
        if n < min_count or ext[g] >= CLOSE * n:
            continue  # rare, or mostly inside a longer run (雷德 in 弗雷德)
        if g in words or g[0] in NOT_NAME_EDGE | NOT_NAME_START or g[-1] in NOT_NAME_EDGE or NOT_IN_NAME & set(g):
            continue  # the dictionary already takes it whole, or a phrase (哈利·波特的)
        if any(has_vocab_word(p, n, vocab, dict_names, text, word_counts) for p in g.split(DOT)):
            continue  # holds an ordinary word: 森林里, 哈利·波特与魔法石, 赫敏·格兰杰小姐
        if DOT not in g:
            if len(set(g)) == 1:
                continue  # 高高, 皮皮: reduplication, not a name
            if g[-1] in PLACE_TAIL and g[:-1] in words | names:
                continue  # 霍格沃茨里
            # A known name plus a stray character (比哈利, 哈利拉) when the name is far commoner.
            if any(len(c) >= 2 and counts.get(c, 0) >= 20 * n for c in (g[1:], g[:-1])):
                continue
        names.add(g)
    names = {g for g in names if DOT in g or crossed_share(text, g, vocab - dict_names) < CROSS}
    # Fragments (斯莱, 霍格沃) lose their occurrences to the names and words holding them,
    # cutting the book's own Chinese runs, so a dictionary word past a name run still counts.
    cjk = re.findall(f"[\u4e00-\u9fff{DOT}]+", text)
    for _ in range(3):
        alone, beside = standalone_counts(cjk, names, words)
        names = {g for g in names if alone[g] >= min_count and beside[g] < 0.5 * alone[g]}
    alone, _ = standalone_counts(cjk, names, words)
    return [(g, alone[g]) for g in names]


def glossary_terms(text):
    """{term: English} from a glossary laid out as term / English / 首次出现 lines. "a/b"
    alternatives are separate terms; parenthesised remarks and quotes are dropped, and a term
    holding other punctuation, digits or Latin letters (a book title, a quoted line) is skipped."""
    out = {}
    for zh, en in re.findall(r"\n([^\n]{1,40})\s*\n+\s*([A-Z][^\n]{0,100})\s*\n+\s*首次出现", text):
        en = en.strip()
        for word, fix in EN_FIXES.items():
            en = en.replace(word, fix)
        zh_alts = zh.split("/")
        en_alts = [e.strip() for e in en.split(" / ")]
        for k, term in enumerate(zh_alts):
            # "弗雷德·韦斯莱/乔治·韦斯莱 / Fred Weasley / George Weasley": pair them up.
            term_en = en_alts[k] if len(en_alts) == len(zh_alts) else en
            term = re.sub(r"（[^）]*）|\([^)]*\)", "", term).strip().strip("“”\"'")
            term = term.replace("-", "－")
            if re.fullmatch(f"[\u4e00-\u9fff{DOT}－]{{2,{MAX_CHARS}}}", term) and term not in out:
                out[term] = term_en
    return out


def glossary_entries(text, words, min_count):
    """[(term, count, note)] of the glossary terms the book uses at least min_count times and the
    dictionaries lack, plus the parts of ·-joined names the book uses alone."""
    out = {}
    for term, en in glossary_terms(text).items():
        n = text.count(term)
        if n >= min_count and term not in words:
            out.setdefault(term, (n, en))
        parts = term.split(DOT)
        if len(parts) < 2:
            continue
        en_parts = re.sub(r"\([^)]*\)", "", en).split()
        for k, part in enumerate(parts):
            # Albus for 阿不思: one English word a part, or else the first and last parts are the
            # given name and surname (阿不思·邓布利多 / Albus Percival Wulfric Brian Dumbledore).
            if len(en_parts) == len(parts):
                part_en = en_parts[k]
            elif k == 0 and en_parts:
                part_en = en_parts[0]
            elif k == len(parts) - 1 and en_parts:
                part_en = en_parts[-1]
            else:
                part_en = en
            if len(part) < 2 or part in words or part in out:
                continue
            # Uses of the part outside the full name.
            alone = text.count(part) - n * term.count(part)
            if alone >= min_count:
                out[part] = (text.count(part), part_en)
    return [(t, n, note) for t, (n, note) in out.items()]


def own_uses(text, entries):
    """Uses of each entry not inside a longer entry, longest entries placed first."""
    taken = bytearray(len(text))
    out = collections.Counter()
    for w in sorted(entries, key=len, reverse=True):
        start = text.find(w)
        while start >= 0:
            end = start + len(w)
            if not any(taken[start:end]):
                out[w] += 1
                taken[start:end] = b"\1" * len(w)
            start = text.find(w, start + 1)
    return out


def read_dropped(path):
    """Words a "!word" line drops for good."""
    if not path.exists():
        return set()
    return {line[1:].split("#", 1)[0].strip() for line in path.read_text(encoding="utf-8").splitlines()
            if line.startswith("!")}


def write_list(epub_path, out_path, min_count, vocab, dict_names):
    text = book_text(epub_path)
    words = vocab | dict_names
    hand = read_list(out_path)
    hand = {w: note for w, note in hand.items() if not w.startswith("!")}
    dropped = read_dropped(out_path)
    gloss = [e for e in glossary_entries(text, words, min_count) if e[0] not in dropped]
    have = {t for t, _, _ in gloss}
    scan = [(w, n) for w, n in find_names(text, min_count, vocab, dict_names) if w not in have and w not in dropped]
    have |= {w for w, _ in scan}
    # Lines added by hand stay, counted afresh.
    extra = [(w, text.count(w)) for w in hand if w not in have and w not in dropped]
    # Counts are uses outside the list's longer entries: 德里克 inside 塞德里克 is not 德里克.
    alone = own_uses(text, have | {w for w, _ in extra})
    gloss = [(t, alone[t], note) for t, _, note in gloss if alone[t] >= min_count]
    scan = [(w, alone[w]) for w, _ in scan if alone[w] >= min_count]
    extra = [(w, alone[w]) for w, _ in extra]
    sections = [
        ("glossary: the book's own names and terms, with their English names",
         sorted(((t, n, hand.get(t) or note) for t, n, note in gloss), key=lambda x: (-x[1], x[0]))),
        ("scan: names found by their sound characters; delete a line that is not a name (or mark it !word)",
         sorted(((w, n, hand.get(w, "")) for w, n in scan), key=lambda x: (-x[1], x[0]))),
        ("added by hand",
         sorted(((w, n, hand[w]) for w, n in extra), key=lambda x: (-x[1], x[0]))),
    ]
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"# names and terms of {epub_path.name} that the dictionaries lack, seen at least {min_count} times\n")
        f.write("# name = note  # uses in the book.  !word drops a word for good.\n")
        for title, rows in sections:
            if not rows:
                continue
            f.write(f"\n# --- {title}\n")
            for w, n, note in rows:
                head = f"{w} = {note}" if note else w
                f.write(f"{head}  # {n}\n")
        if dropped:
            f.write("\n# --- dropped\n")
            for w in sorted(dropped):
                f.write(f"!{w}\n")
    print(f"{out_path}: {len(gloss)} from the glossary, {len(scan)} from the scan, {len(extra)} by hand, "
          f"{len(dropped)} dropped")


def book_title(list_path):
    """"(x) 【精排】哈利·波特终极典藏版 - 苏农 马爱农" -> "哈利·波特终极典藏版": no (x) tag, no
    bracketed edition mark, no authors."""
    title = list_path.stem.split(" - ")[0].strip()
    while True:
        cut = re.sub(r"^\s*(?:\([^)]*\)|（[^）]*）|【[^】]*】|\[[^\]]*\])\s*", "", title)
        if cut == title:
            break
        title = cut
    return title or list_path.stem


def _load_tools():
    import importlib.util
    tools_path = Path(__file__).resolve().parent / "dictionary_tools.py"
    spec = importlib.util.spec_from_file_location("dictionary_tools", tools_path)
    tools = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tools)
    return tools


def char_readings(folders, tools):
    """Hanzi -> tone-marked reading: the one CC-CEDICT names give it most often (德 dé, 思 sī in
    transliterations), else the first reading of its single-character entry."""
    votes = collections.defaultdict(collections.Counter)
    first = {}
    for folder in folders:
        folder = Path(folder)
        stem = tools._find_stem(folder)
        data = (folder / f"{stem}.dict").read_bytes()
        for word, offset, size in tools._parse_all_idx((folder / f"{stem}.idx").read_bytes()):
            text = data[offset:offset + min(size, 200)].decode("utf-8", "ignore")
            m = re.match(r"[【\[]([^】\]]*)[】\]]", text)
            if not m:
                continue
            syllables = [x.rstrip("12345") or x for x in m.group(1).split() if x not in "·・-"]
            chars = [c for c in word if "\u4e00" <= c <= "\u9fff"]
            if len(chars) != len(syllables) or not chars:
                continue
            if len(chars) == 1:
                first.setdefault(chars[0], syllables[0].lower())
            else:
                for c, r in zip(chars, syllables):
                    votes[c][r.lower()] += 1
    readings = dict(first)
    for c, counter in votes.items():
        readings[c] = counter.most_common(1)[0][0]
    return readings


_TONES = {c: t + 1 for marks in ("āáǎà", "ēéěè", "īíǐì", "ōóǒò", "ūúǔù", "ǖǘǚǜ") for t, c in enumerate(marks)}


def _with_tone(syllable):
    """"dé" -> "dé2", "ma" -> "ma5": st-zh-cedict's spelling. Without the digit the gloss box
    takes a capitalised reading for a place tag (DictGloss::isTagToken) and drops it."""
    tone = next((_TONES[c] for c in syllable if c in _TONES), 5)
    return f"{syllable.lower()}{tone}"


def word_reading(word, readings):
    """弗农·德思礼 -> "fú2 nóng2 · dé2 sī1 lǐ3"; None if a character has no reading."""
    groups = []
    for part in re.split(r"[·－\-–]", word):
        syl = [readings.get(c) for c in part]
        if not part or None in syl:
            return None
        groups.append(" ".join(_with_tone(x) for x in syl))
    sep = " · " if "·" in word else " - "
    return sep.join(groups)


def build_notes_dict(list_paths, dictionaries_dir, reading_dicts=()):
    tools = _load_tools()
    readings = char_readings(reading_dicts, tools) if reading_dicts else {}
    entries = collections.defaultdict(list)
    for path in list_paths:
        title = book_title(path)
        for word, note in read_list(path).items():
            if note and not word.startswith("!"):
                # Spelled as the reader looks it up: 阿不思·邓布利多 with whatever dot, so all.
                for w in {word, word.replace("－", "-"), word.replace("－", "–")}:
                    entries[w].append(f"{note} ({title})")
    if not entries:
        print("no notes in the lists: nothing to build")
        return
    out = Path(dictionaries_dir) / NOTES_DICT
    out.mkdir(parents=True, exist_ok=True)
    words = sorted(entries, key=lambda w: (w.lower(), w))  # dictionary_tools.merge order
    dict_bytes = bytearray()
    idx_bytes = bytearray()
    for w in words:
        # [reading] first, as st-zh-cedict writes it: the gloss box shows it above the word.
        reading = word_reading(w.replace("-", "－"), readings) if readings else None
        head = [f"[{reading}]"] if reading else []
        body = "\n".join(head + entries[w]).encode("utf-8")
        idx_bytes += w.encode("utf-8") + b"\0" + len(dict_bytes).to_bytes(4, "big") + len(body).to_bytes(4, "big")
        dict_bytes += body
    idx_bytes = bytes(idx_bytes)
    (out / f"{NOTES_DICT}.dict").write_bytes(dict_bytes)
    (out / f"{NOTES_DICT}.idx").write_bytes(idx_bytes)
    tools._write_ifo(out / f"{NOTES_DICT}.ifo", {
        "bookname": "Book notes (Chinese-English)",
        "wordcount": str(len(words)),
        "idxfilesize": str(len(idx_bytes)),
        "sametypesequence": "m",
    })
    # Rebuilt every time: a stale page index would point past the new entries.
    oft = tools._build_oft(idx_bytes, skip_bytes_after_null=8)
    (out / f"{NOTES_DICT}.idx.oft").write_bytes(oft)
    (out / f"{NOTES_DICT}.idx.oft.cspt").write_bytes(tools._build_cspt(idx_bytes, oft, skip_per_entry=8))
    print(f"{out}: {len(words)} words from {len(list_paths)} list(s)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("books", type=Path, nargs="+", help="EPUB file (several with --notes-dict)")
    ap.add_argument("--min", type=int, default=5, help="keep names seen at least this often (default 5)")
    ap.add_argument("--out", type=Path, help="output file (default: <book>.names)")
    ap.add_argument("--dict", type=Path, nargs="+", metavar="DIR",
                    help="StarDict folders word select uses (zh vocab and names)")
    ap.add_argument("--notes-dict", type=Path, metavar="DIR",
                    help=f"build DIR/{NOTES_DICT} from the notes in the books' lists (lists are not regenerated)")
    args = ap.parse_args()
    if args.notes_dict:
        lists = [b if b.suffix == ".names" else b.with_suffix(".names") for b in args.books]
        build_notes_dict([p for p in lists if p.exists()], args.notes_dict, args.dict or ())
        return
    if len(args.books) != 1 or not args.dict:
        ap.error("making a list takes one book and --dict")
    args.book = args.books[0]
    vocab, dict_names = dict_headwords(args.dict)
    if not vocab:
        sys.exit("no StarDict vocabulary found under --dict")
    write_list(args.book, args.out or args.book.with_suffix(".names"), args.min, vocab, dict_names)


if __name__ == "__main__":
    main()
