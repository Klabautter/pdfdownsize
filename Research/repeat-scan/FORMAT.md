# repeat-scan: exchange format v1 and report format v1

`repeat-scan` is a read-only research CLI for Paket C in `docs/kompressionsarchitektur-10x.md`. It measures how many **compressed** bytes could be saved by moving repeated vector drawing sequences into shared Form XObjects. It writes no PDFs.

```
repeat-scan scan    <file.pdf> [--out report.json] [--exchange-out x.json] [--rel name] [--relaxed]
                               [--max-candidates N (default 64)] [--work-mb N (default 1024)]
repeat-scan export  <file.pdf> --out exchange.json        # parser output only
repeat-scan analyze <exchange.json> [--out report.json]   # analysis from the exchange only
scripts/run-controls.sh                 # synthetic positive/negative controls + round-trip check
scripts/run-corpus.sh [--relaxed]       # corpus pass (sequential, background QoS); TAG=, RUN=, INPUTS=
scripts/smart-sizes.sh                  # today's Smart output size per file (frozen baseline.app --bench)
scripts/summarize.py <reports> <smart> <prefix>
```

## Data source and why

The input comes from **qpdf 12** (`/opt/homebrew/bin/qpdf`), which is the parser the product core already uses. That gives us the same object resolution, xref repair, decryption and filter decoding as production, and avoids a second PDF parser with different rules.

- Pass 1: `qpdf --json=2 --json-key=pages --json-key=qpdf --json-stream-data=none` reads the object dictionaries and the page list.
- Pass 2: `qpdf --json=2 --json-key=qpdf --json-stream-data=file --decode-level=specialized --json-object=N,G …` decodes only the content streams (page `/Contents` and reachable Form XObjects) into a private temp directory.

Only the content-stream bytes are tokenized by our own code, using a strict tokenizer (`src/lex.rs`). A grammar violation, an unterminated string/array or trailing operands excludes the whole unit with the reason `tokenize:<why>`; nothing is repaired heuristically. The walk over pages, resources and XObjects (`src/extract.rs`) uses only the qpdf object graph.

## Exchange format (`format = "pdfdownsize-repeat-exchange"`, `version = 1`)

```jsonc
{
  "format": "pdfdownsize-repeat-exchange", "version": 1,
  "document": { "id": "<sha256 of file>", "path": "...", "bytes": 123, "pages": 9,
                "max_object_id": 812, "qpdf_version": "qpdf version 12.4.2" },
  "limits": { "max_input_bytes", "max_stream_stored_bytes", "max_content_decoded_bytes",
              "max_tokens", "max_group_depth", "max_blocks", "max_candidates", "max_deflate_work_bytes" },
  "notes": ["qpdf_warnings:3", "token_limit_reached", ...],
  "units": [ {
     "uid": "page:12 0 R" | "form:40 0 R",       // unique content unit
     "kind": "page" | "form",
     "object": "12 0 R",                          // page object / form stream object
     "pages": [1, 2],                             // pages using it (page tuple shared, or via resource tree)
     "streams": [ { "obj": "13 0 R", "offset": 0, "len": 5120,   // decoded slice inside data
                    "stored_bytes": 1400, "sha256": "..." } ],
     "resources_holder": "14 0 R" | "direct@12 0 R" | "own:…" | "inherited:…",
     "has_xobject_dict": true,
     "resources": { "ExtGState": { "GS1": { "id": "7 0 R", "smask": false } },
                    "ColorSpace": { "CS0": { "id": "direct:ab12…", "direct_pdf": "[/ICCBased 9 0 R]", "pattern": false } },
                    "XObject": { "Fx0": { "id": "40 0 R", "subtype": "Form" } }, ... },
     "excluded": null | "<reason>",               // unit-level exclusion (counted in bytes, not analyzed)
     "duplicate_of": null | "<uid>",              // identical decoded data and bindings as another unit
     "transparency_group": false,                 // form with /Group
     "data": "<base64 of decoded content; streams joined by one LF>",
     "ops": [ { "op": "re", "a": [{"n":"10"},{"n":"20.5"},{"n":"100"},{"n":"50"}], "s": 0, "e": 21 },
              { "op": "gs", "a": [{"name":"GS1"}], "s": 22, "e": 30 },
              { "op": "BI", "s": 31, "e": 300, "x": "inline_image" } ]
  } ]
}
```

