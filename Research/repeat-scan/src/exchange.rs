//! Versioned exchange format ("pdfdownsize-repeat-exchange", version 1).
//! See FORMAT.md. The analysis consumes only this structure, so a dump
//! written with `repeat-scan export` reproduces `repeat-scan scan` exactly.

use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

pub const FORMAT_NAME: &str = "pdfdownsize-repeat-exchange";
pub const FORMAT_VERSION: u32 = 1;

/// Typed operand. Numbers are kept as exact normalized decimal strings
/// (no float conversion, no rounding): "1.50" -> "1.5", ".5" -> "0.5",
/// "-0" -> "0". Names are stored without the leading slash, with `#xx`
/// escapes for bytes outside 0x21..0x7E (canonical form). Strings are the
/// decoded bytes as lowercase hex (literal and hex syntax compare equal).
#[derive(Serialize, Deserialize, Clone, Debug, PartialEq, Eq, Hash)]
#[serde(rename_all = "lowercase")]
pub enum Operand {
    N(String),
    Name(String),
    Str(String),
    Arr(Vec<Operand>),
    Dict(Vec<(String, Operand)>),
    Bool(bool),
    Null,
}

/// One content-stream operator with its operands, in stream order.
/// `s`/`e` are byte offsets (start of first operand / end of operator,
/// exclusive) into the unit's concatenated decoded data.
#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Op {
    pub op: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub a: Vec<Operand>,
    pub s: u32,
    pub e: u32,
    /// Set when the operator is not fully understood: "inline_image",
    /// "unknown_operator", "operand_mismatch:<op>".
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub x: Option<String>,
}

/// A resource binding as resolved through the unit's /Resources.
#[derive(Serialize, Deserialize, Clone, Debug, Default)]
pub struct Binding {
    /// Identity used for comparisons: "N G R" for an indirect object,
    /// "direct:<sha256-prefix>" for a direct object.
    pub id: String,
    /// PDF serialization of a direct object (form /Resources cost); None for refs.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub direct_pdf: Option<String>,
    /// ExtGState with /SMask other than /None.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub smask: bool,
    /// ColorSpace that is (or is based on) /Pattern.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub pattern: bool,
    /// XObject /Subtype ("Form", "Image", ...).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub subtype: Option<String>,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct StreamRef {
    /// Unique object id "N G R".
    pub obj: String,
    /// Offset and decoded length inside the unit data.
    pub offset: u32,
    pub len: u32,
    /// Raw stored length in the input file (/Length).
    pub stored_bytes: u64,
    pub sha256: String,
}

/// A content unit: the concatenated /Contents of a page (unique tuple of
/// stream objects) or one Form XObject.
#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Unit {
    /// "page:<obj>" (first page object using the tuple) or "form:<obj>".
    pub uid: String,
    pub kind: String,
    pub object: String,
    /// 1-based page numbers using this unit (directly for pages, via the
    /// resource tree for forms).
    pub pages: Vec<u32>,
    pub streams: Vec<StreamRef>,
    /// Identity of the resource dictionary holder ("N G R" or "direct@<obj>").
    pub resources_holder: String,
    pub has_xobject_dict: bool,
    /// category ("ExtGState", "ColorSpace", ...) -> name (canonical, no slash) -> binding
    pub resources: BTreeMap<String, BTreeMap<String, Binding>>,
    /// Unit-level exclusion reason (unit is counted in bytes but not analyzed).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub excluded: Option<String>,
    /// Content of this unit duplicates the data of `duplicate_of` (identical
    /// decoded bytes and bindings) — already merged by Smart's content-hash dedup.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub duplicate_of: Option<String>,
    /// Form XObject with /Group (transparency group). Not analyzed in the
    /// round-1 (strict) rules; analyzed inside in the relaxed sensitivity run.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub transparency_group: bool,
    #[serde(with = "b64")]
    pub data: Vec<u8>,
    #[serde(default)]
    pub ops: Vec<Op>,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Document {
    /// sha256 of the input file.
    pub id: String,
    pub path: String,
    pub bytes: u64,
    pub pages: u32,
    pub max_object_id: u64,
    pub qpdf_version: String,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Limits {
    pub max_input_bytes: u64,
    pub max_stream_stored_bytes: u64,
    pub max_content_decoded_bytes: u64,
    pub max_tokens: u64,
    pub max_group_depth: u32,
    pub max_blocks: u64,
    pub max_candidates: u32,
    pub max_deflate_work_bytes: u64,
}

impl Default for Limits {
    fn default() -> Self {
        Limits {
            max_input_bytes: 1 << 30,
            max_stream_stored_bytes: 32 << 20,
            max_content_decoded_bytes: 256 << 20,
            max_tokens: 6_000_000,
            max_group_depth: 64,
            max_blocks: 3_000_000,
            max_candidates: 64,
            max_deflate_work_bytes: 1 << 30,
        }
    }
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Exchange {
    pub format: String,
    pub version: u32,
    pub document: Document,
    pub limits: Limits,
    pub units: Vec<Unit>,
    /// Document-level exclusions / limit hits during export.
    #[serde(default)]
    pub notes: Vec<String>,
}

mod b64 {
    use base64::Engine;
    use serde::{Deserialize, Deserializer, Serializer};
    pub fn serialize<S: Serializer>(v: &[u8], s: S) -> Result<S::Ok, S::Error> {
        s.serialize_str(&base64::engine::general_purpose::STANDARD.encode(v))
    }
    pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<Vec<u8>, D::Error> {
        let s = String::deserialize(d)?;
        base64::engine::general_purpose::STANDARD
            .decode(s.as_bytes())
            .map_err(serde::de::Error::custom)
    }
}
