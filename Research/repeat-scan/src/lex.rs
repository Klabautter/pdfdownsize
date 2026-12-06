//! Strict content-stream tokenizer. Anything outside the PDF content-stream
//! grammar is an error (the whole unit is then excluded) instead of being
//! repaired heuristically. Inline image data is the one place where the
//! grammar itself is ambiguous; those ops are kept opaque and flagged.

use crate::exchange::{Op, Operand};

#[inline]
pub fn is_ws(b: u8) -> bool {
    matches!(b, 0 | 9 | 10 | 12 | 13 | 32)
}
#[inline]
pub fn is_delim(b: u8) -> bool {
    matches!(b, b'(' | b')' | b'<' | b'>' | b'[' | b']' | b'{' | b'}' | b'/' | b'%')
}
#[inline]
fn is_regular(b: u8) -> bool {
    !is_ws(b) && !is_delim(b)
}

/// Exact normalization of a PDF number lexeme. Returns None if it is not a
/// valid PDF number.
pub fn normalize_number(t: &[u8]) -> Option<String> {
    let mut i = 0;
    let mut neg = false;
    if i < t.len() && (t[i] == b'+' || t[i] == b'-') {
        neg = t[i] == b'-';
        i += 1;
    }
    let int_start = i;
    while i < t.len() && t[i].is_ascii_digit() {
        i += 1;
    }
    let int_part = &t[int_start..i];
    let mut frac_part: &[u8] = &[];
    if i < t.len() && t[i] == b'.' {
        i += 1;
        let fs = i;
        while i < t.len() && t[i].is_ascii_digit() {
            i += 1;
        }
        frac_part = &t[fs..i];
    }
    if i != t.len() || (int_part.is_empty() && frac_part.is_empty()) {
        return None;
    }
    let ip: &[u8] = {
        let mut k = 0;
        while k < int_part.len() && int_part[k] == b'0' {
            k += 1;
        }
        &int_part[k..]
    };
    let fp: &[u8] = {
        let mut k = frac_part.len();
        while k > 0 && frac_part[k - 1] == b'0' {
            k -= 1;
        }
        &frac_part[..k]
    };
    let mut out = String::new();
    if ip.is_empty() && fp.is_empty() {
        return Some("0".into());
    }
    if neg {
        out.push('-');
    }
    if ip.is_empty() {
        out.push('0');
    } else {
        out.push_str(std::str::from_utf8(ip).ok()?);
    }
    if !fp.is_empty() {
        out.push('.');
        out.push_str(std::str::from_utf8(fp).ok()?);
    }
    Some(out)
}

fn hexval(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

fn to_hex(v: &[u8]) -> String {
    let mut s = String::with_capacity(v.len() * 2);
    for b in v {
        s.push_str(&format!("{:02x}", b));
    }
    s
}

/// Canonical name: bytes 0x21..0x7E except '#' and delimiters verbatim,
/// everything else as #xx.
pub fn canonical_name(raw: &[u8]) -> String {
    let mut s = String::new();
    for &b in raw {
        if b > 0x20 && b < 0x7f && b != b'#' && !is_delim(b) {
            s.push(b as char);
        } else {
            s.push_str(&format!("#{:02x}", b));
        }
    }
    s
}

enum Frame {
    Arr(Vec<Operand>),
    Dict(Vec<Operand>),
}

pub struct Lexer<'a> {
    d: &'a [u8],
    i: usize,
    pub tokens: u64,
    max_tokens: u64,
}

impl<'a> Lexer<'a> {
    pub fn new(d: &'a [u8], max_tokens: u64) -> Self {
        Lexer { d, i: 0, tokens: 0, max_tokens }
    }

    fn skip_ws(&mut self) {
        while self.i < self.d.len() {
            let b = self.d[self.i];
            if is_ws(b) {
                self.i += 1;
            } else if b == b'%' {
                while self.i < self.d.len() && self.d[self.i] != b'\n' && self.d[self.i] != b'\r' {
                    self.i += 1;
                }
            } else {
                break;
            }
        }
    }

