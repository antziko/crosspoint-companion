#!/usr/bin/env python3
"""Build the Japanese grammar dictionary from Bee's Ultimate Grammar Dictionary (Yomitan zip).

Writes two copies of the same plain-text entries:
  <out>/jp/grammar.{idx,dat,spx,title}  matcha index: finds grammar stops on the page
  <out>/<stardict-name>/                StarDict (matchaslot=grammar): the gloss box and the
                                        definition page read the entry from here

Each entry reads:
  【reading】
  short meaning
  structure · JLPT level

  ■ source
  prose
  ・example — translation

Images, furigana and the per-source translation notes are dropped. Entries are capped at
--max-entry-bytes, cut at a source boundary.

Usage:
  build_grammar_dict.py bee-en.zip OUT [--matcha ../matcha-reader] [--title "Bee Grammar"]
"""

import argparse
import json
import os
import re
import subprocess
import sys
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEADWORD_SIZE = 32

# Block-level tags start a new line; the rest flow inline.
BLOCK_TAGS = {"div", "li", "ul", "ol", "details", "summary", "p", "table", "tr", "h1", "h2", "h3", "h4"}
# Bee's data- keys whose text is not wanted in the entry.
DROP_KEYS = {"translation", "sourceLevel", "website", "illustration", "ninjalStars", "crossref"}

JAPANESE = re.compile(r"[぀-ヿ㐀-鿿]")


def data_keys(node):
    data = node.get("data") if isinstance(node, dict) else None
    return set(data) if isinstance(data, dict) else set()


def flatten(node, out):
    """Appends node's text to `out` (a list of strings), with "\n" for block boundaries."""
    if isinstance(node, str):
        out.append(node)
        return
    if isinstance(node, list):
        for child in node:
            flatten(child, out)
        return
    if not isinstance(node, dict):
        return
    tag = node.get("tag", "")
    keys = data_keys(node)
    if tag in ("img", "rt", "rp") or keys & DROP_KEYS:
        return
    if tag == "br":
        out.append("\n")
        return
    if "sourceName" in keys:
        out.append("\n■ ")
        flatten(node.get("content", ""), out)
        out.append("\n")
        return
    if "example" in keys or "ninjalExample" in keys:
        parts = []
        for child in node.get("content", []) if isinstance(node.get("content"), list) else [node.get("content", "")]:
            piece = []
            flatten(child, piece)
            text = clean("".join(piece)).replace("\n", " ")
            if text:
                parts.append(text)
        if parts:
            out.append("\n・" + " — ".join(parts) + "\n")
        return
    block = tag in BLOCK_TAGS
    if block:
        out.append("\n")
    flatten(node.get("content", ""), out)
    if block:
        out.append("\n")


def clean(text):
    text = re.sub(r"[ \t　]+", " ", text)
    text = re.sub(r" *\n *", "\n", text)
    return text.strip()


def find(node, key):
    """First node whose data carries `key`."""
    if isinstance(node, dict):
        if key in data_keys(node):
            return node
        return find(node.get("content"), key)
    if isinstance(node, list):
        for child in node:
            hit = find(child, key)
            if hit is not None:
                return hit
    return None


def find_all(node, key, out):
    if isinstance(node, dict):
        if key in data_keys(node):
            out.append(node)
            return
        find_all(node.get("content"), key, out)
    elif isinstance(node, list):
        for child in node:
            find_all(child, key, out)


def text_of(node):
    if node is None:
        return ""
    parts = []
    flatten(node, parts)
    return clean("".join(parts))


def crossref_target(definitions):
    """The headword a "see X" entry points at, or ""."""
    for d in definitions:
        node = find(d, "crossref") if isinstance(d, dict) else None
        if node is not None:
            links = []
            find_links(node, links)
            if links:
                return links[0]
    return ""


def find_links(node, out):
    if isinstance(node, dict):
        if node.get("tag") == "a":
            out.append(text_of(node.get("content", "")))
            return
        find_links(node.get("content"), out)
    elif isinstance(node, list):
        for child in node:
            find_links(child, out)


