#!/bin/bash
# Reproducible corpus pass for repeat-scan (no UI, writes no PDFs).
#   scripts/run-corpus.sh [extra repeat-scan flags, e.g. --allow-under-clip]
# Env: CORPUS, RUN (output dir), JOBS (parallel scans, default 3), TAG (report subdir).
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
T="$HOME/Library/Application Support/PDFdownsize-Testing"
CORPUS="${CORPUS:-$T/Corpus}"
RUN="${RUN:-$T/Runs/repeat-C-20261205}"
JOBS="${JOBS:-1}"  # coordinator rule: one scan at a time
TAG="${TAG:-strict}"
OUT="$RUN/reports-$TAG"
mkdir -p "$OUT" "$RUN/bin"
(cd "$HERE" && cargo build --release -q)
cp "$HERE/target/release/repeat-scan" "$RUN/bin/repeat-scan"
shasum -a 256 "$RUN/bin/repeat-scan" > "$RUN/bin/repeat-scan.sha256"
{ echo "date: $(date -u +%FT%TZ)"; echo "flags: $*"; rustc --version; /opt/homebrew/bin/qpdf --version | head -1; uname -a; } > "$OUT/ENV.txt"
export RUN OUT CORPUS
# smallest files first (partial results early); INPUTS=<file> overrides the list
if [ -n "${INPUTS:-}" ]; then cp "$INPUTS" "$OUT/inputs.txt"; else
  find "$CORPUS" -type f -name '*.pdf' -print0 | xargs -0 stat -f '%z %N' | LC_ALL=C sort -n | cut -d' ' -f2- > "$OUT/inputs.txt"
fi
EXTRA="$*"
export EXTRA
tr '\n' '\0' < "$OUT/inputs.txt" | xargs -0 -n 1 -P "$JOBS" /bin/bash -c '
  f="$0"; rel="${f#$CORPUS/}"; rep="$OUT/${rel//\//__}.json"
  [ -s "$rep" ] && exit 0
  /usr/bin/perl -e "alarm shift; exec @ARGV" 1800 taskpolicy -b nice -n 10 "$RUN/bin/repeat-scan" scan "$f" --rel "$rel" --out "$rep" $EXTRA 2> "$rep.stderr" || true
  [ -s "$rep" ] || echo "{\"document\":{\"rel\":\"$rel\"},\"error\":\"crash_or_timeout\"}" > "$rep"
  [ -s "$rep.stderr" ] || rm -f "$rep.stderr"
'
echo "reports in $OUT"
