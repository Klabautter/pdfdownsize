#!/usr/bin/env python3
"""Builds the tiny synthetic control PDFs for repeat-scan (deterministic).

usage: make_controls.py <out-dir>

C1_identical          same vector logo, same coordinates, 12 pages     -> exact MUST find
C2_translated         same logo, page-dependent exact translation      -> exact must NOT find, translate MUST find
C2b_perturbed         same logo, coordinates individually perturbed    -> neither may find
C3_binding            logo uses /GS1 gs, /GS1 bound to a different
                      ExtGState object on every page                   -> MUST reject (binding mismatch)
C4_shared_form        logo already in one Form XObject, Do on 12 pages,
                      plus 6 byte-identical separate content streams   -> no hit, counted as already shared / duplicate
C5_clip_text          every logo piece clipped (W n) and text inside
                      the q..Q groups                                  -> MUST skip (clipping/text exclusions)
"""
import os
import random
import sys
import zlib


def logo(dx=0.0, dy=0.0, jitter=None, gs=False, clip=False, text=False):
    """A deterministic ~4 KB vector drawing (several q..Q groups of curves)."""
    rnd = random.Random(42)
    out = []
    for g in range(6):
        out.append("q")
        if gs:
            out.append("/GS1 gs")
        out.append("%.3f %.3f %.3f rg %.2f w" % (rnd.random(), rnd.random(), rnd.random(), 0.5 + g * 0.25))
        if clip:
            out.append("%s %s 120 120 re W n" % (fmt(100 + g * 30 + dx), fmt(200 + dy)))
        if text:
            out.append("BT /F1 9 Tf %s %s Td (piece %d) Tj ET" % (fmt(100 + dx), fmt(100 + g * 10 + dy), g))
        x, y = 100 + g * 30.0, 200 + g * 20.0
        pts = []
        for k in range(14):
            pts.append([x + rnd.uniform(-40, 40), y + rnd.uniform(-40, 40)] * 3)
        segs = []
        for k, p in enumerate(pts):
            p = [round(v, 2) for v in p]
            if jitter is not None:
                p = [v + jitter.choice([0.01, -0.01, 0.02]) for v in p]
            q = [fmt(v + (dx if i % 2 == 0 else dy)) for i, v in enumerate(p)]
            if k == 0:
                segs.append("%s %s m" % (q[0], q[1]))
            else:
                segs.append("%s %s %s %s %s %s c" % tuple(q))
        out.append(" ".join(segs) + " h B")
        out.append("Q")
    return "\n".join(out)


def fmt(v):
    s = ("%.2f" % v).rstrip("0").rstrip(".")
    return "0" if s in ("-0", "") else s


class PDF:
    def __init__(self):
        self.objs = []

    def add(self, body):
        self.objs.append(body)
        return len(self.objs)

    def reserve(self):
        self.objs.append(None)
        return len(self.objs)

    def set(self, n, body):
        self.objs[n - 1] = body

    def stream(self, data, extra=""):
        raw = data.encode("latin-1")
        z = zlib.compress(raw, 9)
        return self.add(b"<< /Length %d /Filter /FlateDecode %s >>\nstream\n" % (len(z), extra.encode()) + z + b"\nendstream")

    def write(self, path, root):
        out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
        offs = []
        for i, b in enumerate(self.objs):
            offs.append(len(out))
            if isinstance(b, str):
                b = b.encode("latin-1")
            out += b"%d 0 obj\n" % (i + 1) + b + b"\nendobj\n"
        x = len(out)
        out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(self.objs) + 1)
        for o in offs:
            out += b"%010d 00000 n \n" % o
        out += b"trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(self.objs) + 1, root, x)
        with open(path, "wb") as f:
            f.write(out)


def build(path, npages, content_fn, resources_fn, extra_objs_fn=None):
    pdf = PDF()
    catalog = pdf.reserve()
    pages = pdf.reserve()
    font = pdf.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    shared = extra_objs_fn(pdf) if extra_objs_fn else {}
    kids = []
    for i in range(npages):
        c = content_fn(pdf, i, shared)
        cid = c if isinstance(c, int) else pdf.stream(c)
        res = resources_fn(pdf, i, font, shared)
        kids.append(pdf.add("<< /Type /Page /Parent %d 0 R /MediaBox [0 0 612 792] /Contents %d 0 R /Resources %s >>" % (pages, cid, res)))
    pdf.set(pages, "<< /Type /Pages /Kids [%s] /Count %d >>" % (" ".join("%d 0 R" % k for k in kids), npages))
    pdf.set(catalog, "<< /Type /Catalog /Pages %d 0 R >>" % pages)
    pdf.write(path, catalog)


def page_text(i):
    return "BT /F1 12 Tf 72 720 Td (Page %d unique body text %s) Tj ET" % (i + 1, "x" * (i * 7 % 23))


def plain_res(pdf, i, font, shared):
    return "<< /Font << /F1 %d 0 R >> >>" % font


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    N = 12

    build(os.path.join(out, "C1_identical.pdf"), N, lambda p, i, s: page_text(i) + "\n" + logo(), plain_res)
    build(os.path.join(out, "C2_translated.pdf"), N,
          lambda p, i, s: page_text(i) + "\n" + logo(dx=10 * i + 0.5, dy=-7 * i), plain_res)
    build(os.path.join(out, "C2b_perturbed.pdf"), N,
          lambda p, i, s: page_text(i) + "\n" + logo(jitter=random.Random(1000 + i)), plain_res)

    def gs_res(pdf, i, font, shared):
        g = pdf.add("<< /Type /ExtGState /CA %s /ca %s >>" % (fmt(0.3 + i * 0.05), fmt(0.3 + i * 0.05)))
        return "<< /Font << /F1 %d 0 R >> /ExtGState << /GS1 %d 0 R >> >>" % (font, g)
    build(os.path.join(out, "C3_binding.pdf"), N, lambda p, i, s: page_text(i) + "\n" + logo(gs=True), gs_res)

    def form_objs(pdf):
        f = pdf.stream(logo(), "/Type /XObject /Subtype /Form /BBox [0 0 612 792] /Resources << >>")
        dup = page_text(99) + "\nq /Fx0 Do Q"
        return {"form": f, "dup": dup}

    def form_content(pdf, i, s):
        if i < 6:
            return s["dup"]  # byte-identical content in separate stream objects
        return page_text(i) + "\nq /Fx0 Do Q"

    def form_res(pdf, i, font, s):
        return "<< /Font << /F1 %d 0 R >> /XObject << /Fx0 %d 0 R >> >>" % (font, s["form"])
    build(os.path.join(out, "C4_shared_form.pdf"), N, form_content, form_res, form_objs)

    build(os.path.join(out, "C5_clip_text.pdf"), N,
          lambda p, i, s: page_text(i) + "\n" + logo(clip=True, text=True), plain_res)


if __name__ == "__main__":
    main()
