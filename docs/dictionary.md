# Dictionary

## Supported Format

The reader supports **StarDict** dictionaries. When searching for dictionaries online, look for "StarDict format" or files with `.dict`, `.idx`, and `.ifo` extensions.

A dictionary folder typically contains:

- `.dict` or `.dict.dz` -- definition data (`.dz` is compressed and will be decompressed automatically on first use)
- `.idx` -- word index (required)
- `.ifo` -- metadata such as dictionary name and word count (recommended)
- `.syn` -- alternate forms and synonyms (optional, enhances lookup coverage)

Minimum requirement: `.dict` (or `.dict.dz`) and `.idx`. Without `.ifo`, the dictionary will still work but metadata and styled definition rendering may be limited.

### Definition content types

The `.ifo` file declares its content type in `sametypesequence`, shown as **Type** on the dictionary info screen (highlight a dictionary in Settings -> Dictionary and hold Confirm for one second):

| Type | Meaning | Rendering |
|------|---------|-----------|
| `h`  | HTML | Styled -- bold, italic, headings, lists, block quotes |
| `x`  | XDXF | Styled -- same renderer; `<k>` headwords are dropped as duplicates of the title bar, `<abr>`/`<ex>` render italic, and `<c>` colours are ignored on the mono display |
| `m`  | Plain text | Drawn as-is |

`h` and `x` share one tag table, so a dictionary declaring either type is parsed rather than printed. A dictionary that declares `m` but actually contains markup will show its tags on screen -- that is the `.ifo` being wrong, and the **View Raw** button on the info screen will confirm it.

---

## Setting Up a Dictionary

1. Copy your dictionary folder(s) to one of these directories on the SD card:
   - `/.dictionaries/` (checked first)
   - `/dictionaries/`
2. Open **Settings -> Dictionary** on the device.
3. Select a dictionary from the list.

To view a dictionary's metadata before selecting it, long-press the entry. The info screen shows the dictionary name, word count, alternate form count, and type. Press **Confirm** to see the raw info file, or **Back** to return to the list.

To deselect the current dictionary, select **None** from the list.

### Preparation

Some dictionaries need to be prepared before first use -- typically those downloaded in compressed form. When you select such a dictionary, a confirmation screen lists the required steps (decompression, index generation). Press **Confirm** to proceed or **Back** to cancel.

Preparation runs on-device and can take a few seconds to several minutes depending on dictionary size. Progress is shown step by step. If preparation fails or is cancelled, the previous dictionary selection is kept.

Once prepared, the dictionary is ready for all future use without repeating this step.

---

## Looking Up a Word

The **Look Up Word** option in the reader menu is only visible when a dictionary is active.

1. Open the reader menu and choose **Look Up Word**.
2. The page becomes a word-select overlay -- one word is highlighted, initially near the centre of the page.
3. Use **Up/Down** to move between rows, **Left/Right** to move between words on the same row.
4. Press **Confirm** to look up the highlighted word.
5. Press **Back** to exit word-select without looking anything up.

### Quick Lookup (Hold to Look Up)

If **Dictionary Hold to Look Up** is enabled in Settings, holding **Confirm** in the reader enters word-select directly, skipping the reader menu. The overlay appears after a brief hold. Release and navigate to a word as usual.

This setting is off by default.

### Inline Gloss Box

With **Inline Gloss Box** enabled (Settings -> Reader -> Dictionary), word-select looks the highlighted word up as you move the cursor and shows up to three rows of its entry in a box drawn over the page. **Left/Right** becomes scan-and-read: no Confirm, no full definition screen, no Back. **Confirm** still opens the full definition screen, with lookup history and flashcard enrollment as usual.

The box sits directly **above** the row you are on, so the meaning appears where your eye already is and the rows it covers are ones you have already read. When the cursor is too near the top of the page for the box to fit above, it goes directly below instead. It stays put while you scan along a row and moves only when you change rows -- and the screen does one clean refresh when it moves, which is what stops it leaving a trail behind it as it walks down the page.

It is deliberately narrow in scope, and stays off unless all of the following hold:

