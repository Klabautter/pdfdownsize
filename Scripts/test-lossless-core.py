#!/usr/bin/env python3
"""Focused headless bridge regressions. Requires pikepdf, Pillow, fonttools.
Usage: python test-lossless-core.py <lossless-core-cli> <artifact-dir>
Run under the shared verify.lock on the overnight test machine.
"""
import io
import json
from pathlib import Path
import re
import subprocess
import sys
import zlib
import pikepdf as p
from PIL import Image, ImageCms
from fontTools.ttLib import TTFont

CLI = str(Path(sys.argv[1]).resolve())
OUT = Path(sys.argv[2]).resolve()
OUT.mkdir(parents=True, exist_ok=True)
N, D, A = p.Name, p.Dictionary, p.Array
rows = []

def image(pdf, raw, w=16, h=16, bits=8, extra=None):
    s = pdf.make_stream(raw)
    s.update(D(Type=N.XObject, Subtype=N.Image, Width=w, Height=h,
               BitsPerComponent=bits, ColorSpace=N.DeviceGray))
    if extra: s.update(extra)
    return s

def page_with(pdf, xobjects):
    page = pdf.add_blank_page(page_size=(220, 160))
    page.Resources = D(XObject=D(**xobjects))
    page.Contents = pdf.make_stream(b'q 90 0 0 90 10 20 cm /A Do Q q 90 0 0 90 115 20 cm /B Do Q')
    return page

