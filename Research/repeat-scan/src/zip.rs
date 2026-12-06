//! Compressed-size oracles. `zlib9` uses the system zlib through flate2
//! (the product writes content streams through qpdf's Pl_Flate with
//! compression level 9, CompressionExecutor.swift). `ld12` is libdeflate
//! level 12 (zlib wrapper), the strongest variant considered in Paket B.

use std::io::Write;

pub fn zlib9(data: &[u8]) -> u64 {
    let mut e = flate2::write::ZlibEncoder::new(Vec::with_capacity(data.len() / 3 + 64), flate2::Compression::new(9));
    e.write_all(data).expect("zlib");
    e.finish().expect("zlib").len() as u64
}

pub fn ld12(data: &[u8]) -> u64 {
    let mut c = libdeflater::Compressor::new(libdeflater::CompressionLvl::new(12).unwrap());
    let mut out = vec![0u8; c.zlib_compress_bound(data.len())];
    c.zlib_compress(data, &mut out).expect("libdeflate") as u64
}
