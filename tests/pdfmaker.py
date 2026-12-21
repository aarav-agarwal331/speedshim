"""Builds small PDFs in memory, so tests need no sample files."""

import io


def make_pdf(*contents: bytes, forms: dict[str, bytes] | None = None, mediabox="0 0 612 792", rotate=0) -> io.BytesIO:
    """One page per content stream, with fonts F1 and F2, an image Im1, and the given forms."""
    objects: list[bytes] = [b"", b""]  # catalog and page tree, filled in below

    def add(body: bytes) -> int:
        objects.append(body)
        return len(objects)

    def stream(data: bytes, extra: bytes = b"") -> int:
        return add(b"<< /Length %d %s >>\nstream\n%s\nendstream" % (len(data), extra, data))

    f1 = add(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    f2 = add(
        b"<< /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Odd /FirstChar 32 /LastChar 40"
        b" /Widths [250 300 350.5 400 450 500 550 600 650] /FontDescriptor << /Type /FontDescriptor"
        b" /FontName /ABCDEF+Odd /Flags 32 /Descent -217 /Ascent 900 /FontBBox [-10 -217 1000 900] >> >>"
    )
    image = stream(b"\0", b"/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray")
    fonts = b"/Font << /F1 %d 0 R /F2 %d 0 R >>" % (f1, f2)
    xobjects = b"/Im1 %d 0 R" % image
    for name, data in (forms or {}).items():
        number = stream(
            data, b"/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Matrix [1 0 0 1 5 7] /Resources << %s >>" % fonts
        )
        xobjects += b" /%s %d 0 R" % (name.encode(), number)
    resources = b"<< %s /XObject << %s >> >>" % (fonts, xobjects)
    pages = [
        add(
            b"<< /Type /Page /Parent 2 0 R /MediaBox [%s] /Rotate %d /Resources %s /Contents %d 0 R >>"
            % (mediabox.encode(), rotate, resources, stream(c))
        )
        for c in contents
    ]
    objects[0] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objects[1] = b"<< /Type /Pages /Count %d /Kids [%s] >>" % (len(pages), b" ".join(b"%d 0 R" % p for p in pages))

    out, offsets = bytearray(b"%PDF-1.7\n"), []
    for number, body in enumerate(objects, 1):
        offsets.append(len(out))
        out += b"%d 0 obj\n%s\nendobj\n" % (number, body)
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
    out += b"".join(b"%010d 00000 n \n" % o for o in offsets)
    out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, xref)
    return io.BytesIO(bytes(out))
