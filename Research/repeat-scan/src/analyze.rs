//! Repeat analysis over the exchange format.
//!
//! 1. Interpretation: each unit's op list becomes a tree of blocks
//!    (path object, single state setter, `sh`, balanced q…Q group) while a
//!    symbolic graphics state (interned, exact) is tracked. Anything outside
//!    the round-1 search space taints its block with a reason.
//! 2. Index: every block gets an id from its exact canonical token key
//!    (resource *names*, numbers as exact decimals). A suffix array + LCP over
//!    all block sequences enumerates repeated runs (left-maximal LCP
//!    intervals); the best K by an uncompressed estimate are materialized.
//!    The translation-invariant mode uses keys with outer-space coordinates
//!    taken relative to the block's first point.
//! 3. Confirmation: per occurrence full canonical token comparison, resolved
//!    resource bindings, entry state of every parameter the run reads before
//!    writing (CTM, clip, ExtGState chain, colors, line params), and for the
//!    translation mode the exact relative anchor vector. Occurrences are
//!    partitioned; only classes with ≥2 disjoint occurrences survive.
//! 4. Byte balance: lazy greedy over real zlib-9 recompression of every
//!    affected stream (original vs. rewritten with `/FxN Do`), minus form
//!    object, /BBox, /Resources, xref and per-resource-dict costs. The
//!    marginal saving is recomputed after every accepted replacement.

use crate::exchange::*;
use crate::zip;
use serde::Serialize;
use std::collections::{BTreeMap, BinaryHeap, HashMap, HashSet};

const NP: usize = 14;
const CTM: usize = 0;
const CLIP: usize = 1;
const GS: usize = 2;
const SCS: usize = 3;
const SCOL: usize = 4;
const FCS: usize = 5;
const FCOL: usize = 6;
const LW: usize = 7;
const CAP: usize = 8;
const JOIN: usize = 9;
const MITER: usize = 10;
const DASH: usize = 11;
const RI: usize = 12;
const FLAT: usize = 13;
const PNAMES: [&str; NP] =
    ["ctm", "clip", "extgstate", "stroke_cs", "stroke_color", "fill_cs", "fill_color", "line_width", "line_cap", "line_join", "miter", "dash", "intent", "flatness"];

const fn bit(p: usize) -> u16 {
    1 << p
}
const PAINT_COMMON: u16 = bit(CTM) | bit(CLIP) | bit(GS) | bit(RI) | bit(FLAT);
const STROKE_READS: u16 = bit(SCS) | bit(SCOL) | bit(LW) | bit(CAP) | bit(JOIN) | bit(MITER) | bit(DASH);
const FILL_READS: u16 = bit(FCS) | bit(FCOL);

type State = [u32; NP];

// ------------------------------------------------------------------ decimals

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
struct Dec {
    m: i128,
    s: u32,
}
impl Dec {
    fn parse(t: &str) -> Option<Dec> {
        let (neg, t) = match t.strip_prefix('-') {
            Some(r) => (true, r),
            None => (false, t),
        };
        let (ip, fp) = match t.split_once('.') {
            Some((a, b)) => (a, b),
            None => (t, ""),
        };
        if ip.len() + fp.len() > 30 {
            return None;
        }
        let mut m: i128 = 0;
        for c in ip.bytes().chain(fp.bytes()) {
            m = m.checked_mul(10)?.checked_add((c - b'0') as i128)?;
        }
        Some(Dec { m: if neg { -m } else { m }, s: fp.len() as u32 }.norm())
    }
    fn norm(mut self) -> Dec {
        while self.s > 0 && self.m % 10 == 0 {
            self.m /= 10;
            self.s -= 1;
        }
        if self.m == 0 {
            self.s = 0;
        }
        self
    }
    fn sub(self, o: Dec) -> Option<Dec> {
        let s = self.s.max(o.s);
        let a = self.m.checked_mul(10i128.checked_pow(s - self.s)?)?;
        let b = o.m.checked_mul(10i128.checked_pow(s - o.s)?)?;
        Some(Dec { m: a.checked_sub(b)?, s }.norm())
    }
    fn to_string(self) -> String {
        if self.s == 0 {
            return self.m.to_string();
        }
        let neg = self.m < 0;
        let digits = self.m.unsigned_abs().to_string();
        let s = self.s as usize;
        let padded = if digits.len() <= s { format!("{}{}", "0".repeat(s - digits.len() + 1), digits) } else { digits };
        let (a, b) = padded.split_at(padded.len() - s);
        format!("{}{}.{}", if neg { "-" } else { "" }, a, b)
    }
}

// ------------------------------------------------------------------ keys

fn write_operand(o: &Operand, out: &mut Vec<u8>) {
    match o {
        Operand::N(n) => {
            out.push(b'N');
            out.extend_from_slice(n.as_bytes());
            out.push(0);
        }
        Operand::Name(n) => {
            out.push(b'/');
            out.extend_from_slice(n.as_bytes());
            out.push(0);
        }
        Operand::Str(h) => {
            out.push(b'S');
            out.extend_from_slice(h.as_bytes());
            out.push(0);
        }
        Operand::Arr(v) => {
            out.push(b'[');
            for x in v {
                write_operand(x, out);
            }
            out.push(b']');
        }
        Operand::Dict(kv) => {
            out.push(b'<');
            for (k, v) in kv {
                out.extend_from_slice(k.as_bytes());
                out.push(0);
                write_operand(v, out);
            }
            out.push(b'>');
        }
        Operand::Bool(b) => out.push(if *b { b'T' } else { b'F' }),
        Operand::Null => out.push(b'Z'),
    }
}
fn op_key(op: &Op, out: &mut Vec<u8>) {
    out.extend_from_slice(op.op.as_bytes());
    out.push(1);
    for a in &op.a {
        write_operand(a, out);
    }
    out.push(2);
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Cls {
    PathCons,
    Paint { fill: bool, stroke: bool },
    Clip,
    Push,
    Pop,
    Setter,
    Sh,
    Do,
    Bt,
    Et,
    McBegin,
    McEnd,
    McPoint,
    Bx,
    Ex,
    Type3,
    InlineImg,
    TextState,
    TextShow,
    Bad,
}

fn classify(op: &Op) -> Cls {
    if let Some(x) = &op.x {
        return if x == "inline_image" { Cls::InlineImg } else { Cls::Bad };
    }
    match op.op.as_str() {
        "m" | "l" | "c" | "v" | "y" | "h" | "re" => Cls::PathCons,
        "S" | "s" => Cls::Paint { fill: false, stroke: true },
        "f" | "F" | "f*" => Cls::Paint { fill: true, stroke: false },
        "B" | "B*" | "b" | "b*" => Cls::Paint { fill: true, stroke: true },
        "n" => Cls::Paint { fill: false, stroke: false },
        "W" | "W*" => Cls::Clip,
        "q" => Cls::Push,
        "Q" => Cls::Pop,
        "cm" | "w" | "J" | "j" | "M" | "d" | "ri" | "i" | "gs" | "CS" | "cs" | "SC" | "SCN" | "sc" | "scn" | "G" | "g"
        | "RG" | "rg" | "K" | "k" => Cls::Setter,
        "sh" => Cls::Sh,
        "Do" => Cls::Do,
        "BT" => Cls::Bt,
        "ET" => Cls::Et,
        "BMC" | "BDC" => Cls::McBegin,
        "EMC" => Cls::McEnd,
        "MP" | "DP" => Cls::McPoint,
        "BX" => Cls::Bx,
        "EX" => Cls::Ex,
        "d0" | "d1" => Cls::Type3,
        "Tc" | "Tw" | "Tz" | "TL" | "Tf" | "Tr" | "Ts" => Cls::TextState,
        "Td" | "TD" | "Tm" | "T*" | "Tj" | "TJ" | "'" | "\"" => Cls::TextShow,
        _ => Cls::Bad,
    }
}

fn setter_writes(op: &str) -> u16 {
    match op {
        "w" => bit(LW),
        "J" => bit(CAP),
        "j" => bit(JOIN),
        "M" => bit(MITER),
        "d" => bit(DASH),
        "ri" => bit(RI),
        "i" => bit(FLAT),
        "CS" | "G" | "RG" | "K" => bit(SCS) | bit(SCOL),
        "SC" | "SCN" => bit(SCOL),
        "cs" | "g" | "rg" | "k" => bit(FCS) | bit(FCOL),
        "sc" | "scn" => bit(FCOL),
        _ => 0, // cm, gs compose with the inherited value
    }
}

const DEVICE_CS: [&str; 4] = ["DeviceGray", "DeviceRGB", "DeviceCMYK", "Pattern"];

// ------------------------------------------------------------------ blocks

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Path,
    Setter,
    Sh,
    Group,
    Opaque,
}

