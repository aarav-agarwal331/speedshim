# How speedshim works

## The problem

A PDF page is a small program. This draws "Hi" and a box:

    BT /F1 12 Tf 72 720 Td (Hi) Tj ET
    100 100 50 20 re S

To list what is on the page you have to run it: keep a stack of operands, track the current font, colour and
position, and work out where each letter lands. pdfplumber does that in three passes, all in Python:

1. pdfminer splits the bytes into tokens, a few regular expression calls for each one.
2. pdfminer runs the operators and makes one layout object per letter.
3. pdfplumber turns each layout object into a dictionary with about 24 entries.

speedshim does all three in one pass in C++ and builds only the final dictionaries.

## The files

| File | Job |
|---|---|
| `cpp/num.hpp` | Numbers that remember int or float, and matrix math |
| `cpp/lexer.cpp` | Bytes to tokens |
| `cpp/engine.cpp` | Runs the operators and builds the dictionaries |
| `src/speedshim/_pdfplumber.py` | Connects the engine to pdfplumber: fonts, colour spaces, forms, images |
| `src/speedshim/_pdfminer.py` | Uses the lexer for the rest of pdfminer (file structure, font tables) |
| `src/speedshim/_yaml.py` | Sends safe YAML to PyYAML's own C parser |

## Matching exactly is the hard part

Being fast is easy if the output may differ a little. These are the places where it would have.

**Floating point.** `(a + b) + c` and `a + (b + c)` can differ in the last digit. Every formula in `num.hpp`
adds and multiplies in the same order as pdfminer. Compilers may also fuse a multiply and an add into one
instruction that rounds once instead of twice, which Apple Silicon does by default, so `CMakeLists.txt` turns
that off with `-ffp-contract=off`.

**Int or float.** Python keeps `1` and `1.0` apart, and a page matrix often holds ints. `Num` stores a double
and an `is_int` flag, and int with int stays int. Python ints also have no negative zero and never overflow,
so `make()` removes negative zeros and gives up past 2^53.

**Bugs in the original.** After a page draws a form (a reusable drawing), pdfminer forgets to put the page's
matrix back. Text drawn next lands in the wrong place until another operator resets it. The results have to
match, so the engine has the same bug: see `device_ctm_`. The comparison on real PDFs is what found this.

**Small things nobody would guess.** `-0` in a PDF is the int 0, but `-0.` is the float -0.0, and both can show
up in results. An operator such as `Tf` still works in pdfminer with a stray non-text byte after it, so the
engine hands those pages over.

**Marked content.** pdfplumber labels "the most recent object" after each paint operator, even when that
operator drew nothing. So an operator can relabel an older object, and the engine does too.

## Giving up safely

Copying every rare case would be slow to write and easy to get wrong. Instead the engine throws `Bail` for
anything unusual: a wrong operand type, vertical text, or any case where pdfminer would log a warning.
`_parse_objects` catches it, throws away the partial result, and runs the original function on that page.

This works because the engine changes nothing outside itself until it finishes. A page is either fully
native or fully original.

## Where the speed comes from

- **One pass.** No layout objects are made only to be converted.
- **Font answers are cached.** The engine asks Python for a letter's text and width once per font.
- **Dictionaries are copied, not built.** Letters drawn by one operator share their font, colour and size.
  The engine fills one dictionary, copies it for each letter, and changes the parts that differ.
- **Number parsing.** `12.34` becomes `1234 / 100`. Both are exact in a double, so one division gives the
  correctly rounded answer. Longer numbers go to Python's own converter.
- **Garbage collection is paused** while a page is built. Otherwise Python keeps scanning thousands of new
  dictionaries that are all still in use.

## How it is tested

The tests hold no stored answers. Each one runs the original and the shim on the same input and compares
`repr()` of everything.

- One small PDF per operator and edge case, at four rotations and with a shifted page box.
- Random drawings and random bytes, made by Hypothesis.
- 2,206 real PDFs, outside this repository because of their size and licences. 1,000 of them are a slice of
  the CC-MAIN-2021-31-PDF-UNTRUNCATED web crawl, which turned up two mismatches the test files had not.
- About 16,000 corrupted files with AddressSanitizer and UBSan, which report memory errors and undefined
  behaviour. PDFs come from strangers, and a mistake in C++ can be a security hole.
- pdfplumber's and pdfminer's own test suites, with speedshim on. The only new failure is a pdfplumber test
  that reads the private `page._layout`.

## What comes next

1. Words and text (`extract_words`, `extract_text`), now the slowest step in reading a document.
2. Tables: finding lines, crossings and cells.
3. pdfminer's layout analysis, for people who use pdfminer directly.
4. Vertical writing, the most common reason for handing a page over.