    fn literal_string(&mut self) -> Result<Vec<u8>, String> {
        // at '('
        self.i += 1;
        let mut depth = 1;
        let mut out = Vec::new();
        while self.i < self.d.len() {
            let b = self.d[self.i];
            self.i += 1;
            match b {
                b'(' => {
                    depth += 1;
                    out.push(b);
                }
                b')' => {
                    depth -= 1;
                    if depth == 0 {
                        return Ok(out);
                    }
                    out.push(b);
                }
                b'\\' => {
                    if self.i >= self.d.len() {
                        break;
                    }
                    let c = self.d[self.i];
                    self.i += 1;
                    match c {
                        b'n' => out.push(b'\n'),
                        b'r' => out.push(b'\r'),
                        b't' => out.push(b'\t'),
                        b'b' => out.push(8),
                        b'f' => out.push(12),
                        b'(' | b')' | b'\\' => out.push(c),
                        b'\r' => {
                            if self.i < self.d.len() && self.d[self.i] == b'\n' {
                                self.i += 1;
                            }
                        }
                        b'\n' => {}
                        b'0'..=b'7' => {
                            let mut v = (c - b'0') as u32;
                            for _ in 0..2 {
                                if self.i < self.d.len() && (b'0'..=b'7').contains(&self.d[self.i]) {
                                    v = v * 8 + (self.d[self.i] - b'0') as u32;
                                    self.i += 1;
                                } else {
                                    break;
                                }
                            }
                            out.push((v & 0xff) as u8);
                        }
                        _ => out.push(c),
                    }
                }
                b'\r' => {
                    // EOL normalization inside literal strings
                    if self.i < self.d.len() && self.d[self.i] == b'\n' {
                        self.i += 1;
                    }
                    out.push(b'\n');
                }
                _ => out.push(b),
            }
        }
        Err("unterminated_string".into())
    }

    fn hex_string(&mut self) -> Result<Vec<u8>, String> {
        self.i += 1;
        let mut nib: Vec<u8> = Vec::new();
        while self.i < self.d.len() {
            let b = self.d[self.i];
            self.i += 1;
            if b == b'>' {
                if nib.len() % 2 == 1 {
                    nib.push(0);
                }
                return Ok(nib.chunks(2).map(|c| c[0] * 16 + c[1]).collect());
            }
            if is_ws(b) {
                continue;
            }
            match hexval(b) {
                Some(v) => nib.push(v),
                None => return Err("bad_hex_string".into()),
            }
        }
        Err("unterminated_hex_string".into())
    }

    fn name(&mut self) -> Result<String, String> {
        self.i += 1;
        let mut raw = Vec::new();
        while self.i < self.d.len() && is_regular(self.d[self.i]) {
            let b = self.d[self.i];
            if b == b'#' {
                let h = self.d.get(self.i + 1).and_then(|&x| hexval(x));
                let l = self.d.get(self.i + 2).and_then(|&x| hexval(x));
                match (h, l) {
                    (Some(h), Some(l)) => {
                        raw.push(h * 16 + l);
                        self.i += 3;
                        continue;
                    }
                    _ => return Err("bad_name_escape".into()),
                }
            }
            raw.push(b);
            self.i += 1;
        }
        Ok(canonical_name(&raw))
    }