struct Block {
    unit: u32,
    kind: Kind,
    lo: u32,
    hi: u32, // inclusive op index
    s: u32,
    e: u32,
    taint: Option<String>,
    key: Vec<u8>,
    tx: Result<(Vec<u8>, Option<(Dec, Dec)>), &'static str>,
    bind: Vec<u8>,
    reads: u16,
    writes: u16,
    paints: bool,
    entry: State,
    /// outer-space coordinate bounds (for /BBox cost), None if inner cm present
    bounds: Option<[f64; 4]>,
    /// a clip set earlier in this unit is in effect at block entry
    under_clip: bool,
}

struct Seq {
    blocks: Vec<usize>,
}

struct Interner {
    map: HashMap<(u32, Vec<u8>), u32>,
}
impl Interner {
    fn get(&mut self, parent: u32, key: &[u8]) -> u32 {
        let n = self.map.len() as u32 + 1;
        *self.map.entry((parent, key.to_vec())).or_insert(n)
    }
}

#[derive(Default, Serialize, Clone)]
pub struct Tally {
    pub blocks: u64,
    pub bytes: u64,
}

struct Model<'a> {
    ex: &'a Exchange,
    blocks: Vec<Block>,
    seqs: Vec<Seq>,
    interner: Interner,
    taints: BTreeMap<String, Tally>,
    unit_exclusions: BTreeMap<String, Tally>,
    limit_notes: Vec<String>,
    do_uses: HashMap<String, u32>,
    init_clip: u32,
    /// sensitivity mode: analyze inside transparency-group forms, allow runs
    /// under an active clip, do not require identical inherited state
    /// (a Form XObject inherits it at the Do site anyway).
    relaxed: bool,
    /// executions of a unit's content: pages using it, incl. identical duplicates
    use_weight: HashMap<String, u32>,
}

fn lookup<'u>(u: &'u Unit, cat: &str, name: &str) -> Option<&'u Binding> {
    u.resources.get(cat).and_then(|m| m.get(name))
}

impl<'a> Model<'a> {
    fn op_bind(&self, u: &Unit, op: &Op, bind: &mut Vec<u8>) -> Result<(), String> {
        let cat = match op.op.as_str() {
            "gs" => "ExtGState",
            "CS" | "cs" => "ColorSpace",
            "sh" => "Shading",
            "SCN" | "scn" => {
                if matches!(op.a.last(), Some(Operand::Name(_))) {
                    return Err("pattern_color".into());
                }
                return Ok(());
            }
            _ => return Ok(()),
        };
        let Some(Operand::Name(n)) = op.a.first() else { return Err("operand_mismatch".into()) };
        if cat == "ColorSpace" && DEVICE_CS.contains(&n.as_str()) {
            if n == "Pattern" {
                return Err("pattern_colorspace".into());
            }
            return Ok(());
        }
        let Some(b) = lookup(u, cat, n) else { return Err("unresolved_resource".into()) };
        if b.smask {
            return Err("softmask_extgstate".into());
        }
        if b.pattern {
            return Err("pattern_colorspace".into());
        }
        bind.extend_from_slice(cat.as_bytes());
        bind.push(b':');
        bind.extend_from_slice(n.as_bytes());
        bind.push(b'=');
        bind.extend_from_slice(b.id.as_bytes());
        bind.push(b';');
        Ok(())
    }

    fn state_key(&self, u: &Unit, op: &Op) -> Vec<u8> {
        let mut k = Vec::new();
        op_key(op, &mut k);
        if let Some(Operand::Name(n)) = op.a.first() {
            let cat = match op.op.as_str() {
                "gs" => "ExtGState",
                "CS" | "cs" => "ColorSpace",
                _ => "",
            };
            if !cat.is_empty() {
                if let Some(b) = lookup(u, cat, n) {
                    k.extend_from_slice(b.id.as_bytes());
                }
            }
        }
        k
    }

    fn apply(&mut self, st: &mut State, u: &Unit, op: &Op) {
        let k = self.state_key(u, op);
        let i = &mut self.interner;
        match op.op.as_str() {
            "cm" => st[CTM] = i.get(st[CTM], &k),
            "gs" => {
                for p in [GS, LW, CAP, JOIN, MITER, DASH, RI, FLAT] {
                    st[p] = i.get(st[p], &k);
                }
            }
            "w" => st[LW] = i.get(0, &k),
            "J" => st[CAP] = i.get(0, &k),
            "j" => st[JOIN] = i.get(0, &k),
            "M" => st[MITER] = i.get(0, &k),
            "d" => st[DASH] = i.get(0, &k),
            "ri" => st[RI] = i.get(0, &k),
            "i" => st[FLAT] = i.get(0, &k),
            "CS" | "G" | "RG" | "K" => {
                st[SCS] = i.get(0, &k);
                st[SCOL] = i.get(st[SCS], b"set");
            }
            "cs" | "g" | "rg" | "k" => {
                st[FCS] = i.get(0, &k);
                st[FCOL] = i.get(st[FCS], b"set");
            }
            "SC" | "SCN" => st[SCOL] = i.get(0, &k),
            "sc" | "scn" => st[FCOL] = i.get(0, &k),
            _ => {}
        }
    }

    fn taint_leaf(&mut self, reason: &str, bytes: u64) {
        let t = self.taints.entry(reason.to_string()).or_default();
        t.blocks += 1;
        t.bytes += bytes;
    }

    #[allow(clippy::too_many_arguments)]
    fn add_block(
        &mut self,
        ui: usize,
        kind: Kind,
        lo: usize,
        hi: usize,
        children: Option<&[usize]>,
        mut taint: Option<String>,
        entry: State,
        mc: bool,
        bx: bool,
    ) -> usize {
        let ex: &'a Exchange = self.ex;
        let u = &ex.units[ui];
        let ops = &u.ops[lo..=hi];
        let s = ops[0].s;
        let e = ops[ops.len() - 1].e;
        let mut reads = 0u16;
        let mut writes = 0u16;
        let mut paints = false;
        let mut bind = Vec::new();
        let mut leaf = taint.is_some();
        match kind {
            Kind::Path => {
                if let Cls::Paint { fill, stroke } = classify(&ops[ops.len() - 1]) {
                    reads = PAINT_COMMON | if fill { FILL_READS } else { 0 } | if stroke { STROKE_READS } else { 0 };
                    paints = true;
                }
            }
            Kind::Setter | Kind::Sh => {
                if taint.is_none() {
                    if let Err(r) = self.op_bind(u, &ops[0], &mut bind) {
                        taint = Some(r);
                        leaf = true;
                    }
                }
                if kind == Kind::Sh {
                    reads = PAINT_COMMON;
                    paints = true;
                } else {
                    writes = setter_writes(&ops[0].op);
                }
            }
            Kind::Group => {
                let mut known = 0u16;
                for &c in children.unwrap_or(&[]) {
                    let b = &self.blocks[c];
                    reads |= b.reads & !known;
                    known |= b.writes;
                    paints |= b.paints;
                    bind.extend_from_slice(&b.bind);
                    if b.taint.is_some() && taint.is_none() {
                        taint = Some("contains_excluded".into());
                    }
                }
            }
            Kind::Opaque => {}
        }
        if taint.is_none() && mc {
            taint = Some("marked_content".into());
            leaf = true;
        }
        if taint.is_none() && bx {
            taint = Some("compat_section".into());
            leaf = true;
        }
        if leaf {
            if let Some(t) = &taint {
                let t = t.clone();
                self.taint_leaf(&t, (e - s) as u64);
            }
        }
        let mut key = Vec::new();
        let mut tx: Result<(Vec<u8>, Option<(Dec, Dec)>), &'static str> = Err("tainted");
        let mut bounds = None;
        if taint.is_none() {
            for op in ops {
                op_key(op, &mut key);
            }
            tx = tx_normalize(ops, kind);
            bounds = outer_bounds(ops);
        }
        self.blocks.push(Block {
            unit: ui as u32,
            kind,
            lo: lo as u32,
            hi: hi as u32,
            s,
            e,
            taint,
            key,
            tx,
            bind,
            reads,
            writes,
            paints,
            entry,
            bounds,
            under_clip: entry[CLIP] != self.init_clip,
        });
        self.blocks.len() - 1
    }