def check(name, pdf, op, expected, args=()):
    source, dest = OUT / (name + '.pdf'), OUT / (name + '-out.pdf')
    pdf.save(source, compress_streams=False, object_stream_mode=p.ObjectStreamMode.disable)
    result = subprocess.run([CLI, op, str(source), str(dest), *map(str, args)],
                            capture_output=True, text=True, check=True)
    for key, value in expected.items():
        assert re.search(r'\b' + key + '=' + str(value) + r'\b', result.stdout), (name, result.stdout)
    # Both independent renderers must agree exactly with their own source raster.
    for tool in ('poppler', 'gs'):
        def render(path):
            if tool == 'poppler': cmd = ['pdftoppm', '-r', '110', str(path)]
            else: cmd = ['gs', '-q', '-dSAFER', '-dBATCH', '-dNOPAUSE', '-sDEVICE=ppmraw', '-r110', '-sOutputFile=-', str(path)]
            return subprocess.run(cmd, capture_output=True, check=True).stdout
        assert render(source) == render(dest), (name, tool)
    def text(path): return subprocess.run(['pdftotext', '-q', str(path), '-'], capture_output=True, check=True).stdout
    assert text(source) == text(dest), name
    subprocess.run(['qpdf', '--check', str(dest)], capture_output=True, check=True)
    rows.append(dict(case=name, operation=op, stats=result.stdout.strip(), pixel_poppler=True, pixel_gs=True, text=True))
    (OUT / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')
    print(name + ': PASS', flush=True)

# /Matrix numeric normalization, differing placement, and tag identity.
for name, matrix, tagged, expected in [('forms-same', False, False, 1), ('forms-matrix', True, False, 0), ('forms-tagged', False, True, 0)]:
    with p.Pdf.new() as pdf:
        forms = []
        for i in range(2):
            f = pdf.make_stream(b'0.5 g 0 0 1 1 re f')
            f.update(D(Type=N.XObject, Subtype=N.Form, BBox=A([0, 0, 1, 1]),
                       Matrix=A([1, 0, 0, 1, i if matrix else 0, 0]), Resources=D()))
            if name == 'forms-same' and i: f.Matrix = A([1.0, 0.0, 0.0, 1.0, 0.0, 0.0])
            if tagged: f.StructParents = i
            forms.append(f)
        page_with(pdf, dict(A=forms[0], B=forms[1]))
        check(name, pdf, 'dedup', dict(streams=expected))

with p.Pdf.new() as pdf:
    # The low seven padding bits are not samples in a width-9, 1-bit row.
    a = image(pdf, b'\x80\x80' * 16, w=9, bits=1)
    b = image(pdf, b'\x80\xff' * 16, w=9, bits=1)
    page_with(pdf, dict(A=a, B=b))
    check('packed-padding', pdf, 'dedup', dict(streams=1))

with p.Pdf.new() as pdf:
    data = bytes(range(16)) * 16
    a, b = image(pdf, data), image(pdf, data)
    a.write(zlib.compress(data), filter=N.FlateDecode)
    b.write(data.hex().encode() + b'>', filter=N.ASCIIHexDecode)
    page_with(pdf, dict(A=a, B=b))
    check('lossless-filters', pdf, 'dedup', dict(streams=1))

with p.Pdf.new() as pdf:
    # Same JPEG bytes, different valid ColorTransform: raw comparisons MUST
    # retain DecodeParms. Successful pipeStreamData != decoded filter chain.
    buf = io.BytesIO()
    Image.new('RGB', (16, 16), (90, 150, 210)).save(buf, format='JPEG')
    imgs = []
    for transform in (0, 1):
        s = image(pdf, b'', extra=D(ColorSpace=N.DeviceRGB))
        s.write(buf.getvalue(), filter=N.DCTDecode, decode_parms=D(ColorTransform=transform))
        imgs.append(s)
    page_with(pdf, dict(A=imgs[0], B=imgs[1]))
    check('jpeg-decodeparms', pdf, 'dedup', dict(streams=0))

for name, inverted, matte, parent_mask, expected in [
    ('opaque-mask', False, False, False, 0),
    ('opaque-inverted-packed', True, False, False, 0),
    ('opaque-matte-kept', False, True, False, 0),
    ('parent-mask-kept', False, False, True, 0),
    ('nonopaque-kept', False, False, False, 0)]:
    with p.Pdf.new() as pdf:
        data = b'\0' * 32 if inverted else b'\xff' * 256
        if name == 'nonopaque-kept': data = b'\0' + data[1:]
        mask = image(pdf, data, bits=1 if inverted else 8)
        if inverted: mask.Decode = A([1, 0])
        if matte: mask.Matte = A([0])
        a = image(pdf, b'\x66' * 256, extra=D(SMask=mask))
        if parent_mask: a.Mask = A([0, 0])
        page_with(pdf, dict(A=a, B=a))
        check(name, pdf, 'mask', dict(fitted=expected))

with p.Pdf.new() as pdf:
    profile = ImageCms.ImageCmsProfile(ImageCms.createProfile('sRGB')).tobytes()
    imgs = []
    for i in range(2):
        icc = pdf.make_stream(profile)
        icc.N = 3
        cs = pdf.make_indirect(A([N.ICCBased, icc]))
        imgs.append(image(pdf, b'\x80' * (16 * 16 * 3), extra=D(ColorSpace=cs)))
    page_with(pdf, dict(A=imgs[0], B=imgs[1]))
    check('fixedpoint-icc', pdf, 'dedup', dict(streams=2, objects=1))

with p.Pdf.new() as pdf:
    # Unknown semantics are not discarded simply because payloads match.
    a, b = pdf.make_stream(b'font-program'), pdf.make_stream(b'font-program')
    a.Length1, b.Length1 = 12, 13
    pdf.Root.Probe = A([a, b])
    pdf.add_blank_page(page_size=(220, 160))
    check('font-stream-dictionary', pdf, 'dedup', dict(streams=0))

font_path = Path('/System/Library/Fonts/Supplemental/Arial.ttf')
font_bytes = font_path.read_bytes()
tt = TTFont(font_path)
cmap = tt.getBestCmap()
gids = {c: tt.getGlyphID(cmap[ord(c)]) for c in 'AZ'}

def cid(pdf, file, char):
    desc = pdf.make_indirect(D(Type=N.FontDescriptor, FontName=N.TestFont, Flags=32,
        FontBBox=A([0, -250, 1200, 1000]), ItalicAngle=0, Ascent=900, Descent=-250,
        CapHeight=700, StemV=80, FontFile2=file))
    mapping = pdf.make_stream(b'\0\0' + gids[char].to_bytes(2, 'big'))
    child = pdf.make_indirect(D(Type=N.Font, Subtype=N.CIDFontType2, BaseFont=N.TestFont,
        CIDSystemInfo=D(Registry='Adobe', Ordering='Identity', Supplement=0),
        FontDescriptor=desc, DW=600, W=A([1, A([600])]), CIDToGIDMap=mapping))
    to_unicode = pdf.make_stream(('''/CIDInit /ProcSet findresource begin 12 dict begin begincmap
/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def
/CMapName /Test def /CMapType 2 def 1 begincodespacerange <0000> <FFFF> endcodespacerange
1 beginbfchar <0001> <%04X> endbfchar endcmap CMapName currentdict /CMap defineresource pop end end''' % ord(char)).encode())
    return pdf.make_indirect(D(Type=N.Font, Subtype=N.Type0, BaseFont=N.TestFont,
        Encoding=N('/Identity-H'), DescendantFonts=A([child]), ToUnicode=to_unicode))

for name in ('cid-map', 'cid-shared', 'editable-dr', 'inherited-form', 'direct-font'):
    with p.Pdf.new() as pdf:
        file = pdf.make_stream(font_bytes)
        file.Length1 = len(font_bytes)
        f1 = cid(pdf, file, 'A')
        page = pdf.add_blank_page(page_size=(220, 160))
        page.Resources = D(Font=D(F1=f1))
        page.Contents = pdf.make_stream(b'BT /F1 30 Tf 20 100 Td <0001> Tj ET')
        args = ()
        if name == 'cid-shared':
            f2 = cid(pdf, file, 'Z')
            page.Resources.Font.F2 = f2
            page.Contents = pdf.make_stream(b'BT /F1 30 Tf 20 100 Td <0001> Tj /F2 30 Tf 70 0 Td <0001> Tj ET')
        elif name == 'editable-dr':
            field = pdf.make_indirect(D(FT=N.Tx, T='editable', V='AZ', DA='/F1 12 Tf', Rect=A([0, 0, 100, 30]), Subtype=N.Widget, Type=N.Annot, P=page.obj))
            pdf.Root.AcroForm = D(DR=D(Font=D(F1=f1)), DA='/F1 12 Tf', Fields=A([field]))
            page.Annots = A([field])
        elif name == 'inherited-form':
            form = pdf.make_stream(b'BT 70 100 Td <0001> Tj ET')
            form.update(D(Type=N.XObject, Subtype=N.Form, BBox=A([0, 0, 220, 160]), Resources=D()))
            page.Resources.XObject = D(X=form)
            page.Contents = pdf.make_stream(b'BT /F1 30 Tf 20 100 Td <0001> Tj ET /X Do')
        elif name == 'direct-font':
            page.Resources.Font.F1 = D(dict(f1.items()))
        expected = 1 if name == 'cid-map' else 2 if name == 'cid-shared' else 0
        check(name, pdf, 'font', dict(subset=expected))
        if name == 'cid-shared':
            # PDF serialization preserves IDs with object streams disabled.
            with p.Pdf.open(OUT / (name + '.pdf')) as saved:
                ids = [saved.pages[0].Resources.Font[k].objgen[0] for k in ('/F1', '/F2')]
            check('cid-shared-partial', pdf, 'selected', dict(subset=0), args=ids[:1])
            check('cid-shared-selected', pdf, 'selected', dict(subset=2), args=ids)

(OUT / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')
print(f'{len(rows)} regressions passed')