    fn word(&mut self) -> &'a [u8] {
        let s = self.i;
        while self.i < self.d.len() && is_regular(self.d[self.i]) {
            self.i += 1;
        }
        &self.d[s..self.i]
    }

    fn count(&mut self) -> Result<(), String> {
        self.tokens += 1;
        if self.tokens > self.max_tokens {
            return Err("token_limit".into());
        }
        Ok(())
    }

    /// Tokenizes the whole buffer into ops.
    pub fn run(&mut self) -> Result<Vec<Op>, String> {
        let mut ops = Vec::new();
        let mut stack: Vec<Operand> = Vec::new();
        let mut frames: Vec<Frame> = Vec::new();
        let mut first_start: Option<usize> = None;
        loop {
            self.skip_ws();
            if self.i >= self.d.len() {
                break;
            }
            let start = self.i;
            let b = self.d[self.i];
            let operand: Option<Operand> = match b {
                b'(' => Some(Operand::Str(to_hex(&self.literal_string()?))),
                b'<' => {
                    if self.d.get(self.i + 1) == Some(&b'<') {
                        self.i += 2;
                        frames.push(Frame::Dict(Vec::new()));
                        if first_start.is_none() && stack.is_empty() {
                            first_start = Some(start);
                        }
                        self.count()?;
                        continue;
                    }
                    Some(Operand::Str(to_hex(&self.hex_string()?)))
                }
                b'>' => {
                    if self.d.get(self.i + 1) == Some(&b'>') {
                        self.i += 2;
                        match frames.pop() {
                            Some(Frame::Dict(items)) => {
                                if items.len() % 2 != 0 {
                                    return Err("dict_odd_items".into());
                                }
                                let mut kv = Vec::new();
                                for pair in items.chunks(2) {
                                    match &pair[0] {
                                        Operand::Name(k) => kv.push((k.clone(), pair[1].clone())),
                                        _ => return Err("dict_key_not_name".into()),
                                    }
                                }
                                Some(Operand::Dict(kv))
                            }
                            _ => return Err("unbalanced_dict".into()),
                        }
                    } else {
                        return Err("stray_gt".into());
                    }
                }
                b'[' => {
                    self.i += 1;
                    if first_start.is_none() && stack.is_empty() {
                        first_start = Some(start);
                    }
                    frames.push(Frame::Arr(Vec::new()));
                    self.count()?;
                    continue;
                }
                b']' => {
                    self.i += 1;
                    match frames.pop() {
                        Some(Frame::Arr(items)) => Some(Operand::Arr(items)),
                        _ => return Err("unbalanced_array".into()),
                    }
                }
                b'{' | b'}' => return Err("brace_in_content".into()),
                b')' => return Err("stray_paren".into()),
                b'/' => Some(Operand::Name(self.name()?)),
                _ => {
                    let w = self.word();
                    if w.is_empty() {
                        return Err("empty_token".into());
                    }
                    let c0 = w[0];
                    if c0.is_ascii_digit() || c0 == b'+' || c0 == b'-' || c0 == b'.' {
                        match normalize_number(w) {
                            Some(n) => Some(Operand::N(n)),
                            None => return Err(format!("bad_number")),
                        }
                    } else if w == b"true" {
                        Some(Operand::Bool(true))
                    } else if w == b"false" {
                        Some(Operand::Bool(false))
                    } else if w == b"null" {
                        Some(Operand::Null)
                    } else {
                        // operator
                        self.count()?;
                        if !frames.is_empty() {
                            return Err("operator_inside_array_or_dict".into());
                        }
                        let s = first_start.unwrap_or(start) as u32;
                        let name = String::from_utf8_lossy(w).into_owned();
                        if name == "BI" {
                            let op = self.inline_image(s)?;
                            ops.push(op);
                            stack.clear();
                            first_start = None;
                            continue;
                        }
                        let args = std::mem::take(&mut stack);
                        let x = check_operator(&name, &args);
                        ops.push(Op { op: name, a: args, s, e: self.i as u32, x });
                        first_start = None;
                        continue;
                    }
                }
            };
            self.count()?;
            let operand = operand.unwrap();
            if let Some(f) = frames.last_mut() {
                match f {
                    Frame::Arr(v) | Frame::Dict(v) => v.push(operand),
                }
            } else {
                if stack.is_empty() && first_start.is_none() {
                    first_start = Some(start);
                }
                stack.push(operand);
            }
        }
        if !frames.is_empty() {
            return Err("unterminated_array_or_dict".into());
        }
        if !stack.is_empty() {
            return Err("trailing_operands".into());
        }
        Ok(ops)
    }

    /// BI <key value>* ID <data> EI. The data end is found by the first
    /// "EI" preceded by whitespace and followed by whitespace/delimiter/EOF.
    /// The op stays opaque (x = "inline_image").
    fn inline_image(&mut self, s: u32) -> Result<Op, String> {
        loop {
            self.skip_ws();
            if self.i >= self.d.len() {
                return Err("unterminated_inline_image".into());
            }
            let b = self.d[self.i];
            match b {
                b'/' => {
                    self.name()?;
                }
                b'(' => {
                    self.literal_string()?;
                }
                b'<' => {
                    if self.d.get(self.i + 1) == Some(&b'<') {
                        return Err("dict_in_inline_image_header".into());
                    }
                    self.hex_string()?;
                }
                b'[' | b']' => {
                    self.i += 1;
                }
                _ => {
                    let w = self.word();
                    if w.is_empty() {
                        return Err("bad_inline_image_header".into());
                    }
                    if w == b"ID" {
                        break;
                    }
                }
            }
            self.count()?;
        }
        // single whitespace after ID
        if self.i < self.d.len() && is_ws(self.d[self.i]) {
            self.i += 1;
        }
        let mut j = self.i;
        while j + 1 < self.d.len() {
            if self.d[j] == b'E'
                && self.d[j + 1] == b'I'
                && j > 0
                && is_ws(self.d[j - 1])
                && (j + 2 == self.d.len() || is_ws(self.d[j + 2]) || is_delim(self.d[j + 2]))
            {
                self.i = j + 2;
                return Ok(Op { op: "BI".into(), a: vec![], s, e: self.i as u32, x: Some("inline_image".into()) });
            }
            j += 1;
        }
        Err("inline_image_without_EI".into())
    }
}

