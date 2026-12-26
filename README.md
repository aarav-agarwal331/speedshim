# speedshim

Makes pdfplumber, pdfminer.six and PyYAML faster without changing your code or their results.

```python
import speedshim
speedshim.enable()

import pdfplumber  # use it exactly as before
```

| What | Before | After | |
|---|---|---|---|
| pdfplumber: read every object on the page (`page.chars`, `page.rects`, ...) | 20.1 s | 2.1 s | **9x** |
| pdfplumber: the same, then `page.extract_text()` | 22.1 s | 2.4 s | **9x** |
| PyYAML: `yaml.safe_load_all` on 588 config files | 0.75 s | 0.24 s | **3x** |

PDF rows: 16 documents of 5 or more pages (up to 15 pages of each) on a 4-core Linux machine, Python 3.13,
middle one of 5 runs. On pages that are already read, `extract_text()` is about 6x faster and `extract_words()`
about 3x.
YAML gets faster by using the C parser that PyYAML already ships, on files where it gives the same result.

## Same results

The PDF engine was compared with unmodified pdfplumber on more than 4,500 pages from 2,206 PDFs: the test
files of pdf.js, pdfplumber and pdfminer.six, and 1,000 PDFs collected from the web. Every object on every page matched, down to the last digit and to whether
a number is an `int` or a `float`. The one thing ignored is the name of inline images, which pdfminer
takes from a memory address, so it changes on every run anyway.

Words and text were compared on 3,416 pages with text from the same PDFs, with up to 43 calls and settings per
page: 113,459 comparisons, no differences.

When speedshim meets something it does not reproduce exactly, it runs the original code for that page.
That happened on 32 of those pages. `speedshim.status()` shows how often and why:

```python
>>> speedshim.status()["pdfplumber"]
{'fast': 2682, 'fallback': {'vertical writing': 3, ...}, 'text': {...}}
```

PDFs can be damaged or malicious, so the engine was also run on about 16,000 deliberately corrupted files
with memory checking (AddressSanitizer and UBSan) on. It found no memory errors.

It also leaves pdfplumber and pdfminer.six alone if you have a version it was not tested with. Tested: pdfplumber 0.11.9 to
0.11.11 with pdfminer.six 20251230 and 20260107.

## What it does not speed up

- Finding tables. Reading the text inside their cells is faster, but finding the lines and cells is still Python.
- `dedupe_chars` and `extract_text_simple`, which are still Python too.
- `pdfplumber.open(..., laparams=...)` and pdfminer's own `extract_text`. Only parsing is faster there.
- YAML with tabs, tags such as `!!str`, directives, or `?` next to brackets. PyYAML's two parsers can
  disagree on those, so they go to the original.

Differences you could notice: pdfminer's debug log messages are not written, and `page._layout` (private) is
not filled in. `page.layout` still works, but interprets the page again.

## Switching parts on and off

```python
speedshim.enable("pdfplumber", "pdfminer")
speedshim.disable()
```

How it works: [docs/DESIGN.md](https://github.com/aarav-agarwal331/speedshim/blob/main/docs/DESIGN.md). MIT licensed.