- The active dictionary is **plain text**: a folder named `st-...`, or an `.ifo` declaring `sametypesequence=m`. HTML and XDXF dictionaries are not supported here (their parser needs more RAM than this screen has to spare) -- the box simply does not appear.
- The dictionary has been prepared, so it has an index sidecar (`.idx.oft` or `.idx.oft.cspt`). Without one, each lookup would scan the whole index, which is far too slow to do on every keypress. Run **Prepare** on the dictionary first.
- There is room on the page for the box plus at least two rows of text outside it, and enough free heap.
- You are not selecting a phrase: during a long-press multi-word selection the box is hidden, since the highlight then spans rows the box would have to sit inside.

In a Chinese entry the **pinyin is shown bold**, so the pronunciation is separable from the meaning at a glance. It is the first bracketed run on the entry's first line -- the `[pin1 yin1]` in `拼音 [pin1 yin1] /pinyin/` -- brackets included. An entry with no such run, or one whose brackets are empty, unclosed or too far into the text to be a reading, simply gets no bold.

Entries longer than three rows end with `...`; open the full definition for the rest. A word that is not in the dictionary shows **Not found** in the box -- unlike Confirm, the inline lookup does not try stems, alternate forms or suggestions, because each of those is another SD card read on a path that runs every time you move the cursor.

This setting is off by default.

#### Japanese: forms and grammar

When a Japanese word is shown through its dictionary form, the box names the forms it went through, inner first: 食べなかった shows `(negative · past)` before 食べる's meaning, 待っています shows `(progressive · polite)`. Honorific お〜になる and humble お〜する read as the verb itself: お帰りになる shows 帰る `(honorific)`, お待ちしております shows 待つ `(humble progressive · polite)`.

With a Japanese **grammar dictionary** installed, a grammar pattern that follows a verb or i-adjective is a stop of its own: in 食べる前に手を洗う the stops are 食べる / **前に** / 手 / 洗う, and 前に shows **Grammar** and its short meaning. The same 前 after a noun (机の前に) stays a plain word. **Confirm** on a grammar stop opens the full grammar entry.

Grammar never changes how a page is split into words.

