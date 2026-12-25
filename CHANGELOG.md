# Changelog

## Unreleased

- Native `extract_words`, `extract_text` (with and without `layout=True`), `extract_text_lines` and `search`
  for pdfplumber, on whole, cropped and filtered pages.
- `speedshim.status()["pdfplumber"]` has a new `"text"` entry for them.
- Integers of exactly 2^53 and just above it are now handed over instead of possibly being rounded.

## 0.1.0

- Native page interpreter for pdfplumber, tokenizer for pdfminer.six, and C parser switch for PyYAML.
