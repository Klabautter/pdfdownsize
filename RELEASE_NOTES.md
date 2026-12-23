Important fix for very large scanned PDFs: black-and-white pages could be altered slightly. Please re-create affected files from the originals.

## What's fixed in 1.3.1

- **Very large scans stay pixel-exact.** When the new image data of one PDF exceeded about 64 MB, the remaining black-and-white images were encoded a second time with a method that lets similar-looking characters share one shape. That second result was not checked against the original. PDFdownsize now writes only image data that was checked, and no longer uses this method at all.
- These very large scans are also processed faster. The result can be a few percent larger than before, because the old size came partly from the altered pixels.
- Other files are unaffected: 30 real-world PDFs gave identical results in all three modes.

## Are my files affected?

Only if you compressed a very large PDF with black-and-white scans, usually hundreds of pages, in any mode, and the new image data was larger than about 64 MB. A compressed file well below that size is not affected.

In our 560-page test file, 470 pages were identical and 90 differed slightly in the shape of individual characters. We found no swapped letters or digits, but we cannot rule them out. If you still have the original, compress it again with 1.3.1. PDFdownsize does not change the original unless you chose to replace it.

We confirmed the problem in 1.3.0. Earlier versions use the same method and are probably affected too.