    fn build_unit(&mut self, ui: usize) -> Result<(), String> {
        let ex: &'a Exchange = self.ex;
        let u = &ex.units[ui];
        let n = u.ops.len();
        if n == 0 {
            return Ok(());
        }
        struct Frame {
            lo: usize,
            children: Vec<usize>,
            saved: State,
            entry: State,
        }
        let mut st: State = [0; NP];
        if u.kind == "form" {
            let id = self.interner.get(0, format!("formentry:{}", u.uid).as_bytes());
            st = [id; NP];
        }
        self.init_clip = st[CLIP];
        let mut frames: Vec<Frame> = vec![Frame { lo: 0, children: vec![], saved: st, entry: st }];
        let mut path: Option<(usize, bool, State)> = None;
        let mut text: Option<(usize, State)> = None;
        let mut mc = 0i32;
        let mut bx = 0i32;
        let max_depth = self.ex.limits.max_group_depth as usize;
        let mut i = 0;
        while i < n {
            let op = &u.ops[i];
            let cls = classify(op);
            if let Some((tlo, tst)) = text {
                match cls {
                    Cls::Et => {
                        let b = self.add_block(ui, Kind::Opaque, tlo, i, None, Some("text_object".into()), tst, false, false);
                        frames.last_mut().unwrap().children.push(b);
                        text = None;
                    }
                    Cls::Push | Cls::Pop => return Err("q_or_Q_inside_text_object".into()),
                    Cls::Setter => {
                        let mut s2 = st;
                        self.apply(&mut s2, u, op);
                        st = s2;
                    }
                    Cls::McBegin => mc += 1,
                    Cls::McEnd => mc -= 1,
                    _ => {}
                }
                i += 1;
                continue;
            }
            if let Some((plo, _, pst)) = path {
                if !matches!(cls, Cls::PathCons | Cls::Clip | Cls::Paint { .. }) {
                    let b = self.add_block(ui, Kind::Opaque, plo, i - 1, None, Some("incomplete_path".into()), pst, false, false);
                    frames.last_mut().unwrap().children.push(b);
                    path = None;
                }
            }
            let (inmc, inbx) = (mc > 0, bx > 0);
            let single = |m: &mut Self, frames: &mut Vec<Frame>, reason: &str, st: State| {
                let b = m.add_block(ui, Kind::Opaque, i, i, None, Some(reason.to_string()), st, false, false);
                frames.last_mut().unwrap().children.push(b);
            };
            match cls {
                Cls::PathCons => {
                    if path.is_none() {
                        path = Some((i, false, st));
                    }
                }
                Cls::Clip => match path.as_mut() {
                    Some(p) => p.1 = true,
                    None => single(self, &mut frames, "clipping", st),
                },
                Cls::Paint { .. } => match path.take() {
                    Some((plo, clip, pst)) => {
                        let taint = if clip { Some("clipping".to_string()) } else { None };
                        let b = self.add_block(ui, Kind::Path, plo, i, None, taint, pst, inmc, inbx);
                        frames.last_mut().unwrap().children.push(b);
                        if clip {
                            let mut k = self.blocks[b].key.clone();
                            if k.is_empty() {
                                for o in &u.ops[plo..=i] {
                                    op_key(o, &mut k);
                                }
                            }
                            k.extend_from_slice(&st[CTM].to_le_bytes());
                            st[CLIP] = self.interner.get(st[CLIP], &k);
                        }
                    }
                    None => single(self, &mut frames, "paint_without_path", st),
                },
                Cls::Push => {
                    if frames.len() > max_depth {
                        return Err("group_depth_limit".into());
                    }
                    frames.push(Frame { lo: i, children: vec![], saved: st, entry: st });
                }
                Cls::Pop => {
                    if frames.len() == 1 {
                        single(self, &mut frames, "unbalanced_Q", st);
                    } else {
                        let f = frames.pop().unwrap();
                        let b = self.add_block(ui, Kind::Group, f.lo, i, Some(&f.children), None, f.entry, false, false);
                        self.seqs.push(Seq { blocks: f.children });
                        frames.last_mut().unwrap().children.push(b);
                        st = f.saved;
                    }
                }
                Cls::Setter => {
                    let b = self.add_block(ui, Kind::Setter, i, i, None, None, st, inmc, inbx);
                    frames.last_mut().unwrap().children.push(b);
                    let mut s2 = st;
                    self.apply(&mut s2, u, op);
                    st = s2;
                }
                Cls::Sh => {
                    let b = self.add_block(ui, Kind::Sh, i, i, None, None, st, inmc, inbx);
                    frames.last_mut().unwrap().children.push(b);
                }
                Cls::Do => {
                    if let Some(Operand::Name(nm)) = op.a.first() {
                        if let Some(bd) = lookup(u, "XObject", nm) {
                            let w = *self.use_weight.get(&u.uid).unwrap_or(&1);
                            *self.do_uses.entry(bd.id.clone()).or_default() += w;
                        }
                    }
                    single(self, &mut frames, "xobject_do", st)
                }
                Cls::Bt => text = Some((i, st)),
                Cls::Et => single(self, &mut frames, "unbalanced_ET", st),
                Cls::McBegin => {
                    mc += 1;
                    single(self, &mut frames, "marked_content", st)
                }
                Cls::McEnd => {
                    mc -= 1;
                    single(self, &mut frames, "marked_content", st)
                }
                Cls::McPoint => single(self, &mut frames, "marked_content", st),
                Cls::Bx => {
                    bx += 1;
                    single(self, &mut frames, "compat_section", st)
                }
                Cls::Ex => {
                    bx -= 1;
                    single(self, &mut frames, "compat_section", st)
                }
                Cls::Type3 => single(self, &mut frames, "type3_glyph_op", st),
                Cls::InlineImg => single(self, &mut frames, "inline_image", st),
                Cls::TextState => single(self, &mut frames, "text_state_op", st),
                Cls::TextShow => single(self, &mut frames, "text_op_outside_BT", st),
                Cls::Bad => {
                    let r = op.x.clone().unwrap_or_else(|| "unknown_operator".into());
                    let r = if r.starts_with("operand_mismatch") { "operand_mismatch".to_string() } else { r };
                    single(self, &mut frames, &r, st)
                }
            }
            i += 1;
        }
        if let Some((plo, _, pst)) = path {
            let b = self.add_block(ui, Kind::Opaque, plo, n - 1, None, Some("incomplete_path".into()), pst, false, false);
            frames.last_mut().unwrap().children.push(b);
        }
        if let Some((tlo, tst)) = text {
            let b = self.add_block(ui, Kind::Opaque, tlo, n - 1, None, Some("unterminated_text_object".into()), tst, false, false);
            frames.last_mut().unwrap().children.push(b);
        }
        while frames.len() > 1 {
            let f = frames.pop().unwrap();
            // unterminated q: children analyzed, the group itself is no candidate
            let b = self.add_block(ui, Kind::Opaque, f.lo, n - 1, None, Some("unterminated_q".into()), f.entry, false, false);
            self.seqs.push(Seq { blocks: f.children });
            frames.last_mut().unwrap().children.push(b);
        }
        let root = frames.pop().unwrap();
        self.seqs.push(Seq { blocks: root.children });
        Ok(())
    }
}

