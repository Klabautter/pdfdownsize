#!/bin/bash
# Caller holds heavy.lock, <=10 minutes. No UI, corpus paths, or vendor writes.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
OUT="${1:?artifact directory}"; WORK="${PDFDOWNSIZE_VENDOR_WORK:?shared vendor cache}"
mkdir -p "$OUT";cd "$ROOT"
SOURCE_HASH="$(cat Vendor/pdfcore/src/pdfcore.cc Vendor/pdfcore/src/pdfcore.h | shasum -a 256 | cut -d' ' -f1)"
clang++ -DPDFCORE_SOURCE_HASH="\"$SOURCE_HASH\"" -std=c++17 -O2 -arch arm64 -I Vendor/pdfcore/src \
 -I "$WORK/qpdf-headers" -I Vendor/mozjpeg/include -I Vendor/libtiff/include \
 -I Vendor/jbig2enc/include -I Vendor/jbig2enc/include/leptonica \
 -I Vendor/openjpeg/include/openjpeg-2.5 -I Vendor/harfbuzz/include/hb \
 -I Vendor/libdeflate/include -I "$WORK/zopfli-arm64/include" \
 Vendor/pdfcore/tests/flate-image-tests.cc Vendor/pdfcore/lib/libpdfcore.a \
 -framework CoreFoundation -framework Security -lz -liconv -o "$OUT/flate-image-tests"
"$OUT/flate-image-tests" "$OUT"
clang++ -std=c++17 -O2 -arch arm64 -I Vendor/pdfcore/src \
 Vendor/pdfcore/tests/packing-cli.cc Vendor/pdfcore/lib/libpdfcore.a \
 -framework CoreFoundation -framework Security -lz -liconv -o "$OUT/packing-cli"
