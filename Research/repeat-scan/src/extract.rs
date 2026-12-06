//! Export via qpdf (the same parser the product core uses). qpdf provides
//! object access, page enumeration and filter decoding; this module only
//! walks page/resource/XObject structure and runs our strict tokenizer on
//! decoded content bytes.
//!
//! Pass 1: `qpdf --json=2 --json-key=pages --json-key=qpdf --json-stream-data=none`
//! Pass 2: `qpdf --json=2 --json-key=qpdf --json-stream-data=inline
//!          --decode-level=specialized --json-object=N,G ...` (only content streams)

use crate::exchange::*;
use crate::lex::{canonical_name, Lexer};
use base64::Engine;
use serde_json::Value;
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::io::Write;
use std::process::{Command, Stdio};

pub const QPDF: &str = "/opt/homebrew/bin/qpdf";

struct Obj {
    value: Value, // value, or stream dict
    is_stream: bool,
}

struct Doc {
    objs: HashMap<String, Obj>,
}

fn is_ref(s: &str) -> bool {
    let p: Vec<&str> = s.split(' ').collect();
    p.len() == 3 && p[2] == "R" && p[0].parse::<u64>().is_ok() && p[1].parse::<u64>().is_ok()
}

impl Doc {
    /// Follows indirect references (bounded).
    fn resolve<'a>(&'a self, v: &'a Value) -> &'a Value {
        let mut cur = v;
        for _ in 0..16 {
            match cur {
                Value::String(s) if is_ref(s) => match self.objs.get(s.as_str()) {
                    Some(o) => cur = &o.value,
                    None => return &Value::Null,
                },
                _ => return cur,
            }
        }
        &Value::Null
    }
    fn get<'a>(&'a self, dict: &'a Value, key: &str) -> &'a Value {
        match self.resolve(dict) {
            Value::Object(m) => m.get(key).map(|v| self.resolve(v)).unwrap_or(&Value::Null),
            _ => &Value::Null,
        }
    }
    fn get_raw<'a>(&'a self, dict: &'a Value, key: &str) -> Option<&'a Value> {
        match self.resolve(dict) {
            Value::Object(m) => m.get(key),
            _ => None,
        }
    }
}

fn sha_hex(b: &[u8]) -> String {
    let h = Sha256::digest(b);
    h.iter().map(|x| format!("{:02x}", x)).collect()
}

/// PDF serialization of a qpdf-JSON value (used for cost of direct objects).
pub fn pdf_serialize(v: &Value) -> String {
    match v {
        Value::Null => "null".into(),
        Value::Bool(b) => b.to_string(),
        Value::Number(n) => n.to_string(),
        Value::String(s) => {
            if is_ref(s) || s.starts_with('/') {
                s.clone()
            } else if let Some(t) = s.strip_prefix("u:") {
                format!("({})", t)
            } else if let Some(t) = s.strip_prefix("b:") {
                format!("<{}>", t)
            } else {
                s.clone()
            }
        }
        Value::Array(a) => format!("[{}]", a.iter().map(pdf_serialize).collect::<Vec<_>>().join(" ")),
        Value::Object(m) => {
            let mut s = String::from("<<");
            for (k, v) in m {
                s.push_str(k);
                s.push(' ');
                s.push_str(&pdf_serialize(v));
            }
            s.push_str(">>");
            s
        }
    }
}

fn run_qpdf(args: &[String], file: &str) -> Result<(Value, String), String> {
    let mut cmd = Command::new(QPDF);
    // Arguments go through an @file to avoid command-line length limits.
    let dir = std::env::temp_dir();
    let argf = dir.join(format!("repeat-scan-args-{}-{}.txt", std::process::id(), rand_suffix()));
    {
        let mut f = std::fs::File::create(&argf).map_err(|e| e.to_string())?;
        for a in args {
            writeln!(f, "{}", a).map_err(|e| e.to_string())?;
        }
    }
    cmd.arg(format!("@{}", argf.display())).arg(file);
    cmd.stdout(Stdio::piped()).stderr(Stdio::piped());
    let child = cmd.spawn().map_err(|e| format!("qpdf_spawn:{}", e))?;
    let out = child.wait_with_output().map_err(|e| e.to_string())?;
    let _ = std::fs::remove_file(&argf);
    let code = out.status.code().unwrap_or(-1);
    let stderr = String::from_utf8_lossy(&out.stderr).into_owned();
    if code != 0 && code != 3 {
        return Err(format!("qpdf_exit_{}:{}", code, stderr.lines().next().unwrap_or("")));
    }
    let v: Value = serde_json::from_slice(&out.stdout).map_err(|e| format!("qpdf_json:{}", e))?;
    Ok((v, stderr))
}

