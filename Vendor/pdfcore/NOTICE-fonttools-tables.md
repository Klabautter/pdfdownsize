# fontTools – Herkunft der Type1→CFF-Datentabellen

pdfcore.cc enthält zwei Datentabellen (`t1cffStandardStrings`, `t1cffStandardEncoding`):
die normativen CFF Standard Strings (Adobe TN #5176, Appendix A) und die
PostScript StandardEncoding (TN #5176 Appendix B, PLRM3 Appendix E.6).
Sie wurden maschinell aus fontTools 4.69.1 übernommen (`cffLib.cffStandardStrings`,
`encodings.StandardEncoding`) und sind mit `Scripts/verify-t1cff-tables.py` gegen das
PyPI-Wheel `fonttools-4.69.1-py3-none-any.whl` (SHA-256
`20e9dfac71694d9eeae48bb53c877bdf43b914794d69a769940728a1929cc835`) Eintrag für Eintrag prüfbar.
Es wird kein fontTools-Code übernommen oder ausgeführt.

fontTools-Lizenz:

```
MIT License

Copyright (c) 2017 Just van Rossum

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
