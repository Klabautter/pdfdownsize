#!/usr/bin/env python3
"""Aggregates repeat-scan per-file reports into summary.json + summary.md.

usage: summarize.py <reports-dir> <smart-dir> <out-prefix>
  <smart-dir>: per-file baseline --bench reports (today's Smart output_bytes)
"""
import collections
import json
import os
import sys


def load(d):
    out = {}
    for n in sorted(os.listdir(d)):
        if n.endswith(".json") and n != "summary.json":
            try:
                out[n] = json.load(open(os.path.join(d, n)))
            except Exception as e:  # noqa
                out[n] = {"error": "unreadable:%s" % e}
    return out


def main():
    rep_dir, smart_dir, prefix = sys.argv[1:4]
    reps = load(rep_dir)
    smart = load(smart_dir) if os.path.isdir(smart_dir) else {}
    rows = []
    agg = collections.Counter()
    excl_blocks = collections.Counter()
    excl_bytes = collections.Counter()
    unit_excl = collections.Counter()
    unit_excl_bytes = collections.Counter()
    rej = {"exact": collections.Counter(), "translate": collections.Counter()}
    errors = []
    for name, r in reps.items():
        if name in ("inputs.txt",):
            continue
        rel = (r.get("document") or {}).get("rel") or name
        s = smart.get(name, {})
        smart_bytes = s.get("output_bytes")
        if "error" in r:
            errors.append({"rel": rel, "error": r["error"]})
            continue
        c, e, t, sh = r["content"], r["exact"], r["translate"], r["already_shared"]
        row = {
            "rel": rel,
            "family": rel.split("/")[0] + "/" + (rel.split("/")[1] if rel.count("/") >= 2 else ""),
            "bytes": r["document"]["bytes"],
            "pages": r["document"]["pages"],
            "smart_bytes": smart_bytes,
            "smart_returned_original": s.get("returned_original"),
            "content_zlib9": c["zlib9_bytes"],
            "content_ld12": c["ld12_bytes"],
            "content_stored": c["stored_bytes"],
            "excluded_zlib9": c["excluded_zlib9_bytes"],
            "shared_units_zlib9": sh["shared_units_zlib9_bytes"],
            "saved_by_existing_sharing_zlib9": sh["saved_by_existing_sharing_zlib9"],
            "identical_duplicate_zlib9": sh["identical_duplicate_zlib9_bytes"],
            "exact_potential": e["theoretical_potential_zlib9"],
            "exact_net_zlib9": e["net_saving_zlib9"],
            "exact_net_ld12": e["net_saving_ld12"],
            "exact_hits": e["accepted"],
            "tx_potential": t["theoretical_potential_zlib9"],
            "tx_net_zlib9": t["net_saving_zlib9"],
            "tx_net_ld12": t["net_saving_ld12"],
            "tx_hits": t["accepted"],
            "ms_total": r["timing_ms"]["total"],
            "ms_export": r["timing_ms"].get("export"),
            "ms_analysis": r["timing_ms"].get("analysis"),
            "rss_self": r["peak_rss_bytes"]["self"],
            "rss_qpdf": r["peak_rss_bytes"]["children_qpdf"],
            "limit_hits": [x for x in [e.get("limit_hit"), t.get("limit_hit")] if x] + r.get("notes", []),
        }
        for k in ("exact", "translate"):
            nz = row["exact_net_zlib9" if k == "exact" else "tx_net_zlib9"]
            row[k + "_share_file"] = nz / row["bytes"] if row["bytes"] else 0
            row[k + "_share_smart"] = nz / smart_bytes if smart_bytes else None
        rows.append(row)
        for k in ("bytes", "content_zlib9", "excluded_zlib9", "shared_units_zlib9", "saved_by_existing_sharing_zlib9",
                  "identical_duplicate_zlib9", "exact_potential", "exact_net_zlib9", "exact_net_ld12", "tx_potential",
                  "tx_net_zlib9", "tx_net_ld12"):
            agg[k] += row[k]
        if smart_bytes:
            agg["smart_bytes"] += smart_bytes
        agg["ms_total"] += row["ms_total"]
        for k, v in r["block_exclusions"].items():
            excl_blocks[k] += v["blocks"]
            excl_bytes[k] += v["bytes"]
        for k, v in r["unit_exclusions"].items():
            unit_excl[k] += v["blocks"]
            unit_excl_bytes[k] += v["bytes"]
        for m, key in (("exact", "exact"), ("translate", "translate")):
            for k, v in r[key]["rejections"].items():
                if isinstance(v, dict):
                    for kk, vv in v.items():
                        rej[m]["entry_state_param:" + kk] += vv
                elif v:
                    rej[m][k] += v

    def count_ge(key, thr):
        return sum(1 for x in rows if (x.get(key) or 0) >= thr)

    rows.sort(key=lambda x: -max(x["exact_net_zlib9"], 0))
    summary = {
        "documents_ok": len(rows),
        "documents_error": len(errors),
        "errors": errors,
        "totals": dict(agg),
        "docs_with_exact_net_gt0": sum(1 for x in rows if x["exact_net_zlib9"] > 0),
        "docs_with_tx_net_gt0": sum(1 for x in rows if x["tx_net_zlib9"] > 0),
        "docs_exact_ge_1pct_smart": count_ge("exact_share_smart", 0.01),
        "docs_exact_ge_10pct_smart": count_ge("exact_share_smart", 0.10),
        "docs_tx_ge_1pct_smart": count_ge("translate_share_smart", 0.01),
        "docs_tx_ge_10pct_smart": count_ge("translate_share_smart", 0.10),
        "max_rss_self": max((x["rss_self"] for x in rows), default=0),
        "max_rss_qpdf": max((x["rss_qpdf"] for x in rows), default=0),
        "max_ms_total": max((x["ms_total"] for x in rows), default=0),
        "block_exclusions": {k: {"blocks": excl_blocks[k], "bytes_uncompressed": excl_bytes[k]} for k in excl_blocks},
        "unit_exclusions": {k: {"units": unit_excl[k], "zlib9_bytes": unit_excl_bytes[k]} for k in unit_excl},
        "rejections": {m: dict(v) for m, v in rej.items()},
        "top_exact": rows[:15],
        "top_translate": sorted(rows, key=lambda x: -max(x["tx_net_zlib9"], 0))[:15],
        "rows": rows,
    }
    json.dump(summary, open(prefix + ".json", "w"), indent=1)

    def pct(v):
        return "–" if v is None else "%.2f%%" % (100 * v)

    L = []
    L.append("# repeat-scan corpus summary (%s)\n" % os.path.basename(rep_dir.rstrip("/")))
    L.append("documents ok: %d, errors: %d\n" % (len(rows), len(errors)))
    tt = agg
    L.append("| total | bytes |\n|---|---:|")
    for k in ("bytes", "smart_bytes", "content_zlib9", "excluded_zlib9", "shared_units_zlib9", "saved_by_existing_sharing_zlib9",
              "identical_duplicate_zlib9", "exact_potential", "exact_net_zlib9", "exact_net_ld12", "tx_potential", "tx_net_zlib9", "tx_net_ld12"):
        L.append("| %s | %d |" % (k, tt.get(k, 0)))
    L.append("\ndocs exact net>0: %d, ≥1%% of Smart: %d, ≥10%% of Smart: %d" % (
        summary["docs_with_exact_net_gt0"], summary["docs_exact_ge_1pct_smart"], summary["docs_exact_ge_10pct_smart"]))
    L.append("docs translate net>0: %d, ≥1%% of Smart: %d, ≥10%% of Smart: %d\n" % (
        summary["docs_with_tx_net_gt0"], summary["docs_tx_ge_1pct_smart"], summary["docs_tx_ge_10pct_smart"]))
    for title, key, share in (("Top 15 exact", "exact_net_zlib9", "exact_share_smart"), ("Top 15 translate", "tx_net_zlib9", "translate_share_smart")):
        L.append("## %s\n" % title)
        L.append("| doc | file | Smart | content z9 | net z9 | net ld12 | of file | of Smart | hits |\n|---|---:|---:|---:|---:|---:|---:|---:|---:|")
        top = sorted(rows, key=lambda x: -x[key])[:15]
        for x in top:
            pre = "exact" if key.startswith("exact") else "tx"
            L.append("| %s | %d | %s | %d | %d | %d | %s | %s | %d |" % (
                x["rel"], x["bytes"], x["smart_bytes"], x["content_zlib9"], x[key], x[pre + "_net_ld12"],
                pct(x[key] / x["bytes"] if x["bytes"] else 0), pct(x[share]), x[pre + "_hits"]))
        L.append("")
    L.append("## Unit exclusions (zlib9 bytes)\n")
    for k, v in sorted(summary["unit_exclusions"].items(), key=lambda kv: -kv[1]["zlib9_bytes"]):
        L.append("- %s: %d units, %d bytes" % (k, v["units"], v["zlib9_bytes"]))
    L.append("\n## Block exclusions (uncompressed bytes)\n")
    for k, v in sorted(summary["block_exclusions"].items(), key=lambda kv: -kv[1]["bytes_uncompressed"]):
        L.append("- %s: %d blocks, %d bytes" % (k, v["blocks"], v["bytes_uncompressed"]))
    L.append("\n## Rejections\n")
    for m, v in summary["rejections"].items():
        L.append("- %s: %s" % (m, json.dumps(v, sort_keys=True)))
    L.append("\n## Runtime / memory\n")
    L.append("sum ms: %.0f, max ms: %.0f, max RSS self: %.1f MB, max RSS qpdf: %.1f MB" % (
        agg["ms_total"], summary["max_ms_total"], summary["max_rss_self"] / 2**20, summary["max_rss_qpdf"] / 2**20))
    if errors:
        L.append("\n## Errors\n")
        for e in errors:
            L.append("- %s: %s" % (e["rel"], e["error"]))
    open(prefix + ".md", "w").write("\n".join(L) + "\n")


if __name__ == "__main__":
    main()