/// Coordinates in the block's outer user space are made relative to the
/// first outer point; everything in an inner space (after a `cm` inside a
/// group) must match exactly. A top-level `cm` setter or an outer `sh`
/// cannot be translated and is rejected for this mode.
fn tx_normalize(ops: &[Op], kind: Kind) -> Result<(Vec<u8>, Option<(Dec, Dec)>), &'static str> {
    if kind == Kind::Setter && ops[0].op == "cm" {
        return Err("tx_top_level_cm");
    }
    let mut key = Vec::new();
    let mut anchor: Option<(Dec, Dec)> = None;
    let mut outer = true;
    let mut stack = Vec::new();
    for op in ops {
        let pairs: &[usize] = match (op.op.as_str(), outer) {
            ("m" | "l", true) => &[0],
            ("c", true) => &[0, 2, 4],
            ("v" | "y", true) => &[0, 2],
            ("re", true) => &[0],
            ("cm", true) => &[4],
            ("sh", true) => return Err("tx_shading_outer_space"),
            _ => &[],
        };
        match op.op.as_str() {
            "q" => stack.push(outer),
            "Q" => outer = stack.pop().unwrap_or(true),
            _ => {}
        }
        if pairs.is_empty() {
            op_key(op, &mut key);
            continue;
        }
        key.extend_from_slice(op.op.as_bytes());
        key.push(1);
        let mut k = 0;
        while k < op.a.len() {
            if pairs.contains(&k) {
                let (Operand::N(xs), Operand::N(ys)) = (&op.a[k], &op.a[k + 1]) else { return Err("tx_bad_operand") };
                let x = Dec::parse(xs).ok_or("tx_number_range")?;
                let y = Dec::parse(ys).ok_or("tx_number_range")?;
                let a = *anchor.get_or_insert((x, y));
                let rx = x.sub(a.0).ok_or("tx_number_range")?;
                let ry = y.sub(a.1).ok_or("tx_number_range")?;
                write_operand(&Operand::N(rx.to_string()), &mut key);
                write_operand(&Operand::N(ry.to_string()), &mut key);
                k += 2;
            } else {
                write_operand(&op.a[k], &mut key);
                k += 1;
            }
        }
        key.push(2);
        if op.op == "cm" {
            outer = false;
        }
    }
    Ok((key, anchor))
}

fn outer_bounds(ops: &[Op]) -> Option<[f64; 4]> {
    let mut b = [f64::MAX, f64::MAX, f64::MIN, f64::MIN];
    let mut any = false;
    for op in ops {
        let nums: Vec<f64> = op.a.iter().filter_map(|a| if let Operand::N(n) = a { n.parse().ok() } else { None }).collect();
        let pts: Vec<(f64, f64)> = match op.op.as_str() {
            "cm" => return None,
            "m" | "l" | "c" | "v" | "y" => nums.chunks(2).filter(|c| c.len() == 2).map(|c| (c[0], c[1])).collect(),
            "re" if nums.len() == 4 => vec![(nums[0], nums[1]), (nums[0] + nums[2], nums[1] + nums[3])],
            _ => vec![],
        };
        for (x, y) in pts {
            any = true;
            b[0] = b[0].min(x);
            b[1] = b[1].min(y);
            b[2] = b[2].max(x);
            b[3] = b[3].max(y);
        }
    }
    if any {
        Some(b)
    } else {
        None
    }
}

// ------------------------------------------------------------------ suffix array

fn suffix_array(s: &[u32]) -> Vec<u32> {
    let n = s.len();
    let mut sa: Vec<u32> = (0..n as u32).collect();
    if n == 0 {
        return sa;
    }
    let mut rank: Vec<u32> = s.to_vec();
    let mut tmp = vec![0u32; n];
    let mut k = 1usize;
    loop {
        let key = |i: u32, rank: &Vec<u32>| -> u64 {
            let i = i as usize;
            ((rank[i] as u64) << 32) | if i + k < n { rank[i + k] as u64 + 1 } else { 0 }
        };
        sa.sort_unstable_by_key(|&i| key(i, &rank));
        tmp[sa[0] as usize] = 0;
        for j in 1..n {
            let d = key(sa[j], &rank) != key(sa[j - 1], &rank);
            tmp[sa[j] as usize] = tmp[sa[j - 1] as usize] + d as u32;
        }
        std::mem::swap(&mut rank, &mut tmp);
        if rank[sa[n - 1] as usize] as usize == n - 1 {
            break;
        }
        k *= 2;
        if k >= n {
            break;
        }
    }
    sa
}

fn lcp_kasai(s: &[u32], sa: &[u32]) -> Vec<u32> {
    let n = s.len();
    let mut rank = vec![0u32; n];
    for (i, &p) in sa.iter().enumerate() {
        rank[p as usize] = i as u32;
    }
    let mut lcp = vec![0u32; n]; // lcp[i] = lcp(sa[i-1], sa[i])
    let mut h = 0usize;
    for i in 0..n {
        let r = rank[i] as usize;
        if r > 0 {
            let j = sa[r - 1] as usize;
            while i + h < n && j + h < n && s[i + h] == s[j + h] {
                h += 1;
            }
            lcp[r] = h as u32;
            h = h.saturating_sub(1);
        } else {
            h = 0;
        }
    }
    lcp
}

// ------------------------------------------------------------------ candidates

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Mode {
    Exact,
    Translate,
}

struct Occ {
    unit: usize,
    stream: usize,
    s: u32,
    e: u32,
    residual: Vec<u8>,
    offset: Option<(String, String)>,
    pages: Vec<u32>,
}

struct Cand {
    est: i64,
    blocks: usize,
    form_content: Vec<u8>,
    form_res: Vec<(String, String, String)>, // cat, name, binding cost text
    bbox: String,
    occs: Vec<Occ>,
}

#[derive(Default, Serialize)]
pub struct Rejections {
    pub resource_binding_mismatch: u64,
    pub entry_state_mismatch: u64,
    pub anchor_mismatch: u64,
    pub token_mismatch: u64,
    pub crosses_stream_boundary: u64,
    pub self_overlap: u64,
    pub under_active_clip: u64,
    pub entry_state_param: BTreeMap<String, u64>,
}

#[derive(Serialize, Clone)]
pub struct Hit {
    pub occurrences: usize,
    pub units: usize,
    pub pages: Vec<u32>,
    pub blocks: usize,
    pub form_content_bytes: usize,
    pub marginal_saving_zlib9: i64,
    pub sample: String,
    pub locations: Vec<(String, u32, u32)>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub offsets_sample: Vec<(String, String)>,
}

#[derive(Default, Serialize)]
pub struct ModeReport {
    pub lcp_intervals: u64,
    pub candidates_materialized: usize,
    pub candidate_classes: usize,
    pub rejections: Rejections,
    pub theoretical_potential_zlib9: i64,
    pub accepted: usize,
    pub evaluations: u64,
    pub deflate_work_bytes: u64,
    pub gross_stream_saving_zlib9: i64,
    pub form_cost_zlib9: i64,
    pub resource_cost: i64,
    pub net_saving_zlib9: i64,
    pub net_saving_ld12: i64,
    pub affected_streams: usize,
    pub limit_hit: Option<String>,
    pub hits: Vec<Hit>,
}

impl<'a> Model<'a> {
    fn block_valid(&self, b: &Block, mode: Mode) -> bool {
        b.taint.is_none() && (mode == Mode::Exact || b.tx.is_ok())
    }