fn rand_suffix() -> u64 {
    use std::time::{SystemTime, UNIX_EPOCH};
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(0)
}

fn objects_from(v: &Value) -> HashMap<String, Obj> {
    let mut objs = HashMap::new();
    if let Some(Value::Object(m)) = v.get("qpdf").and_then(|q| q.get(1)) {
        for (k, o) in m {
            let Some(id) = k.strip_prefix("obj:") else { continue };
            if let Some(val) = o.get("value") {
                objs.insert(id.to_string(), Obj { value: val.clone(), is_stream: false });
            } else if let Some(st) = o.get("stream") {
                let d = st.get("dict").cloned().unwrap_or(Value::Null);
                objs.insert(id.to_string(), Obj { value: d, is_stream: true });
            }
        }
    }
    objs
}

pub fn qpdf_version() -> String {
    Command::new(QPDF)
        .arg("--version")
        .output()
        .ok()
        .and_then(|o| String::from_utf8(o.stdout).ok())
        .and_then(|s| s.lines().next().map(|l| l.to_string()))
        .unwrap_or_default()
}

struct UnitDraft {
    uid: String,
    kind: &'static str,
    object: String,
    pages: Vec<u32>,
    stream_ids: Vec<String>,
    res_holder: String,
    res_value: Value,
    excluded: Option<String>,
    group: bool,
}

fn resources_of(doc: &Doc, holder_obj: &str) -> Option<(String, Value)> {
    // walk /Parent chain for inherited /Resources
    let mut cur = holder_obj.to_string();
    for _ in 0..64 {
        let o = doc.objs.get(&cur)?;
        if let Some(r) = doc.get_raw(&o.value, "/Resources") {
            let holder = match r {
                Value::String(s) if is_ref(s) => s.clone(),
                _ => format!("direct@{}", cur),
            };
            return Some((holder, doc.resolve(r).clone()));
        }
        match doc.get_raw(&o.value, "/Parent") {
            Some(Value::String(p)) if is_ref(p) => cur = p.clone(),
            _ => return None,
        }
    }
    None
}

fn binding_for(doc: &Doc, cat: &str, v: &Value) -> Binding {
    let mut b = Binding::default();
    match v {
        Value::String(s) if is_ref(s) => b.id = s.clone(),
        _ => {
            let ser = pdf_serialize(v);
            b.id = format!("direct:{}", &sha_hex(ser.as_bytes())[..16]);
            b.direct_pdf = Some(ser);
        }
    }
    let r = doc.resolve(v);
    match cat {
        "/ExtGState" => {
            let sm = doc.get(r, "/SMask");
            b.smask = !sm.is_null() && sm != &Value::String("/None".into());
        }
        "/ColorSpace" => {
            b.pattern = match r {
                Value::String(s) => s == "/Pattern",
                Value::Array(a) => a.first().map(|x| doc.resolve(x)) == Some(&Value::String("/Pattern".into())),
                _ => false,
            };
        }
        "/XObject" => {
            if let Value::String(s) = doc.get(r, "/Subtype") {
                b.subtype = Some(s.trim_start_matches('/').to_string());
            }
        }
        _ => {}
    }
    b
}

fn name_key(k: &str) -> String {
    canonical_name(k.trim_start_matches('/').as_bytes())
}

