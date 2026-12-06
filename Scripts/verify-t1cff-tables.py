#!/usr/bin/env python3
"""Prüft die Type1→CFF-Datentabellen in pdfcore.cc gegen fontTools 4.69.1.

Die Tabellen (CFF Standard Strings, PostScript StandardEncoding) sind
normative Spezifikationsdaten (Adobe TN #5176 Appendix A/B, PLRM3 E.6).
pdfcore.cc übernimmt sie maschinell aus fontTools (MIT); dieses Skript
macht die Übernahme reproduzierbar nachprüfbar:

    python3 -I Scripts/verify-t1cff-tables.py <fonttools-4.69.1-py3-none-any.whl> Vendor/pdfcore/src/pdfcore.cc

Das Wheel wird nur als Daten gelesen (zipfile + ast.literal_eval, kein
Import, keine Ausführung) und vorher gegen den PyPI-SHA-256 geprüft.
Bezug: https://pypi.org/project/fonttools/4.69.1/  (py3-none-any-Wheel)
Exit 0 = identisch, 1 = Abweichung/Fehler.
"""
import ast
import hashlib
import re
import sys
import zipfile

WHEEL_SHA256 = "20e9dfac71694d9eeae48bb53c877bdf43b914794d69a769940728a1929cc835"


def list_literal(source: str, name: str):
    for node in ast.parse(source).body:
        if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == name for t in node.targets):
            return ast.literal_eval(node.value)
    raise SystemExit(f"{name} nicht gefunden")


def c_array(source: str, name: str):
    m = re.search(r"static char const\* const " + re.escape(name) + r"\[(\d+)\] = \{(.*?)\};", source, re.S)
    if not m:
        raise SystemExit(f"{name} nicht in pdfcore.cc")
    items = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(2))
    if len(items) != int(m.group(1)):
        raise SystemExit(f"{name}: {len(items)} Einträge, deklariert {m.group(1)}")
    return items


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 1
    wheel, cc = sys.argv[1], sys.argv[2]
    digest = hashlib.sha256(open(wheel, "rb").read()).hexdigest()
    if digest != WHEEL_SHA256:
        print(f"FEHLER: Wheel-SHA-256 {digest} ≠ {WHEEL_SHA256}")
        return 1
    with zipfile.ZipFile(wheel) as z:
        strings = list_literal(z.read("fontTools/cffLib/__init__.py").decode("utf-8"), "cffStandardStrings")
        encoding = list_literal(z.read("fontTools/encodings/StandardEncoding.py").decode("utf-8"), "StandardEncoding")
    src = open(cc, encoding="utf-8").read()
    ok = True
    for name, want in (("t1cffStandardStrings", strings), ("t1cffStandardEncoding", encoding)):
        got = c_array(src, name)
        if got != list(want):
            diffs = [i for i in range(max(len(got), len(want))) if i >= len(got) or i >= len(want) or got[i] != want[i]]
            print(f"ABWEICHUNG {name}: {len(diffs)} Einträge, erste bei Index {diffs[:5]}")
            ok = False
        else:
            print(f"OK {name}: {len(got)} Einträge identisch mit fontTools 4.69.1")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