To install one, build it from [Bee's Ultimate Grammar Dictionary](https://github.com/bee-san/bees-ultimate-grammar-dictionary) (the English Yomitan zip) with a matcha-reader checkout beside this repository:

```bash
python3 scripts/build_grammar_dict.py bee-en.zip out/
```

Copy `out/jp/grammar.*` into the same `jp` folder that holds `vocab.idx`, and `out/bee-ja-grammar/` into your dictionaries folder. Both are needed: the first finds the stops, the second is what the box and the definition screen read.

### How Lookup Works

When you select a word, the reader searches for it in this order:

1. **Direct match** -- the word is found as-is in the dictionary index.
2. **Stemming** -- the reader automatically tries common word forms (plurals, verb conjugations, comparatives). For example, "running" finds "run".
3. **Alternate forms** -- if the dictionary includes a synonym/alternate forms file and no match was found yet, a prompt appears. Press **Confirm** to search alternate forms, or **Back** to skip.
4. **Suggestions** -- if nothing matched, a list of similar words from the dictionary is shown. Select one to view its definition.
5. **Not found** -- if no matches or suggestions exist, a not-found message appears. Press **Back** to return to word-select, or **Confirm** to exit to the reader.

---

## The Definition Screen

When a word is found, the definition screen shows the headword at the top and the definition text below.

- **PageForward / Right** -- next page (for long definitions)
- **PageBack / Left** -- previous page
- **Confirm** (labelled **Look Up Word**) -- enter word-select mode on the definition text (see Chaining Lookups below)
- **Back** (short press) -- return to the previous screen
- **Back** (long press) -- exit all the way back to the reader

### Definition Font Settings

The definition viewer has its own font settings, independent of the reader font:

- **Definition Font Family** -- choose a different font family for definitions, or leave as Global to match the reader font.
- **Definition Font Size** -- choose a different size for definitions, or leave as Global to match the reader font.

Both settings are in **Settings**.

---

## Chaining Lookups

From a definition screen, you can look up any word within the definition text without returning to the reader.

1. Press **Confirm** (**Look Up Word**) on the definition screen.
2. A word in the definition becomes highlighted. Navigate to any word and press **Confirm**.
3. A new definition screen opens for that word.
4. You can chain further -- press **Look Up Word** again from the new definition.
5. Short-press **Back** to exit word-select and return to the current definition.
6. Short-press **Back** again to go back through the chain (each press returns to the previous definition).
7. Long-press **Back** at any point to exit directly to the reader.

Going back returns you to each prior definition **on the page you were reading** when you chained away from it, not the first page.

**Chain depth limit:** the chain can hold at most as many entries as the **Dictionary History Limit** (Settings). If you chain deeper than that, the oldest chain entries are dropped to match the history window, so backing out eventually returns you to the reader rather than to an entry that has scrolled out of history.

---

## Phrase / Multi-word Lookup

In word-select mode, you can select a sequence of words to look up as a phrase.

1. Navigate to the first word of the phrase.
2. Long-press **Confirm** to anchor on that word.
3. Use the navigation buttons to extend (or shrink) the selection to cover the full phrase. All selected words are highlighted.
4. Short-press **Confirm** to look up the selected phrase.
5. Press **Back** to cancel and return to single-word select mode.

Multi-word select works in both the reader word-select and the definition word-select.

**Limitation:** Multi-word selection cannot span a page boundary. If a phrase crosses from one page to the next, only the words on the current page are available for selection. As a workaround, reduce the reader font size so more words fit on a single page, perform the lookup, then restore the original font size.

---

## Per-Book Dictionary

Each book can have its own dictionary, independent of the global setting.

1. Open the reader menu and choose **Book Dictionary**.
2. Select a dictionary from the picker. If the dictionary needs preparation, the same preparation flow runs as described in Setting Up.
3. The per-book choice is saved and restored each time the book is opened.
4. To remove the override, open **Book Dictionary** and select **Use Global**. The picker shows the current global dictionary name in parentheses next to Use Global.

The global dictionary is automatically restored whenever the book is closed. Changing a book's dictionary does not affect the global setting or other books.

---

## Katakana Word List (Japanese Books)

Japanese books are full of katakana names and loanwords the dictionary does not know (ダーズリー, ハリー・ポッター). Without help, word select cuts them into dictionary-sized pieces. A per-book list makes them select as one word:

```bash
python3 scripts/katakana_words.py "/path/to/book.epub"          # writes book.katakana next to it
python3 scripts/katakana_words.py /path/to/folder --min 3       # every EPUB in a folder
```

Copy `<book>.katakana` onto the SD card in the same folder as the EPUB, with the same name. The script keeps every katakana word (2-16 characters) the book uses at least `--min` times (default 3), each `・`-joined name as a whole and each of its parts. The file is plain text, one word per line, `#` starts a comment, so you can add or delete words by hand.

- A listed word is selected whole wherever it starts a katakana run, and the longest listed word wins (ハリー・ポッター over ハリー).
- A `・` name no dictionary holds whole is looked up by its parts, shown together and labelled (ハリー, ポッター).
- Editing the list redoes the cached page segmentation automatically. Without a list nothing changes.

### Book notes

Made-up names, spells and sound effects (ダンブルドア, レヴィオーサ, ドサッ) are in no dictionary. Give such a word a note in the list, then build the shared **Book notes** dictionary from all your lists:

```text
ダンブルドア = Dumbledore, headmaster of Hogwarts  # 164 no-dict
```

```bash
# tag words none of these dictionaries has with "no-dict" (notes you wrote are kept)
python3 scripts/katakana_words.py BOOK.epub --check-dict /path/to/jmdict-ja-en /path/to/jmnedict-ja-names
# build booknotes-ja-en from the notes of every list in the folder
python3 scripts/katakana_words.py /path/to/books --notes-dict /path/to/.dictionaries
```

Copy `booknotes-ja-en/` into `/.dictionaries/` on the SD card and turn on **Try Other Dictionaries**. When the main dictionary misses a word, the reader then searches the other Japanese dictionaries (JMnedict, Book notes) on its own, in the definition screen and the gloss box alike. Each note ends with the book it came from. One Book notes dictionary serves every book: re-run `--notes-dict` after adding notes or books.

---

## Lookup History

Each book maintains its own lookup history, accessible from the reader menu.

1. Open the reader menu and choose **Lookup History**.
2. Each entry shows the searched word and a status indicator:
   - Checkmark -- found directly
   - Tilde (~) -- resolved via stemming
   - Question mark (?) -- reached via the suggestions screen
   - X -- not found
3. Select any entry and press **Confirm** to look it up again. Press **Back** from the definition to return to the history screen.
4. To delete an entry, long-press **Confirm** on it. A confirmation popup appears -- press **Confirm** to delete, or **Back** to cancel.

The history list is capped at the **Dictionary History Limit** value in Settings. When the cap is reached, the oldest entry is removed to make room for the new one. This limit also bounds how deep a chained lookup can go back (see Chaining Lookups): the back-navigation chain references the history list, so it cannot return to a word that has scrolled out of it.

---

## IPA Phonetic Characters

Dictionary definitions containing IPA phonetic transcriptions (pronunciation symbols like /ˈæp.əl/) are rendered using a dedicated built-in font that covers all standard IPA characters. IPA symbols appear automatically in this font regardless of your chosen reading font or size.

If you see a filled diamond where a pronunciation symbol should appear, that character is outside the supported IPA range.

---

## Offline Dictionary Tools

A command-line tool is included for working with StarDict dictionaries on your computer, without the device. It requires Python 3 and has no external dependencies.

### Pre-processing

Replicate the on-device preparation steps (decompression and index generation) on your computer:

```bash
python3 scripts/dictionary_tools.py prep /path/to/dictionary-folder
```

This is useful for pre-processing large dictionaries before copying them to the SD card, avoiding the longer on-device preparation time.

The command produces (when applicable) `.dict`, `.syn`, `.idx.oft`, `.syn.oft`, and `.idx.oft.cspt`. The `.idx.oft` and `.idx.oft.cspt` files are accelerator indexes used at lookup time; if you copy a dictionary folder by hand, include them so the device skips on-device generation. The device will regenerate any that are missing on first use.

### Looking Up a Word

Look up a word from the command line:

```bash
python3 scripts/dictionary_tools.py lookup /path/to/dictionary-folder apple
```

Prints the definition to stdout. The dictionary must be prepared first (either on-device or via `prep`).

### Merging Dictionaries

Combine two or more StarDict dictionaries into a single monolithic dictionary:

```bash
python3 scripts/dictionary_tools.py merge \
  --source /path/to/dict-a \
  --source /path/to/dict-b \
  --output /path/to/merged-dict
```

Specify `--source` once per dictionary to include. The merged output contains the full union of all headwords and synonyms. When the same word appears in multiple sources, definitions are concatenated in source order.

Source dictionaries must be prepared (decompressed `.dict` files) before merging. The output is a complete, ready-to-use StarDict dictionary that can be copied directly to the SD card.

## Where to find dictionaries

> credit to https://github.com/koreader/koreader/wiki/Dictionary-support for the list.

- The [reader.dict](https://www.reader-dict.com) (ex "BoboTiG/ebook-reader-dict") project provides StarDict version of daily dumps of [Wiktionary](https://www.wiktionary.org/) monolingual dictionaries for a variety of languages. It also provides [non-free multilingual](https://www.reader-dict.com) dictionaries.
- The [WikDict](https://www.wikdict.com) project provides free bilingual dictionaries based on [Wiktionary](https://www.wiktionary.org/) for a lot of language pairs. StarDict versions can be [downloaded from here](https://download.wikdict.com/dictionaries/stardict/).
- The [`Vuizur/Wiktionary-Dictionaries`](https://github.com/Vuizur/Wiktionary-Dictionaries) repository contains dictionaries based on [Wiktionary](https://www.wiktionary.org/) from many languages to English, including English-English.
- The [DictInfo](https://www.dictinfo.com/) website provides outdated monolingual dictionaries based on [Wiktionary](https://www.wiktionary.org/).
- The [Firedict site](https://tuxor1337.frama.io/firedict/dictionaries.html) contains a list of freely available dictionaries.
- [wiktionary_stardict](https://xxyzz.github.io/wiktionary_stardict/): update monthly.
- [Fictionaries](https://fictionary.gumroad.com/) provides dictionaries for various speculative fiction books and series.
- [World Factbooks Archive](https://github.com/MilkMp/CIA-World-Factbooks-Archive-1990-2025) provides 36 years of CIA's World Factbook dictionaries in StarDict format.
- [StarDict-Hebrew](https://github.com/Uri-Tauber/StarDict-Hebrew) Hebrew-English StarDict versions of Babylon dictionaries.