def entry_text(headword, reading, definitions, max_bytes):
    head = f"【{reading}】" if reading and reading != headword else headword
    lines = [head]
    sources = []
    for d in definitions:
        if isinstance(d, str):
            if d.strip():
                lines.append(clean(d))
            continue
        if not isinstance(d, dict):
            continue
        compact = find(d, "compact")
        meaning = text_of(find(compact, "meaning")) if compact else ""
        structure = text_of(find(compact, "structure")) if compact else ""
        jlpt = text_of(find(compact, "jlpt")) if compact else ""
        if meaning:
            lines.append(meaning.replace("\n", " "))
        meta = " · ".join(x for x in (structure.replace("\n", "; "), jlpt) if x)
        if meta:
            lines.append(meta)
        blocks = []
        find_all(d, "sourceBlock", blocks)
        for b in blocks:
            body = text_of(b)
            if body:
                sources.append(re.sub(r"\n{2,}", "\n", body))
        if not compact and not blocks:
            body = text_of(d)
            if body:
                lines.append(re.sub(r"\n{2,}", "\n", body))
    text = "\n".join(lines)
    omitted = 0
    for s in sources:
        candidate = text + "\n\n" + s
        if len(candidate.encode("utf-8")) > max_bytes:
            omitted += 1
            continue
        text = candidate
    if omitted:
        text += f"\n\n({omitted} more source{'s' if omitted > 1 else ''} omitted)"
    data = text.encode("utf-8")
    if len(data) > max_bytes:  # one source alone too long: cut at a character
        data = data[:max_bytes].decode("utf-8", errors="ignore").encode("utf-8")
    return data


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("zip", help="Bee's Ultimate Grammar Dictionary (Yomitan zip, English edition)")
    ap.add_argument("out", help="output folder")
    ap.add_argument("--matcha", default=os.path.join(os.path.dirname(REPO), "matcha-reader"),
                    help="matcha-reader checkout (for its index writer)")
    ap.add_argument("--title", default="Bee Grammar")
    ap.add_argument("--stardict-name", default="bee-ja-grammar")
    ap.add_argument("--max-entry-bytes", type=int, default=32 * 1024)
    args = ap.parse_args()

    sys.path.insert(0, os.path.join(args.matcha, "tools", "dict_convert"))
    import convert_jmdict  # noqa: E402  (matcha's converter: write_binary + sparse index)

    dropped = {"latin": 0, "long": 0, "empty": 0}
    capped = 0
    terms = []
    with zipfile.ZipFile(args.zip) as z:
        banks = sorted(n for n in z.namelist() if re.match(r"term_bank_\d+\.json$", n))
        for name in banks:
            terms.extend(json.loads(z.read(name)))

    # Bodies first, so a "see X" entry can borrow X's.
    bodies = {}
    for term in terms:
        body = entry_text(term[0], term[1], term[5], args.max_entry_bytes)
        if len(body.decode("utf-8").splitlines()) >= 2:
            bodies.setdefault(term[0], body)

    records = []
    seen = set()
    for term in terms:
        headword, reading, definitions = term[0], term[1], term[5]
        if not JAPANESE.search(headword):
            dropped["latin"] += 1
            continue
        hw = headword.encode("utf-8")
        if len(hw) >= HEADWORD_SIZE:
            dropped["long"] += 1
            continue
        body = entry_text(headword, reading, definitions, args.max_entry_bytes)
        if len(body.decode("utf-8").splitlines()) < 2:
            target = crossref_target(definitions)
            borrowed = bodies.get(target)
            if not borrowed:
                dropped["empty"] += 1
                continue
            # The target's own bytes, so the .dat stores them once.
            body = borrowed
        if (hw, body) in seen:
            continue
        seen.add((hw, body))
        if b"more source" in body[-40:]:
            capped += 1
        records.append((hw, body, 0, 0))

    jp = os.path.join(args.out, "jp")
    convert_jmdict.write_binary(records, jp, name="grammar", title=args.title)
    print(f"records={len(records)} capped={capped} dropped={dropped}")

    stardict = os.path.join(args.out, args.stardict_name)
    subprocess.run([sys.executable, os.path.join(REPO, "scripts", "matcha_dict_to_stardict.py"), jp, stardict,
                    "--name", "grammar", "--title", args.title], check=True)
    subprocess.run([sys.executable, os.path.join(REPO, "scripts", "dictionary_tools.py"), "prep", stardict],
                   check=True)


if __name__ == "__main__":
    main()
