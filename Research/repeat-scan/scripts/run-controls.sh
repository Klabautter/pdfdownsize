#!/bin/bash
# Positive/negative controls for repeat-scan. Builds the synthetic PDFs,
# runs the CLI on each, checks the expected outcome and writes
# controls/RESULTS.md + per-control reports. Also verifies that
# export -> analyze (exchange format round trip) reproduces scan exactly.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
T="$HOME/Library/Application Support/PDFdownsize-Testing"
RUN="${RUN:-$T/Runs/repeat-C-20261205}"
OUT="$RUN/controls"
mkdir -p "$OUT/pdf"
(cd "$HERE" && cargo build --release -q)
BIN="$HERE/target/release/repeat-scan"
python3 "$HERE/scripts/make_controls.py" "$OUT/pdf"
for f in "$OUT"/pdf/*.pdf; do
  b="$(basename "$f" .pdf)"
  /opt/homebrew/bin/qpdf --check "$f" > /dev/null
  "$BIN" scan "$f" --rel "controls/$b.pdf" --out "$OUT/$b.json"
done
# exchange round trip on two controls
for b in C1_identical C2_translated; do
  "$BIN" export "$OUT/pdf/$b.pdf" --out "$OUT/$b.exchange.json"
  "$BIN" analyze "$OUT/$b.exchange.json" --rel "controls/$b.pdf" --out "$OUT/$b.roundtrip.json"
done
python3 - "$OUT" <<'EOF'
import json, sys, os
out = sys.argv[1]
def r(n): return json.load(open(os.path.join(out, n + ".json")))
checks = []
def check(name, cond, detail):
    checks.append((name, bool(cond), detail))
c1, c2, c2b, c3, c4, c5 = (r(n) for n in ("C1_identical", "C2_translated", "C2b_perturbed", "C3_binding", "C4_shared_form", "C5_clip_text"))
def s(x, m): return "accepted=%d net_zlib9=%d net_ld12=%d potential=%d" % (x[m]["accepted"], x[m]["net_saving_zlib9"], x[m]["net_saving_ld12"], x[m]["theoretical_potential_zlib9"])
check("C1 identical drawing on 12 pages: exact finds it", c1["exact"]["accepted"] >= 1 and c1["exact"]["net_saving_zlib9"] > 0 and c1["exact"]["hits"][0]["occurrences"] == 12, s(c1, "exact"))
check("C2 translated drawing: exact finds nothing", c2["exact"]["accepted"] == 0, s(c2, "exact"))
check("C2 translated drawing: translate finds it (12 occ.)", c2["translate"]["accepted"] >= 1 and c2["translate"]["hits"][0]["occurrences"] == 12, s(c2, "translate"))
check("C2b perturbed coordinates: neither mode finds it", c2b["exact"]["accepted"] == 0 and c2b["translate"]["accepted"] == 0, s(c2b, "exact") + " | " + s(c2b, "translate"))
check("C3 /GS1 bound to different objects: rejected", c3["exact"]["accepted"] == 0 and c3["translate"]["accepted"] == 0 and c3["exact"]["rejections"]["resource_binding_mismatch"] > 0,
      s(c3, "exact") + " | binding rejections=%d" % c3["exact"]["rejections"]["resource_binding_mismatch"])
sh = c4["already_shared"]
check("C4 already-shared form: no new hit, counted once as shared", c4["exact"]["accepted"] == 0 and c4["translate"]["accepted"] == 0 and sh["shared_units"] == 1 and sh["form_do_invocations"] == 12,
      "%s | %s" % (s(c4, "exact"), json.dumps(sh)))
check("C4 byte-identical separate streams: duplicate category, not savings", sh["identical_duplicate_units"] == 5, "identical_duplicate_units=%d" % sh["identical_duplicate_units"])
ex = c5["block_exclusions"]
check("C5 clipping + text inside: skipped", c5["exact"]["accepted"] == 0 and c5["translate"]["accepted"] == 0 and "clipping" in ex and "text_object" in ex,
      "%s | exclusions=%s | under_active_clip=%d" % (s(c5, "exact"), {k: v["blocks"] for k, v in ex.items()}, c5["exact"]["rejections"]["under_active_clip"]))
for b in ("C1_identical", "C2_translated"):
    a, rt = r(b), r(b + ".roundtrip")
    keys = ("content", "already_shared", "exact", "translate", "block_exclusions")
    same = all(json.dumps(a[k], sort_keys=True) == json.dumps(rt[k], sort_keys=True) for k in keys)
    check("%s: export->analyze round trip identical to scan" % b, same, "compared " + ",".join(keys))
L = ["# repeat-scan controls\n", "| control | result | detail |", "|---|---|---|"]
for n, ok, d in checks:
    L.append("| %s | %s | %s |" % (n, "PASS" if ok else "FAIL", d.replace("|", "/")))
open(os.path.join(out, "RESULTS.md"), "w").write("\n".join(L) + "\n")
print("\n".join(L))
sys.exit(0 if all(ok for _, ok, _ in checks) else 1)
EOF