    fn mode_key<'b>(&self, b: &'b Block, mode: Mode) -> &'b [u8] {
        match mode {
            Mode::Exact => &b.key,
            Mode::Translate => &b.tx.as_ref().unwrap().0,
        }
    }

    fn find_candidates(&self, mode: Mode, rep: &mut ModeReport) -> Vec<Cand> {
        // ---- text
        let mut ids: HashMap<&[u8], u32> = HashMap::new();
        let mut text: Vec<u32> = Vec::new();
        let mut pos_seq: Vec<(u32, u32)> = Vec::new();
        let mut fresh: u32 = u32::MAX;
        let mut next_id: u32 = 0;
        for (si, sq) in self.seqs.iter().enumerate() {
            for (k, &bi) in sq.blocks.iter().enumerate() {
                let b = &self.blocks[bi];
                let id = if self.block_valid(b, mode) {
                    let key = self.mode_key(b, mode);
                    *ids.entry(key).or_insert_with(|| {
                        next_id += 1;
                        next_id
                    })
                } else {
                    fresh -= 1;
                    fresh
                };
                text.push(id);
                pos_seq.push((si as u32, k as u32));
            }
            fresh -= 1;
            text.push(fresh);
            pos_seq.push((u32::MAX, 0));
        }
        let n = text.len();
        if n < 4 {
            return vec![];
        }
        // compact alphabet: fresh ids are large but distinct; keep as is.
        let sa = suffix_array(&text);
        let lcp = lcp_kasai(&text, &sa);
        // prefix sums over positions
        let mut bytes_pre = vec![0u64; n + 1];
        let mut paint_pre = vec![0u32; n + 1];
        for p in 0..n {
            let (si, k) = pos_seq[p];
            let (bl, pa) = if si == u32::MAX {
                (0, 0)
            } else {
                let b = &self.blocks[self.seqs[si as usize].blocks[k as usize]];
                ((b.e - b.s) as u64, b.paints as u32)
            };
            bytes_pre[p + 1] = bytes_pre[p] + bl;
            paint_pre[p + 1] = paint_pre[p] + pa;
        }
        // left-maximality via BWT change counts
        let bwt: Vec<u32> = sa.iter().map(|&p| if p == 0 { u32::MAX } else { text[p as usize - 1] }).collect();
        let mut bwt_change = vec![0u32; n];
        for i in 1..n {
            bwt_change[i] = bwt_change[i - 1] + (bwt[i] != bwt[i - 1] || bwt[i] == u32::MAX || bwt[i] > next_id) as u32;
        }
        let kmax = (self.ex.limits.max_candidates as usize) * 4;
        let mut heap: BinaryHeap<std::cmp::Reverse<(i64, usize, usize, u32)>> = BinaryHeap::new();
        let mut consider = |l: u32, lb: usize, rb: usize, heap: &mut BinaryHeap<std::cmp::Reverse<(i64, usize, usize, u32)>>| {
            if l == 0 || rb <= lb {
                return;
            }
            rep.lcp_intervals += 1;
            if bwt_change[rb] - bwt_change[lb] == 0 {
                return; // not left-maximal
            }
            let p = sa[lb] as usize;
            let l = l as usize;
            if paint_pre[p + l] - paint_pre[p] == 0 {
                return;
            }
            let rb_bytes = (bytes_pre[p + l] - bytes_pre[p]) as i64;
            let size = (rb - lb + 1) as i64;
            let est = (size - 1) * rb_bytes - 120 - 12 * size;
            if est <= 0 {
                return;
            }
            heap.push(std::cmp::Reverse((est, lb, rb, l as u32)));
            if heap.len() > kmax {
                heap.pop();
            }
        };
        let mut stack: Vec<(u32, usize)> = vec![(0, 0)];
        for i in 1..=n {
            let cur = if i < n { lcp[i] } else { 0 };
            let mut lb = i - 1;
            while cur < stack.last().unwrap().0 {
                let (l, lb0) = stack.pop().unwrap();
                consider(l, lb0, i - 1, &mut heap);
                lb = lb0;
            }
            if cur > stack.last().unwrap().0 {
                stack.push((cur, lb));
            }
        }
        let mut picked: Vec<(i64, usize, usize, u32)> = heap.into_iter().map(|r| r.0).collect();
        picked.sort_by(|a, b| b.cmp(a));
        rep.candidates_materialized = picked.len();

        // ---- materialize + confirm
        let mut cands = Vec::new();
        for (est, lb, rb, l) in picked {
            let l = l as usize;
            let mut positions: Vec<usize> = sa[lb..=rb].iter().map(|&p| p as usize).collect();
            positions.sort_unstable();
            // self-overlap removal (same sequence)
            let mut occ_pos = Vec::new();
            let mut last_end: Option<usize> = None;
            for p in positions {
                if let Some(le) = last_end {
                    if p < le && pos_seq[p].0 == pos_seq[le - 1].0 {
                        rep.rejections.self_overlap += 1;
                        continue;
                    }
                }
                occ_pos.push(p);
                last_end = Some(p + l);
            }
            if occ_pos.len() < 2 {
                continue;
            }
            cands.extend(self.confirm(mode, est, l, &occ_pos, &pos_seq, rep));
        }
        rep.candidate_classes = cands.len();
        cands
    }

    fn confirm(&self, mode: Mode, est: i64, l: usize, occ_pos: &[usize], pos_seq: &[(u32, u32)], rep: &mut ModeReport) -> Vec<Cand> {
        struct Info {
            blocks: Vec<usize>,
            canon: Vec<u8>,
            bind: Vec<u8>,
            state_sig: Vec<u32>,
            rel: Vec<(Dec, Dec)>,
            anchor: Option<(Dec, Dec)>,
            reads: u16,
        }
        let mut infos = Vec::new();
        for &p in occ_pos {
            let (si, k) = pos_seq[p];
            let sq = &self.seqs[si as usize];
            let blocks: Vec<usize> = sq.blocks[k as usize..k as usize + l].to_vec();
            let mut canon = Vec::new();
            let mut bind = Vec::new();
            let mut known = 0u16;
            let mut reads = 0u16;
            let mut rel = Vec::new();
            let mut anchor = None;
            for &bi in &blocks {
                let b = &self.blocks[bi];
                canon.extend_from_slice(self.mode_key(b, mode));
                bind.extend_from_slice(&b.bind);
                reads |= b.reads & !known;
                known |= b.writes;
                if mode == Mode::Translate {
                    if let Ok((_, Some(a))) = &b.tx {
                        match anchor {
                            None => {
                                anchor = Some(*a);
                                rel.push((Dec { m: 0, s: 0 }, Dec { m: 0, s: 0 }));
                            }
                            Some(a0) => {
                                let (x, y): ((Dec, Dec), (Dec, Dec)) = (*a, a0);
                                match (x.0.sub(y.0), x.1.sub(y.1)) {
                                    (Some(dx), Some(dy)) => rel.push((dx, dy)),
                                    _ => rel.push((Dec { m: i128::MAX, s: 0 }, Dec { m: 0, s: 0 })),
                                }
                            }
                        }
                    }
                }
            }
            let first = &self.blocks[blocks[0]];
            if first.under_clip && !self.relaxed {
                rep.rejections.under_active_clip += 1;
                continue;
            }
            let state_sig: Vec<u32> = if self.relaxed {
                vec![]
            } else {
                (0..NP).filter(|&pp| reads & bit(pp) != 0).map(|pp| first.entry[pp]).collect()
            };
            infos.push(Info { blocks, canon, bind, state_sig, rel, anchor, reads });
        }
        if infos.len() < 2 {
            return vec![];
        }
        // full token comparison against the first occurrence
        let canon0 = infos[0].canon.clone();
        let before = infos.len();
        infos.retain(|i| i.canon == canon0);
        rep.rejections.token_mismatch += (before - infos.len()) as u64;
        // partition: bindings -> entry state -> relative anchors
        let mut by_bind: BTreeMap<Vec<u8>, Vec<usize>> = BTreeMap::new();
        for (i, inf) in infos.iter().enumerate() {
            by_bind.entry(inf.bind.clone()).or_default().push(i);
        }
        let mut out = Vec::new();
        let groups_b: Vec<Vec<usize>> = by_bind.into_values().collect();
        let nb = groups_b.len();
        for gb in groups_b {
            if gb.len() < 2 {
                if nb > 1 {
                    rep.rejections.resource_binding_mismatch += gb.len() as u64;
                }
                continue;
            }
            let mut by_state: BTreeMap<Vec<u32>, Vec<usize>> = BTreeMap::new();
            for &i in &gb {
                by_state.entry(infos[i].state_sig.clone()).or_default().push(i);
            }
            let ns = by_state.len();
            if ns > 1 {
                // which params differ
                let reads = infos[gb[0]].reads;
                let params: Vec<usize> = (0..NP).filter(|&pp| reads & bit(pp) != 0).collect();
                let s0 = &infos[gb[0]].state_sig;
                for &i in &gb[1..] {
                    for (j, &pp) in params.iter().enumerate() {
                        if infos[i].state_sig[j] != s0[j] {
                            *rep.rejections.entry_state_param.entry(PNAMES[pp].into()).or_default() += 1;
                        }
                    }
                }
            }
            for gs in by_state.into_values() {
                if gs.len() < 2 {
                    if ns > 1 {
                        rep.rejections.entry_state_mismatch += gs.len() as u64;
                    }
                    continue;
                }
                let mut by_rel: BTreeMap<Vec<(i128, u32, i128, u32)>, Vec<usize>> = BTreeMap::new();
                for &i in &gs {
                    let k: Vec<(i128, u32, i128, u32)> = infos[i].rel.iter().map(|(x, y)| (x.m, x.s, y.m, y.s)).collect();
                    by_rel.entry(k).or_default().push(i);
                }
                let nr = by_rel.len();
                for gr in by_rel.into_values() {
                    if gr.len() < 2 {
                        if nr > 1 {
                            rep.rejections.anchor_mismatch += gr.len() as u64;
                        }
                        continue;
                    }
                    if let Some(c) = self.make_cand(mode, est, l, gr.iter().map(|&i| (&infos[i].blocks, infos[i].anchor)).collect(), rep) {
                        out.push(c);
                    }
                }
            }
        }
        out
    }

    fn make_cand(&self, mode: Mode, est: i64, l: usize, occ: Vec<(&Vec<usize>, Option<(Dec, Dec)>)>, rep: &mut ModeReport) -> Option<Cand> {
        // 1. keep occurrences that lie inside one stream
        let mut valid: Vec<(&Vec<usize>, Option<(Dec, Dec)>, usize, usize, u32, u32)> = Vec::new();
        for (blocks, anchor) in occ {
            let b0 = &self.blocks[blocks[0]];
            let bl = &self.blocks[*blocks.last().unwrap()];
            let ui = b0.unit as usize;
            let u = &self.ex.units[ui];
            let (s, e) = (b0.s, bl.e);
            let si = u.streams.iter().position(|st| s >= st.offset && s < st.offset + st.len.max(1));
            match si {
                Some(si) if e <= u.streams[si].offset + u.streams[si].len => valid.push((blocks, anchor, ui, si, s, e)),
                _ => rep.rejections.crosses_stream_boundary += 1,
            }
        }
        if valid.len() < 2 {
            return None;
        }
        // 2. canonical occurrence = first valid one; it becomes the form content
        let (cblocks, canchor, cui, _, cs, ce) = valid[0];
        let cu = &self.ex.units[cui];
        let form_content = cu.data[cs as usize..ce as usize].to_vec();
        let mut form_res = Vec::new();
        let mut seen = HashSet::new();
        for &bi in cblocks.iter() {
            let b = &self.blocks[bi];
            for op in &cu.ops[b.lo as usize..=b.hi as usize] {
                let cat = match op.op.as_str() {
                    "gs" => "ExtGState",
                    "CS" | "cs" => "ColorSpace",
                    "sh" => "Shading",
                    _ => continue,
                };
                if let Some(Operand::Name(nm)) = op.a.first() {
                    if let Some(bd) = lookup(cu, cat, nm) {
                        if seen.insert((cat, nm.clone())) {
                            let cost = bd.direct_pdf.clone().unwrap_or_else(|| bd.id.clone());
                            form_res.push((cat.to_string(), nm.clone(), cost));
                        }
                    }
                }
            }
        }
        let mut bbox = String::from("[-32768 -32768 32768 32768]");
        let mut bb = [f64::MAX, f64::MAX, f64::MIN, f64::MIN];
        let mut ok = true;
        for &bi in cblocks.iter() {
            let b = &self.blocks[bi];
            match b.bounds {
                Some(x) => {
                    bb[0] = bb[0].min(x[0]);
                    bb[1] = bb[1].min(x[1]);
                    bb[2] = bb[2].max(x[2]);
                    bb[3] = bb[3].max(x[3]);
                }
                None if b.paints => ok = false,
                None => {}
            }
        }
        if ok && bb[0] <= bb[2] {
            bbox = format!(
                "[{} {} {} {}]",
                (bb[0] - 50.0).floor() as i64,
                (bb[1] - 50.0).floor() as i64,
                (bb[2] + 50.0).ceil() as i64,
                (bb[3] + 50.0).ceil() as i64
            );
        }
        // 3. per-occurrence replacement data
        let mut occs = Vec::new();
        for (blocks, anchor, ui, si, s, e) in valid {
            let u = &self.ex.units[ui];
            let mut residual = Vec::new();
            for &bi in blocks.iter() {
                let b = &self.blocks[bi];
                if b.kind == Kind::Setter {
                    residual.push(b' ');
                    residual.extend_from_slice(&u.data[b.s as usize..b.e as usize]);
                }
            }
            let offset = if mode == Mode::Translate {
                match (anchor, canchor) {
                    (Some(a), Some(a0)) => {
                        let dx = a.0.sub(a0.0)?;
                        let dy = a.1.sub(a0.1)?;
                        if dx.m == 0 && dy.m == 0 {
                            None
                        } else {
                            Some((dx.to_string(), dy.to_string()))
                        }
                    }
                    _ => None,
                }
            } else {
                None
            };
            occs.push(Occ { unit: ui, stream: si, s, e, residual, offset, pages: u.pages.clone() });
        }
        Some(Cand { est, blocks: l, form_content, form_res, bbox, occs })
    }
}
// ------------------------------------------------------------------ byte balance

