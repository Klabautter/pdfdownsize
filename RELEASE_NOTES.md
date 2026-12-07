Major compression engine upgrade: up to 1.7× smaller Smart PDFs across scans, CMYK/vector documents, and papers, with lower peak memory and faster large-document writing.

## What's new in 1.3.0

### Major Compression Engine Upgrade (Smart & Lossless)
- **Calibrated Smart v2 image pipeline** – Smart and Small modes now convert CMYK images via ColorSync ICC profiles to sRGB, pair calibrated photo (165 ppi) and 4:4:4 fine-graphics (200 ppi) JPEG encoding with opaque soft-mask inpainting, and encode high-contrast charts as 256-color indexed PNGs — dramatically shrinking mixed reports and papers while keeping 1-px diagrams and text sharp. **Quality mode** continues to preserve 4-channel CMYK images untouched.
- **Exact translated vector contour factoring & path quantization** – Repeated filled vector shapes (such as CAD/product tables) are factored into shared PDF Form XObjects without altering text, tags, or structure trees, paired with CTM-scale-aware path coordinate quantization in Smart and Small modes.
- **Layered-scan foreground optimization** – Monochrome layered-scan foregrounds flatten to 1×1 solid colors, and multi-color foregrounds under full-resolution 1-bit text masks downsample smoothly via push-pull inpainting while keeping text masks bit-exact.
- **Lossless Flate image & stream packing** – Exact 2D spatial-adjacency palette reordering (Memon/Zeng TSP), adaptive per-row PNG predictors, sub-byte bit packing, lossless stream deduplication, conservative CID font subsetting, and parallel `libdeflate -10` content-stream packing cut file sizes with pixel-identical fidelity.

### Speed, Memory & Reliability
- **Unified hardware budget profile (8–64 GB Macs)** – Memory-pressure cache trimming and live-graph-aware worker admission cut peak RAM by ~24–34% on large scanned books and keep 8 GB Macs smoothly under 900 MiB.
- **Faster validation, image search & large-document writing** – Parallel content packing halves write time on 900+ page tagged tables, auto-linearization skips futile retries above 200 pages, semantic validation overlaps structure checks and early reference renders, and single-image Smart searches parallelize across spare cores.

## Notes
- Verified across 25 real-world Smart documents (**268.3 MB → 115.3 MB**, 2.33× vs original and 1.72× vs 1.2.0) with exact `pdftotext`, attachment, tag/form/link integrity, and all 7 automated macOS GUI flows passing.
