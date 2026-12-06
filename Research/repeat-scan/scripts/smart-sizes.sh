#!/bin/bash
# Records today's Smart output size per corpus file using the frozen baseline
# build (headless --bench, no UI, no output PDF kept). Resumable: existing
# reports are skipped. Sequential and niced so timing runs of other agents
# are disturbed as little as possible.
set -u
T="$HOME/Library/Application Support/PDFdownsize-Testing"
CORPUS="${CORPUS:-$T/Corpus}"
RUN="${RUN:-$T/Runs/repeat-C-20261205}"
APP="${APP:-$T/Runs/architecture-start.1lg2tv0e/baseline.app/Contents/MacOS/PDFdownsize}"
OUT="$RUN/smart"
mkdir -p "$OUT"
cd "$RUN"
find "$CORPUS" -type f -name '*.pdf' | LC_ALL=C sort | while IFS= read -r f; do
  rel="${f#$CORPUS/}"
  rep="$OUT/${rel//\//__}.json"
  [ -s "$rep" ] && continue
  /usr/bin/perl -e 'alarm shift; exec @ARGV' 900 taskpolicy -b nice -n 10 "$APP" --bench "$f" --mode smart --report "$rep" >/dev/null 2>&1 \
    || { [ -s "$rep" ] || echo "{\"input\":\"$rel\",\"error\":\"exit/timeout\"}" > "$rep"; }
done
echo done > "$OUT/.complete"