struct StreamState {
    unit: usize,
    stream: usize,
    repl: Vec<(u32, u32, Vec<u8>)>, // unit-data spans
    c_cur: u64,
    c_orig: u64,
}

struct Balance<'a> {
    ex: &'a Exchange,
    streams: HashMap<(usize, usize), StreamState>,
    holders_with_xobj: HashSet<String>,
    work: u64,
    evals: u64,
    accepted: usize,
    base_obj: u64,
}

fn stream_slice(u: &Unit, si: usize) -> (&[u8], u32) {
    let st = &u.streams[si];
    (&u.data[st.offset as usize..(st.offset + st.len) as usize], st.offset)
}

fn rewrite(base: &[u8], base_off: u32, repl: &[(u32, u32, Vec<u8>)]) -> Vec<u8> {
    let mut out = Vec::with_capacity(base.len());
    let mut cur = 0usize;
    for (s, e, r) in repl {
        let (s, e) = ((s - base_off) as usize, (e - base_off) as usize);
        out.extend_from_slice(&base[cur..s]);
        out.extend_from_slice(r);
        cur = e;
    }
    out.extend_from_slice(&base[cur..]);
    out
}

impl<'a> Balance<'a> {
    fn form_name(&self) -> String {
        format!("/Fx{}", self.accepted)
    }
    fn form_obj(&self) -> u64 {
        self.base_obj + 1 + self.accepted as u64
    }

    fn form_cost(&self, c: &Cand, compressed_len: u64) -> i64 {
        let mut res = String::new();
        let mut cats: BTreeMap<&str, Vec<(&str, &str)>> = BTreeMap::new();
        for (cat, n, cost) in &c.form_res {
            cats.entry(cat.as_str()).or_default().push((n.as_str(), cost.as_str()));
        }
        for (cat, v) in cats {
            res.push_str(&format!("/{}<<", cat));
            for (n, cost) in v {
                res.push_str(&format!("/{} {}", n, cost));
            }
            res.push_str(">>");
        }
        let header = format!(
            "{} 0 obj\n<</Type/XObject/Subtype/Form/BBox{}/Resources<<{}>>/Filter/FlateDecode/Length {}>>\nstream\n",
            self.form_obj(),
            c.bbox,
            res,
            compressed_len
        );
        (header.len() + "\nendstream\nendobj\n".len() + 20) as i64 + compressed_len as i64
    }