- **Unit identity.** A page unit is the unique tuple of its `/Contents` stream objects. Pages with the same tuple share one unit, so its bytes are counted once. A form unit is one Form XObject stream object, also counted once however often it is invoked.
- **Op order** is the stream order. `s` and `e` are byte offsets into `data`, from the first operand to the end of the operator (exclusive), so a rewrite can splice exactly.
- **Typed operands.**
  - `n` is an exact normalized decimal string: no float conversion and no rounding, so `1.50` becomes `1.5` and `.5` becomes `0.5`.
  - `name` is the canonical name without the slash, with `#xx` escapes for bytes outside 0x21–0x7E.
  - `str` is the decoded string bytes as hex, so literal and hex syntax compare equal.
  - `arr`, `dict`, `bool` and `null` are as expected.
- **`x` flags** mark ops that are not fully understood: `inline_image`, `unknown_operator` and `operand_mismatch:<op>` (the operand signature is checked for every known operator). A flagged op taints its block.
- **Resource bindings** are resolved name→object id per unit. `id` is `"N G R"` for an indirect object, or `"direct:<sha256 prefix>"` for a direct object, in which case `direct_pdf` holds its serialization for the /Resources cost.
- **Unit exclusions:**
  - `transparency_group_form`, applied by the analysis in strict mode
  - `form_inherited_resources_ambiguous`: a form without /Resources whose invokers have different resource dictionaries
  - `partially_shared_contents`
  - `shared_contents_different_resources`
  - `undecodable_filter`
  - `stream_size_limit` and `decoded_size_limit`
  - `tokenize:*`
  - `q_or_Q_inside_text_object`
  - `group_depth_limit`
  - `block_limit`

`repeat-scan analyze` reads only this structure. `run-controls.sh` checks that `export` followed by `analyze` gives a report identical to `scan`.

## Analysis rules (round 1)

1. **Blocks.** Each unit becomes a tree of blocks:
   - a path object (construction ops plus one painting op)
   - a single state setter (`cm w J j M d ri i gs CS cs SC SCN sc scn G g RG rg K k`)
   - `sh`
   - a balanced `q…Q` group, whose children form their own sequence

   Tainted blocks never match. They are:
   - `text_object` (BT…ET)
   - `inline_image`
   - `marked_content` (BMC/BDC/EMC/MP/DP, and everything inside BMC/BDC)
   - `clipping` (W/W*)
   - `xobject_do`
   - `softmask_extgstate`
   - `pattern_colorspace` / `pattern_color`
   - `compat_section` (BX/EX)
   - `type3_glyph_op`
   - `text_state_op`
   - `incomplete_path`
   - `unbalanced_Q`
   - `unresolved_resource`
   - `operand_mismatch` / `unknown_operator`

   A group that contains a tainted block is itself tainted (`contains_excluded`), but its children are still searched.
2. **Symbolic graphics state.** The tracked state is exact and interned: CTM chain, clip chain, ExtGState chain, stroke/fill color space and color, line width, cap, join, miter, dash, intent and flatness. Pages start from one shared default state. Each form starts from an entry state specific to that form, so its inherited state is unknown and cannot be proven equal to anything outside that form.
3. **Index.** Each block gets an id from its exact canonical token key, which uses resource *names*. A suffix array plus LCP over all block sequences enumerates repeated runs; only left-maximal intervals that contain at least one painting op are kept. The best `4 × max_candidates` by an uncompressed estimate are materialized. This replaces a rolling hash: block ids are exact (hash-map keys compared in full), so the index cannot produce false hits.
4. **Confirmation** happens per occurrence:
   - full canonical token comparison
   - resolved resource bindings (`resource_binding_mismatch`)
   - entry state of every parameter the run reads before writing it (`entry_state_mismatch`, with the parameters that differed listed)
   - in strict mode, no clip set earlier in the unit may be active (`under_active_clip`)
   - the run must lie inside one stream (`crosses_stream_boundary`)
   - occurrences of the same run may not overlap (`self_overlap`)
   - translation mode only: the exact relative anchor vector must match (`anchor_mismatch`)

   Occurrences are partitioned, and each class with ≥2 occurrences becomes a candidate.