/// Builds the exchange for one PDF file.
pub fn export(path: &str, limits: &Limits) -> Result<Exchange, String> {
    let bytes = std::fs::read(path).map_err(|e| format!("read:{}", e))?;
    if bytes.len() as u64 > limits.max_input_bytes {
        return Err("input_too_large".into());
    }
    let doc_id = sha_hex(&bytes);
    let file_len = bytes.len() as u64;
    drop(bytes);
    let mut notes = Vec::new();

    let (v1, err1) = run_qpdf(
        &["--json=2".into(), "--json-key=pages".into(), "--json-key=qpdf".into(), "--json-stream-data=none".into()],
        path,
    )?;
    if !err1.trim().is_empty() {
        notes.push(format!("qpdf_warnings:{}", err1.lines().count()));
    }
    let max_obj = v1
        .get("qpdf")
        .and_then(|q| q.get(0))
        .and_then(|h| h.get("maxobjectid"))
        .and_then(|x| x.as_u64())
        .unwrap_or(0);
    let doc = Doc { objs: objects_from(&v1) };
    let pages = v1.get("pages").and_then(|p| p.as_array()).cloned().unwrap_or_default();
    drop(v1);

    // ---- page units
    let mut drafts: Vec<UnitDraft> = Vec::new();
    let mut by_tuple: HashMap<String, usize> = HashMap::new();
    for (pi, p) in pages.iter().enumerate() {
        let pno = pi as u32 + 1;
        let pobj = p.get("object").and_then(|x| x.as_str()).unwrap_or("").to_string();
        let contents: Vec<String> = p
            .get("contents")
            .and_then(|c| c.as_array())
            .map(|a| a.iter().filter_map(|x| x.as_str().map(|s| s.to_string())).collect())
            .unwrap_or_default();
        if contents.is_empty() {
            continue;
        }
        let (holder, res) = resources_of(&doc, &pobj).unwrap_or((format!("none@{}", pobj), Value::Null));
        let key = contents.join(",");
        if let Some(&ix) = by_tuple.get(&key) {
            drafts[ix].pages.push(pno);
            if drafts[ix].res_holder != holder {
                drafts[ix].excluded = Some("shared_contents_different_resources".into());
            }
            continue;
        }
        by_tuple.insert(key, drafts.len());
        drafts.push(UnitDraft {
            uid: format!("page:{}", pobj),
            kind: "page",
            object: pobj,
            pages: vec![pno],
            stream_ids: contents,
            res_holder: holder,
            res_value: res,
            excluded: None,
            group: false,
        });
    }
    // streams used by more than one distinct page tuple
    let mut stream_owner: HashMap<String, usize> = HashMap::new();
    let mut partial: HashSet<usize> = HashSet::new();
    for (i, d) in drafts.iter().enumerate() {
        for s in &d.stream_ids {
            if let Some(&o) = stream_owner.get(s) {
                if o != i {
                    partial.insert(o);
                    partial.insert(i);
                }
            } else {
                stream_owner.insert(s.clone(), i);
            }
        }
    }
    for i in partial {
        drafts[i].excluded = Some("partially_shared_contents".into());
    }

    // ---- form units (reachable through /Resources /XObject, recursively)
    let mut form_ix: HashMap<String, usize> = HashMap::new();
    let mut queue: Vec<usize> = (0..drafts.len()).collect();
    let mut qi = 0;
    while qi < queue.len() {
        let ui = queue[qi];
        qi += 1;
        let res = drafts[ui].res_value.clone();
        let parent_holder = drafts[ui].res_holder.clone();
        let parent_pages = drafts[ui].pages.clone();
        let xo = doc.get(&res, "/XObject").clone();
        let Value::Object(m) = xo else { continue };
        for (_name, r) in m.iter() {
            let Value::String(rid) = r else { continue };
            if !is_ref(rid) {
                continue;
            }
            let Some(o) = doc.objs.get(rid.as_str()) else { continue };
            if !o.is_stream || doc.get(&o.value, "/Subtype") != &Value::String("/Form".into()) {
                continue;
            }
            if let Some(&fi) = form_ix.get(rid.as_str()) {
                for p in &parent_pages {
                    if !drafts[fi].pages.contains(p) {
                        drafts[fi].pages.push(*p);
                    }
                }
                if !drafts[fi].res_holder.starts_with("own:")
                    && drafts[fi].res_holder != format!("inherited:{}", parent_holder)
                {
                    drafts[fi].excluded = Some("form_inherited_resources_ambiguous".into());
                }
                continue;
            }
            let (holder, rv) = match doc.get_raw(&o.value, "/Resources") {
                Some(Value::String(s)) if is_ref(s) => (format!("own:{}", s), doc.resolve(&Value::String(s.clone())).clone()),
                Some(v) => (format!("own:direct@{}", rid), v.clone()),
                None => (format!("inherited:{}", parent_holder), res.clone()),
            };
            let mut excluded = None;
            let group = !doc.get(&o.value, "/Group").is_null();
            if !doc.get(&o.value, "/Ref").is_null() {
                excluded = Some("reference_xobject".into());
            }
            form_ix.insert(rid.clone(), drafts.len());
            drafts.push(UnitDraft {
                uid: format!("form:{}", rid),
                kind: "form",
                object: rid.clone(),
                pages: parent_pages.clone(),
                stream_ids: vec![rid.clone()],
                res_holder: holder,
                res_value: rv,
                excluded,
                group,
            });
            queue.push(drafts.len() - 1);
        }
    }

    // ---- pass 2: decoded content streams
    let mut wanted: Vec<String> = Vec::new();
    let mut seen = HashSet::new();
    let mut stored: HashMap<String, u64> = HashMap::new();
    let mut too_large: HashSet<String> = HashSet::new();
    let mut total_stored = 0u64;
    for d in &drafts {
        for s in &d.stream_ids {
            if !seen.insert(s.clone()) {
                continue;
            }
            let len = doc.objs.get(s).map(|o| doc.get(&o.value, "/Length").as_u64().unwrap_or(0)).unwrap_or(0);
            stored.insert(s.clone(), len);
            if len > limits.max_stream_stored_bytes {
                too_large.insert(s.clone());
                continue;
            }
            total_stored += len;
            if total_stored > limits.max_content_decoded_bytes {
                too_large.insert(s.clone());
                continue;
            }
            wanted.push(s.clone());
        }
    }
    if !too_large.is_empty() {
        notes.push(format!("streams_over_size_limit:{}", too_large.len()));
    }
    let mut data: HashMap<String, Result<Vec<u8>, String>> = HashMap::new();
    let mut decoded_total = 0u64;
    // Decoded data goes to per-object files in a private temp dir (one qpdf
    // run; avoids base64 JSON of all content in memory).
    let tmpdir = std::env::temp_dir().join(format!("repeat-scan-{}-{}", std::process::id(), rand_suffix()));
    std::fs::create_dir_all(&tmpdir).map_err(|e| format!("tmpdir:{}", e))?;
    let prefix = tmpdir.join("s");
    for chunk in wanted.chunks(200_000) {
        let mut args: Vec<String> = vec![
            "--json=2".into(),
            "--json-key=qpdf".into(),
            "--json-stream-data=file".into(),
            format!("--json-stream-prefix={}", prefix.display()),
            "--decode-level=specialized".into(),
        ];
        for s in chunk {
            let p: Vec<&str> = s.split(' ').collect();
            args.push(format!("--json-object={},{}", p[0], p[1]));
        }
        let r2 = run_qpdf(&args, path);
        let (v2, _) = match r2 {
            Ok(x) => x,
            Err(e) => {
                let _ = std::fs::remove_dir_all(&tmpdir);
                return Err(e);
            }
        };
        if let Some(Value::Object(m)) = v2.get("qpdf").and_then(|q| q.get(1)) {
            for (k, o) in m {
                let Some(id) = k.strip_prefix("obj:") else { continue };
                let Some(st) = o.get("stream") else {
                    data.insert(id.to_string(), Err("not_a_stream".into()));
                    continue;
                };
                let dict = st.get("dict").cloned().unwrap_or(Value::Null);
                if dict.get("/Filter").map(|f| !f.is_null()).unwrap_or(false) {
                    data.insert(id.to_string(), Err("undecodable_filter".into()));
                    continue;
                }
                let b = st
                    .get("datafile")
                    .and_then(|d| d.as_str())
                    .and_then(|f| {
                        let r = std::fs::read(f).ok();
                        let _ = std::fs::remove_file(f);
                        r
                    })
                    .or_else(|| {
                        st.get("data")
                            .and_then(|d| d.as_str())
                            .and_then(|s| base64::engine::general_purpose::STANDARD.decode(s).ok())
                    });
                match b {
                    Some(b) => {
                        decoded_total += b.len() as u64;
                        if decoded_total > limits.max_content_decoded_bytes {
                            data.insert(id.to_string(), Err("decoded_size_limit".into()));
                        } else {
                            data.insert(id.to_string(), Ok(b));
                        }
                    }
                    None => {
                        data.insert(id.to_string(), Err("no_stream_data".into()));
                    }
                }
            }
        }
    }

    let _ = std::fs::remove_dir_all(&tmpdir);

    // ---- assemble units, tokenize
    let mut units = Vec::new();
    let mut tokens_left = limits.max_tokens;
    let mut dup_index: HashMap<(String, String), String> = HashMap::new();
    let mut token_limit_noted = false;
    for d in drafts {
        let mut excluded = d.excluded.clone();
        let mut unit_data = Vec::new();
        let mut streams = Vec::new();
        for (k, s) in d.stream_ids.iter().enumerate() {
            if k > 0 {
                unit_data.push(b'\n');
            }
            let off = unit_data.len() as u32;
            let mut sha = String::new();
            if too_large.contains(s) {
                excluded.get_or_insert("stream_size_limit".into());
            } else {
                match data.get(s) {
                    Some(Ok(b)) => {
                        sha = sha_hex(b);
                        unit_data.extend_from_slice(b);
                    }
                    Some(Err(e)) => {
                        excluded.get_or_insert(e.clone());
                    }
                    None => {
                        excluded.get_or_insert("stream_missing".into());
                    }
                }
            }
            streams.push(StreamRef {
                obj: s.clone(),
                offset: off,
                len: unit_data.len() as u32 - off,
                stored_bytes: *stored.get(s).unwrap_or(&0),
                sha256: sha,
            });
        }
        // resources
        let mut resources: BTreeMap<String, BTreeMap<String, Binding>> = BTreeMap::new();
        let mut has_xobject_dict = false;
        if let Value::Object(rm) = doc.resolve(&d.res_value) {
            for (cat, sub) in rm {
                if cat == "/XObject" {
                    has_xobject_dict = true;
                }
                if let Value::Object(entries) = doc.resolve(sub) {
                    let mut mm = BTreeMap::new();
                    for (n, v) in entries {
                        mm.insert(name_key(n), binding_for(&doc, cat, v));
                    }
                    resources.insert(cat.trim_start_matches('/').to_string(), mm);
                }
            }
        }
        // duplicate detection: identical decoded data + identical bindings
        let mut duplicate_of = None;
        if excluded.is_none() {
            let dkey = (sha_hex(&unit_data), serde_json::to_string(&resources).unwrap_or_default());
            if let Some(first) = dup_index.get(&dkey) {
                duplicate_of = Some(first.clone());
            } else {
                dup_index.insert(dkey, d.uid.clone());
            }
        }
        let mut ops = Vec::new();
        if excluded.is_none() && duplicate_of.is_none() {
            let mut lx = Lexer::new(&unit_data, tokens_left);
            match lx.run() {
                Ok(o) => ops = o,
                Err(e) => {
                    if e == "token_limit" && !token_limit_noted {
                        notes.push("token_limit_reached".into());
                        token_limit_noted = true;
                    }
                    excluded = Some(format!("tokenize:{}", e));
                }
            }
            tokens_left = tokens_left.saturating_sub(lx.tokens);
        }
        units.push(Unit {
            uid: d.uid,
            kind: d.kind.into(),
            object: d.object,
            pages: d.pages,
            streams,
            resources_holder: d.res_holder,
            has_xobject_dict,
            resources,
            excluded,
            duplicate_of,
            transparency_group: d.group,
            data: unit_data,
            ops,
        });
    }

    Ok(Exchange {
        format: FORMAT_NAME.into(),
        version: FORMAT_VERSION,
        document: Document {
            id: doc_id,
            path: path.to_string(),
            bytes: file_len,
            pages: pages.len() as u32,
            max_object_id: max_obj,
            qpdf_version: qpdf_version(),
        },
        limits: limits.clone(),
        units,
        notes,
    })
}