    fn replacement(&self, o: &Occ) -> Vec<u8> {
        let mut r = Vec::new();
        match &o.offset {
            Some((dx, dy)) => r.extend_from_slice(format!("q 1 0 0 1 {} {} cm {} Do Q", dx, dy, self.form_name()).as_bytes()),
            None => r.extend_from_slice(format!("{} Do", self.form_name()).as_bytes()),
        }
        r.extend_from_slice(&o.residual);
        r
    }

    fn state(&mut self, ui: usize, si: usize) -> &mut StreamState {
        let ex = self.ex;
        let work = &mut self.work;
        self.streams.entry((ui, si)).or_insert_with(|| {
            let (b, _) = stream_slice(&ex.units[ui], si);
            *work += b.len() as u64;
            let c = zip::zlib9(b);
            StreamState { unit: ui, stream: si, repl: vec![], c_cur: c, c_orig: c }
        })
    }

    /// Marginal saving of applying candidate `c` on top of the accepted set.
    /// Returns (saving, new per-stream sizes, chosen occurrence indices).
    fn evaluate(&mut self, c: &Cand) -> Option<(i64, Vec<((usize, usize), u64, Vec<(u32, u32, Vec<u8>)>)>, usize)> {
        self.evals += 1;
        let mut by_stream: BTreeMap<(usize, usize), Vec<usize>> = BTreeMap::new();
        for (i, o) in c.occs.iter().enumerate() {
            by_stream.entry((o.unit, o.stream)).or_default().push(i);
        }
        let mut chosen = 0usize;
        let mut plans = Vec::new();
        for (key, idxs) in &by_stream {
            let existing = self.state(key.0, key.1).repl.clone();
            let mut add = Vec::new();
            for &i in idxs {
                let o = &c.occs[i];
                let overlaps = existing.iter().any(|(s, e, _)| o.s < *e && *s < o.e);
                if !overlaps {
                    add.push((o.s, o.e, self.replacement(o)));
                }
            }
            if add.is_empty() {
                continue;
            }
            chosen += add.len();
            let mut merged = existing;
            merged.extend(add);
            merged.sort_by_key(|x| x.0);
            plans.push((*key, merged));
        }
        if chosen < 2 {
            return None;
        }
        let mut saving = 0i64;
        let mut out = Vec::new();
        let mut holders = HashSet::new();
        for (key, merged) in plans {
            let u = &self.ex.units[key.0];
            let (base, off) = stream_slice(u, key.1);
            let nb = rewrite(base, off, &merged);
            self.work += nb.len() as u64;
            let cn = zip::zlib9(&nb);
            let cur = self.streams[&key].c_cur;
            saving += cur as i64 - cn as i64;
            holders.insert(u.resources_holder.clone());
            out.push((key, cn, merged));
        }
        let fc = zip::zlib9(&c.form_content);
        self.work += c.form_content.len() as u64;
        saving -= self.form_cost(c, fc);
        // one /XObject entry per distinct resource dictionary
        let entry = format!("{} {} 0 R", self.form_name(), self.form_obj()).len() as i64 + 1;
        for h in &holders {
            saving -= entry;
            if !self.holders_with_xobj.contains(h) {
                saving -= "/XObject<<>>".len() as i64;
            }
        }
        Some((saving, out, holders.len()))
    }
}

pub struct AnalysisOut {
    pub content: ContentReport,
    pub shared: SharedReport,
    pub exclusions: BTreeMap<String, Tally>,
    pub unit_exclusions: BTreeMap<String, Tally>,
    pub exact: ModeReport,
    pub translate: ModeReport,
    pub notes: Vec<String>,
}

#[derive(Default, Serialize)]
pub struct ContentReport {
    pub units: usize,
    pub page_units: usize,
    pub form_units: usize,
    pub analyzed_units: usize,
    pub streams: usize,
    pub stored_bytes: u64,
    pub decoded_bytes: u64,
    pub zlib9_bytes: u64,
    pub ld12_bytes: u64,
    pub tokens_ops: u64,
    pub blocks: usize,
    pub sequences: usize,
    pub excluded_zlib9_bytes: u64,
}

#[derive(Default, Serialize)]
pub struct SharedReport {
    /// Content streams/forms used more than once (page tuples shared by
    /// several pages, Form XObjects invoked several times): stored once.
    pub shared_units: usize,
    pub shared_units_zlib9_bytes: u64,
    /// What sharing already saves vs. one copy per use (zlib9 × (uses-1)).
    pub saved_by_existing_sharing_zlib9: u64,
    pub form_do_invocations: u64,
    /// Separate stream objects with identical decoded data and bindings —
    /// merged by Smart's content-hash dedup, counted once, not analyzed twice.
    pub identical_duplicate_units: usize,
    pub identical_duplicate_zlib9_bytes: u64,
}

pub fn analyze(ex: &Exchange, relaxed: bool) -> AnalysisOut {
    let mut m = Model {
        ex,
        blocks: vec![],
        seqs: vec![],
        interner: Interner { map: HashMap::new() },
        taints: BTreeMap::new(),
        unit_exclusions: BTreeMap::new(),
        limit_notes: vec![],
        do_uses: HashMap::new(),
        init_clip: 0,
        relaxed,
        use_weight: HashMap::new(),
    };
    for u in &ex.units {
        let w = if u.kind == "page" { u.pages.len() as u32 } else { 1 };
        let key = u.duplicate_of.clone().unwrap_or_else(|| u.uid.clone());
        *m.use_weight.entry(key).or_default() += w;
    }
    let mut content = ContentReport::default();
    let mut shared = SharedReport::default();
    let mut unit_z9: Vec<u64> = Vec::new();
    for u in &ex.units {
        content.units += 1;
        if u.kind == "page" {
            content.page_units += 1;
        } else {
            content.form_units += 1;
        }
        let mut z9 = 0;
        for (si, st) in u.streams.iter().enumerate() {
            let (b, _) = stream_slice(u, si);
            let c9 = zip::zlib9(b);
            z9 += c9;
            if u.duplicate_of.is_none() {
                content.streams += 1;
                content.stored_bytes += st.stored_bytes;
                content.decoded_bytes += b.len() as u64;
                content.zlib9_bytes += c9;
                content.ld12_bytes += zip::ld12(b);
            }
        }
        unit_z9.push(z9);
        if u.duplicate_of.is_some() {
            shared.identical_duplicate_units += 1;
            shared.identical_duplicate_zlib9_bytes += z9;
        }
        content.tokens_ops += u.ops.len() as u64;
    }
    for ui in 0..ex.units.len() {
        let u = &ex.units[ui];
        if u.duplicate_of.is_some() {
            continue;
        }
        let group_excl = if u.transparency_group && !relaxed { Some("transparency_group_form".to_string()) } else { None };
        if let Some(r) = u.excluded.as_ref().or(group_excl.as_ref()) {
            let r = if r.starts_with("tokenize:") { r.split(':').take(2).collect::<Vec<_>>().join(":") } else { r.clone() };
            let t = m.unit_exclusions.entry(r).or_default();
            t.blocks += 1;
            t.bytes += unit_z9[ui];
            content.excluded_zlib9_bytes += unit_z9[ui];
            continue;
        }
        if m.blocks.len() as u64 > ex.limits.max_blocks {
            let t = m.unit_exclusions.entry("block_limit".into()).or_default();
            t.blocks += 1;
            t.bytes += unit_z9[ui];
            content.excluded_zlib9_bytes += unit_z9[ui];
            if !m.limit_notes.contains(&"block_limit".to_string()) {
                m.limit_notes.push("block_limit".into());
            }
            continue;
        }
        let nb = m.blocks.len();
        let ns = m.seqs.len();
        if let Err(r) = m.build_unit(ui) {
            m.blocks.truncate(nb);
            m.seqs.truncate(ns);
            let t = m.unit_exclusions.entry(r).or_default();
            t.blocks += 1;
            t.bytes += unit_z9[ui];
            content.excluded_zlib9_bytes += unit_z9[ui];
            continue;
        }
        content.analyzed_units += 1;
    }
    content.blocks = m.blocks.len();
    content.sequences = m.seqs.len();
    // existing sharing
    for (ui, u) in ex.units.iter().enumerate() {
        if u.duplicate_of.is_some() {
            continue;
        }
        let uses = if u.kind == "page" {
            u.pages.len() as u64
        } else {
            let d = *m.do_uses.get(&u.object).unwrap_or(&0) as u64;
            shared.form_do_invocations += d;
            d
        };
        if uses > 1 {
            shared.shared_units += 1;
            shared.shared_units_zlib9_bytes += unit_z9[ui];
            shared.saved_by_existing_sharing_zlib9 += unit_z9[ui] * (uses - 1);
        }
    }

    let exact = run_mode(&m, Mode::Exact);
    let translate = run_mode(&m, Mode::Translate);
    let mut notes = m.limit_notes.clone();
    notes.extend(ex.notes.iter().cloned());
    AnalysisOut { content, shared, exclusions: m.taints, unit_exclusions: m.unit_exclusions, exact, translate, notes }
}