fn is_num(o: &Operand) -> bool {
    matches!(o, Operand::N(_))
}
fn is_name(o: &Operand) -> bool {
    matches!(o, Operand::Name(_))
}

/// Validates the operand signature of known operators. Unknown operators
/// and signature mismatches are flagged (the op then taints its block).
pub fn check_operator(op: &str, a: &[Operand]) -> Option<String> {
    let nums = |n: usize| a.len() == n && a.iter().all(is_num);
    let ok = match op {
        "m" | "l" => nums(2),
        "c" => nums(6),
        "v" | "y" | "re" => nums(4),
        "h" | "S" | "s" | "f" | "F" | "f*" | "B" | "B*" | "b" | "b*" | "n" | "W" | "W*" | "q" | "Q" | "BT"
        | "ET" | "EMC" | "BX" | "EX" | "T*" => a.is_empty(),
        "cm" => nums(6),
        "w" | "M" | "i" | "J" | "j" | "G" | "g" | "Tc" | "Tw" | "Tz" | "TL" | "Ts" | "Tr" => nums(1),
        "d" => a.len() == 2 && matches!(a[0], Operand::Arr(ref v) if v.iter().all(is_num)) && is_num(&a[1]),
        "ri" | "gs" | "CS" | "cs" | "sh" | "Do" | "BMC" | "MP" => a.len() == 1 && is_name(&a[0]),
        "BDC" | "DP" => a.len() == 2 && is_name(&a[0]) && (is_name(&a[1]) || matches!(a[1], Operand::Dict(_))),
        "RG" | "rg" => nums(3),
        "K" | "k" => nums(4),
        "SC" | "sc" => !a.is_empty() && a.iter().all(is_num),
        "SCN" | "scn" => {
            !a.is_empty()
                && a[..a.len() - 1].iter().all(is_num)
                && (is_num(&a[a.len() - 1]) || is_name(&a[a.len() - 1]))
        }
        "Td" | "TD" => nums(2),
        "Tm" => nums(6),
        "Tf" => a.len() == 2 && is_name(&a[0]) && is_num(&a[1]),
        "Tj" | "'" => a.len() == 1 && matches!(a[0], Operand::Str(_)),
        "\"" => a.len() == 3 && is_num(&a[0]) && is_num(&a[1]) && matches!(a[2], Operand::Str(_)),
        "TJ" => a.len() == 1 && matches!(a[0], Operand::Arr(_)),
        "d0" => nums(2),
        "d1" => nums(6),
        "ID" | "EI" => false,
        _ => return Some("unknown_operator".into()),
    };
    if ok {
        None
    } else {
        Some(format!("operand_mismatch:{}", op))
    }
}
