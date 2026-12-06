//! repeat-scan — read-only analysis CLI (Paket C). Writes no PDFs.
//!
//!   repeat-scan scan <file.pdf> [--out report.json] [--exchange-out x.json]
//!                    [--rel <corpus-relative name>] [--max-candidates N] [--work-mb N]
//!   repeat-scan export <file.pdf> --out exchange.json
//!   repeat-scan analyze <exchange.json> [--out report.json]

mod analyze;
mod exchange;
mod extract;
mod lex;
mod zip;

use exchange::*;
use serde_json::json;
use std::time::Instant;

#[repr(C)]
#[derive(Default)]
struct Timeval {
    sec: i64,
    usec: i32,
}
#[repr(C)]
#[derive(Default)]
struct Rusage {
    utime: Timeval,
    stime: Timeval,
    maxrss: i64,
    rest: [i64; 13],
}
extern "C" {
    fn getrusage(who: i32, usage: *mut Rusage) -> i32;
}
fn maxrss(who: i32) -> i64 {
    let mut r = Rusage::default();
    unsafe { getrusage(who, &mut r) };
    r.maxrss // bytes on macOS
}

fn arg(args: &[String], flag: &str) -> Option<String> {
    args.iter().position(|a| a == flag).and_then(|i| args.get(i + 1).cloned())
}

fn limits_from(args: &[String]) -> Limits {
    let mut l = Limits::default();
    if let Some(v) = arg(args, "--max-candidates").and_then(|s| s.parse().ok()) {
        l.max_candidates = v;
    }
    if let Some(v) = arg(args, "--work-mb").and_then(|s| s.parse::<u64>().ok()) {
        l.max_deflate_work_bytes = v << 20;
    }
    l
}

fn report(ex: &Exchange, rel: Option<String>, t_export_ms: f64, t0: Instant) -> serde_json::Value {
    let t1 = Instant::now();
    let allow = std::env::args().any(|a| a == "--relaxed");
    let a = analyze::analyze(ex, allow);
    let analysis_ms = t1.elapsed().as_secs_f64() * 1000.0;
    json!({
        "format": "repeat-scan-report",
        "version": 1,
        "exchange_version": ex.version,
        "document": {
            "id": ex.document.id, "path": ex.document.path, "rel": rel,
            "bytes": ex.document.bytes, "pages": ex.document.pages,
            "qpdf": ex.document.qpdf_version,
        },
        "compressor": {"primary": "zlib level 9 (system zlib via flate2)", "secondary": "libdeflate level 12"},
        "limits": ex.limits,
        "relaxed": allow,
        "timing_ms": {"export": t_export_ms, "analysis": analysis_ms, "total": t0.elapsed().as_secs_f64() * 1000.0},
        "peak_rss_bytes": {"self": maxrss(0), "children_qpdf": maxrss(-1)},
        "content": a.content,
        "already_shared": a.shared,
        "block_exclusions": a.exclusions,
        "unit_exclusions": a.unit_exclusions,
        "exact": a.exact,
        "translate": a.translate,
        "notes": a.notes,
    })
}

fn write_json(v: &serde_json::Value, out: Option<String>) {
    let s = serde_json::to_string_pretty(v).unwrap();
    match out {
        Some(p) => std::fs::write(p, s).expect("write report"),
        None => println!("{}", s),
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        eprintln!("usage: repeat-scan scan|export|analyze <input> [--out file]");
        std::process::exit(2);
    }
    let t0 = Instant::now();
    let input = &args[2];
    let limits = limits_from(&args);
    match args[1].as_str() {
        "scan" => {
            let rel = arg(&args, "--rel");
            match extract::export(input, &limits) {
                Ok(ex) => {
                    let t_export = t0.elapsed().as_secs_f64() * 1000.0;
                    if let Some(p) = arg(&args, "--exchange-out") {
                        std::fs::write(p, serde_json::to_vec(&ex).unwrap()).expect("write exchange");
                    }
                    write_json(&report(&ex, rel, t_export, t0), arg(&args, "--out"));
                }
                Err(e) => {
                    let v = json!({"format": "repeat-scan-report", "version": 1,
                        "document": {"path": input, "rel": rel}, "error": e,
                        "timing_ms": {"total": t0.elapsed().as_secs_f64() * 1000.0}});
                    write_json(&v, arg(&args, "--out"));
                    std::process::exit(1);
                }
            }
        }
        "export" => match extract::export(input, &limits) {
            Ok(ex) => {
                let s = serde_json::to_vec_pretty(&ex).unwrap();
                match arg(&args, "--out") {
                    Some(p) => std::fs::write(p, s).expect("write"),
                    None => println!("{}", String::from_utf8_lossy(&s)),
                }
            }
            Err(e) => {
                eprintln!("export failed: {}", e);
                std::process::exit(1);
            }
        },
        "analyze" => {
            let data = std::fs::read(input).expect("read exchange");
            let ex: Exchange = serde_json::from_slice(&data).expect("parse exchange");
            if ex.format != FORMAT_NAME || ex.version != FORMAT_VERSION {
                eprintln!("unsupported exchange format {} v{}", ex.format, ex.version);
                std::process::exit(2);
            }
            write_json(&report(&ex, arg(&args, "--rel"), 0.0, t0), arg(&args, "--out"));
        }
        _ => {
            eprintln!("unknown command");
            std::process::exit(2);
        }
    }
}