fn run_mode(m: &Model, mode: Mode) -> ModeReport {
    let mut rep = ModeReport::default();
    let cands = m.find_candidates(mode, &mut rep);
    if cands.is_empty() {
        return rep;
    }
    let ex = m.ex;
    let budget = ex.limits.max_deflate_work_bytes;

    // ---- theoretical potential: disjoint occurrences by estimate, every
    // occurrence but the first replaced by nothing (free references).
    {
        let mut order: Vec<usize> = (0..cands.len()).collect();
        order.sort_by_key(|&i| std::cmp::Reverse(cands[i].est));
        let mut taken: HashMap<(usize, usize), Vec<(u32, u32, Vec<u8>)>> = HashMap::new();
        let mut kept_first: Vec<(usize, usize, u32, u32)> = Vec::new();
        for i in order {
            let c = &cands[i];
            let free: Vec<&Occ> = c
                .occs
                .iter()
                .filter(|o| {
                    let t = taken.get(&(o.unit, o.stream));
                    let k = kept_first.iter().any(|f| f.0 == o.unit && f.1 == o.stream && o.s < f.3 && f.2 < o.e);
                    !k && t.map(|v| !v.iter().any(|(s, e, _)| o.s < *e && *s < o.e)).unwrap_or(true)
                })
                .collect();
            if free.len() < 2 {
                continue;
            }
            kept_first.push((free[0].unit, free[0].stream, free[0].s, free[0].e));
            for o in &free[1..] {
                taken.entry((o.unit, o.stream)).or_default().push((o.s, o.e, Vec::new()));
            }
        }
        let mut pot = 0i64;
        for ((ui, si), mut v) in taken {
            v.sort_by_key(|x| x.0);
            let (b, off) = stream_slice(&ex.units[ui], si);
            pot += zip::zlib9(b) as i64 - zip::zlib9(&rewrite(b, off, &v)) as i64;
        }
        rep.theoretical_potential_zlib9 = pot;
    }

    // ---- lazy greedy on real recompression
    let mut bal = Balance {
        ex,
        streams: HashMap::new(),
        holders_with_xobj: ex.units.iter().filter(|u| u.has_xobject_dict).map(|u| u.resources_holder.clone()).collect(),
        work: 0,
        evals: 0,
        accepted: 0,
        base_obj: ex.document.max_object_id,
    };
    let mut version = 0u64;
    let mut heap: BinaryHeap<(i64, u64, usize)> = BinaryHeap::new();
    for (i, c) in cands.iter().enumerate() {
        if bal.work > budget {
            rep.limit_hit = Some("deflate_work_budget".into());
            break;
        }
        if let Some((v, _, _)) = bal.evaluate(c) {
            if v > 0 {
                heap.push((v, version, i));
            }
        }
    }
    let mut accepted_info: Vec<(usize, i64, usize)> = Vec::new();
    while let Some((v, ver, i)) = heap.pop() {
        if bal.work > budget {
            rep.limit_hit = Some("deflate_work_budget".into());
            break;
        }
        let c = &cands[i];
        let fresh = ver == version;
        let res = if fresh { bal.evaluate(c) } else { bal.evaluate(c) };
        let Some((v2, plans, _)) = res else { continue };
        if v2 <= 0 {
            continue;
        }
        let next = heap.peek().map(|x| x.0).unwrap_or(i64::MIN);
        if v2 >= next || fresh {
            // accept
            let holders: HashSet<String> = plans.iter().map(|(k, _, _)| ex.units[k.0].resources_holder.clone()).collect();
            let mut nocc = 0;
            for (key, cn, merged) in plans {
                let st = bal.streams.get_mut(&key).unwrap();
                nocc += merged.len() - st.repl.len();
                st.repl = merged;
                st.c_cur = cn;
            }
            bal.holders_with_xobj.extend(holders);
            accepted_info.push((i, v2, nocc));
            bal.accepted += 1;
            version += 1;
            rep.gross_stream_saving_zlib9 += 0; // filled below
            rep.net_saving_zlib9 += v2;
            let _ = v;
        } else {
            heap.push((v2, version, i));
        }
    }
    rep.accepted = bal.accepted;
    rep.evaluations = bal.evals;
    rep.deflate_work_bytes = bal.work;

    // ---- final accounting (zlib9 and libdeflate 12)
    let mut gross9 = 0i64;
    let mut gross12 = 0i64;
    let mut affected = 0;
    for st in bal.streams.values() {
        if st.repl.is_empty() {
            continue;
        }
        affected += 1;
        gross9 += st.c_orig as i64 - st.c_cur as i64;
        let u = &ex.units[st.unit];
        let (b, off) = stream_slice(u, st.stream);
        gross12 += zip::ld12(b) as i64 - zip::ld12(&rewrite(b, off, &st.repl)) as i64;
    }
    rep.affected_streams = affected;
    rep.gross_stream_saving_zlib9 = gross9;
    let mut form9 = 0i64;
    let mut form12 = 0i64;
    for (k, (i, _, _)) in accepted_info.iter().enumerate() {
        let c = &cands[*i];
        let mut tmp = Balance { ex, streams: HashMap::new(), holders_with_xobj: HashSet::new(), work: 0, evals: 0, accepted: k, base_obj: bal.base_obj };
        form9 += tmp.form_cost(c, zip::zlib9(&c.form_content));
        form12 += tmp.form_cost(c, zip::ld12(&c.form_content));
        tmp.accepted = 0;
    }
    rep.form_cost_zlib9 = form9;
    rep.resource_cost = gross9 - form9 - rep.net_saving_zlib9;
    rep.net_saving_ld12 = gross12 - form12 - rep.resource_cost;

    for (i, v2, nocc) in accepted_info.iter().take(40) {
        let c = &cands[*i];
        let mut pages: Vec<u32> = c.occs.iter().flat_map(|o| o.pages.iter().cloned()).collect();
        pages.sort_unstable();
        pages.dedup();
        let units: HashSet<usize> = c.occs.iter().map(|o| o.unit).collect();
        rep.hits.push(Hit {
            occurrences: *nocc,
            units: units.len(),
            pages: pages.into_iter().take(30).collect(),
            blocks: c.blocks,
            form_content_bytes: c.form_content.len(),
            marginal_saving_zlib9: *v2,
            sample: String::from_utf8_lossy(&c.form_content[..c.form_content.len().min(160)]).into_owned(),
            locations: c.occs.iter().take(8).map(|o| (ex.units[o.unit].uid.clone(), o.s, o.e)).collect(),
            offsets_sample: c.occs.iter().filter_map(|o| o.offset.clone()).take(5).collect(),
        });
    }
    rep
}