5. **Translation-invariant mode.** This is reported as a separate number. Coordinates in the block's outer user space (path points, `re` x/y, the e/f of a `cm` inside a group) are taken relative to the block's first point, using exact decimal subtraction. Coordinates in inner spaces must match exactly. A top-level `cm` setter or an outer `sh` is not translatable.
6. **Rewrite model.**
   - Each occurrence is replaced by `/FxN Do`.
   - In translation mode, an occurrence with a non-zero offset becomes `q 1 0 0 1 dx dy cm /FxN Do Q`.
   - Top-level state setters inside the run are re-emitted after the `Do`, because a Form XObject restores the state it was entered with.
   - The form content is the first occurrence's original bytes.
7. **Byte balance.** A lazy greedy selection works on real recompression.
   - For every affected stream it compares the zlib-9 size of the current rewrite with the rewrite after adding the candidate. This is the product level: qpdf `Pl_Flate` at level 9, see `CompressionExecutor.swift`.
   - The form object is charged: compressed content, dictionary with /BBox, /Resources and /Length, `obj/endobj/stream` framing and a 20-byte xref entry.
   - One `/FxN k 0 R` entry is charged per distinct resource dictionary, plus `/XObject<<>>` if the dictionary has none.
   - The marginal saving is recomputed after each acceptance.
   - The final selection is also re-measured with libdeflate level 12 (`net_saving_ld12`).
8. **Theoretical potential.** Disjoint occurrences are chosen by the estimate, and every occurrence except the first is deleted (references treated as free). The result is the zlib-9 difference. It is an indicative upper value, not a bound.
9. **Relaxed sensitivity mode (`--relaxed`).** This mode does not follow the round-1 rules. It analyzes inside transparency-group forms, allows runs under an active clip, and drops the entry-state requirement (a Form XObject inherits the state at the Do site, so the rewrite stays valid). Bindings and exact tokens are still required.

## Report (`format = "repeat-scan-report"`, `version = 1`)

| Key | Contents |
|---|---|
| `document` | id, path, rel, bytes, pages, qpdf version |
| `timing_ms` | export (qpdf + tokenize), analysis, total |
| `peak_rss_bytes` | self, children_qpdf (getrusage) |
| `content` | units, streams, stored_bytes, decoded_bytes, zlib9_bytes, ld12_bytes, ops, blocks, excluded_zlib9_bytes |
| `already_shared` | shared_units (page tuples used by several pages and forms invoked several times, stored once), shared_units_zlib9_bytes, saved_by_existing_sharing_zlib9 (= bytes × (uses−1)), form_do_invocations, identical_duplicate_units and identical_duplicate_zlib9_bytes (separate stream objects with identical decoded data and bindings; Smart's content-hash dedup already merges them, so they are counted once and not analyzed again) |
| `block_exclusions` | per reason: leaf blocks and uncompressed bytes |
| `unit_exclusions` | per reason: units and zlib9 bytes |
| `exact` / `translate` | lcp_intervals, candidates_materialized, candidate_classes, rejections, theoretical_potential_zlib9, accepted, evaluations, deflate_work_bytes, gross_stream_saving_zlib9, form_cost_zlib9, resource_cost, net_saving_zlib9, net_saving_ld12, affected_streams, limit_hit, hits[] (occurrences, units, pages, blocks, form_content_bytes, marginal_saving_zlib9, sample, locations, offsets_sample) |
| `notes` | limit hits and qpdf warnings |

## Limits (defaults)

| Limit | Default |
|---|---|
| Input file | 1 GiB |
| Single stored stream | 32 MiB |
| Decoded content per document | 256 MiB |
| Tokens per document | 6 M (later units become `tokenize:token_limit`) |
| q-nesting depth | 64 |
| Blocks | 3 M |
| Candidates | 64 per mode (×4 intervals considered) |
| Deflate work per mode | 1 GiB (`limit_hit = deflate_work_budget`) |
