# Changelog

## 0.2.0 (2026-12-26)

- Native `extract_words`, `extract_text` (with and without `layout=True`), `extract_text_lines` and `search`
  for pdfplumber, on whole, cropped and filtered pages.
- `speedshim.status()["pdfplumber"]` has a new `"text"` entry for them.
- Code that replaces pdfplumber's or pdfminer's page-reading methods now runs. 0.1.0 ignored it.
- Changing `pdf.unicode_norm` between pages now takes effect.
- Hand-over reasons in `speedshim.status()` are cut to 100 characters and 200 kinds, because a PDF can choose their text.
- Integers of exactly 2^53 and just above it are now handed over instead of possibly being rounded.

## 0.1.0

- Native page interpreter for pdfplumber, tokenizer for pdfminer.six, and C parser switch for PyYAML.
