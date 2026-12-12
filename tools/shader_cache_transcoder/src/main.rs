use std::collections::{BTreeMap, HashMap, HashSet};
use std::fmt::Write as _;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::Instant;

use victory_shader::emit::{
    self, validator::Validator, HostShader, SLOT_FAULTS, SLOT_MEMORY, SLOT_STRIDES,
    SLOT_DYNAMIC_TLAS, SLOT_RT_GEOMETRY_BASE, SLOT_RT_GEOMETRY_MAX, SLOT_TABLE_STRIDES,
    SLOT_TLAS_BASE, SLOT_TLAS_MAX, SLOT_VIEW_ADDRESSES, StaticSampler, USER_RT_GEOMETRY_HEAP_BASE,
    TABLE_ACCESS_BUFFER_SRV, TABLE_ACCESS_BUFFER_UAV, TABLE_ACCESS_CBV, TABLE_ACCESS_CLASSIFIED,
    TABLE_ACCESS_DYNAMIC_SPAN, TABLE_ACCESS_KIND_MASK, TABLE_ACCESS_TEXTURE_SRV,
    TABLE_ACCESS_TEXTURE_UAV, TableSpanMap, UAV_WRITE_BUFFER, UAV_WRITE_TEXTURE, USER_BVH_EMPTY,
};
use victory_shader::{Container, HwStage, RootType, ShaderError};
#[cfg(test)]
use victory_shader::{NativeProgram, ResourceType, resource::Source};

mod pack;

const PCSH_MAGIC: &[u8; 4] = b"PCSH";
const PCSH_RECORD_VERSION: u32 = 2;
const PCSH_HALF_VIEWS_RECORD_VERSION: u32 = 3;
const PCSH_HWRT_RECORD_VERSION: u32 = 4;
const SGD5_MARKER: [u8; 4] = 0x000D_DCE7_u32.to_le_bytes();
const MAX_UNPACKED: usize = 64 << 20;

// SFI0 D3D12 feature bits (d3d12shader.h).
const SFI0_WAVE_OPS: u64 = 0x0000_4000;
const SFI0_RESOURCE_DESCRIPTOR_HEAP_INDEXING: u64 = 0x0200_0000;
const SFI0_SAMPLER_DESCRIPTOR_HEAP_INDEXING: u64 = 0x0400_0000;

// PCSH feature_mask bits.
const FEAT_SLOT_STRIDES: u32 = 1 << 0;
const FEAT_SLOT_TABLE_STRIDES: u32 = 1 << 1;
const FEAT_SLOT_MEMORY: u32 = 1 << 2;
const FEAT_SPECIAL_USER_DATA: u32 = 1 << 3;
const FEAT_ROOT_INDEXED_VIEWS: u32 = 1 << 4;
const FEAT_DIRECT_HEAP: u32 = 1 << 5;
const FEAT_STATIC_SAMPLERS: u32 = 1 << 6;
const FEAT_ROOT_DESCRIPTORS: u32 = 1 << 7;
const FEAT_WAVE_OPS: u32 = 1 << 8;
const FEAT_HALF_VIEWS: u32 = 1 << 9;
const FEAT_BVH_EMPTY_BRANCH: u32 = 1 << 10;
const FEAT_PRECISE_DIRECT_HEAP_CLASS: u32 = 1 << 11;
const FEAT_DIRECT_RESOURCE_HEAP_READ: u32 = 1 << 12;
const FEAT_DIRECT_RESOURCE_HEAP_UAV: u32 = 1 << 13;
const FEAT_DIRECT_SAMPLER_HEAP: u32 = 1 << 14;
const FEAT_DIRECT_RESOURCE_HEAP_BUFFER_READ: u32 = 1 << 15;
const FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_READ: u32 = 1 << 16;
const FEAT_DIRECT_RESOURCE_HEAP_BUFFER_UAV: u32 = 1 << 17;
const FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_UAV: u32 = 1 << 18;
const FEAT_SLOT_VIEW_ADDRESSES: u32 = 1 << 19;
const FEAT_HW_RT_RAYQUERY: u32 = 1 << 20;
const FEAT_SLOT_MEMORY_READ_ONLY: u32 = 1 << 21;
const FEAT_HW_RT_TRIANGLE_POSITIONS: u32 = 1 << 22;
const FEAT_HW_RT_DYNAMIC_TLAS: u32 = 1 << 23;
const FEAT_UAV_WRITE_KINDS: u32 = 1 << 24;
const FEAT_BUFFER_UAV_WRITE: u32 = 1 << 25;
const FEAT_TEXTURE_UAV_WRITE: u32 = 1 << 26;

const MIN_SYNTHETIC_ROOT_SLOT: u8 = SLOT_VIEW_ADDRESSES;

fn is_hw_rt_tlas_slot(slot: u8) -> bool {
    (SLOT_TLAS_BASE..=SLOT_TLAS_MAX).contains(&slot)
}

fn is_hw_rt_geometry_slot(slot: u8) -> bool {
    (SLOT_RT_GEOMETRY_BASE..=SLOT_RT_GEOMETRY_MAX).contains(&slot)
}

const TARGET_FLAG_RDNA: u32 = 1 << 0;
const TARGET_FLAG_VALIDATED: u32 = 1 << 1;
const TARGET_FLAG_HALF_VIEWS: u32 = 1 << 2;
const TARGET_FLAG_BVH_EMPTY_BRANCH: u32 = 1 << 3;
const TARGET_FLAG_PRECISE_DIRECT_HEAP: u32 = 1 << 4;
const TARGET_FLAG_RESOURCE_KIND_CLASS: u32 = 1 << 5;
const TARGET_FLAG_HW_RT_RAYQUERY: u32 = 1 << 6;
const TARGET_FLAG_RAW_TAIL_PROOF: u32 = 1 << 7;

// Pure-Rust FIPS 180-4 SHA-256.
fn sha256(data: &[u8]) -> [u8; 32] {
    const K: [u32; 64] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    ];
    let mut h: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    ];
    let blocks = data.chunks_exact(64);
    let remainder = blocks.remainder();
    // Padding occupies at most two blocks, including the encoded bit length.
    // Feed complete input blocks directly to the compression function.
    let mut tail = [0; 128];
    tail[..remainder.len()].copy_from_slice(remainder);
    tail[remainder.len()] = 0x80;
    let tail_size = if remainder.len() < 56 { 64 } else { 128 };
    let bit_len = (data.len() as u64) * 8;
    tail[tail_size - 8..tail_size].copy_from_slice(&bit_len.to_be_bytes());
    for chunk in blocks.chain(tail[..tail_size].chunks_exact(64)) {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes(chunk[i * 4..i * 4 + 4].try_into().unwrap());
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        }
        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh] = h;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh.wrapping_add(s1).wrapping_add(ch).wrapping_add(K[i]).wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
        h[5] = h[5].wrapping_add(f);
        h[6] = h[6].wrapping_add(g);
        h[7] = h[7].wrapping_add(hh);
    }
    let mut out = [0u8; 32];
    for (i, word) in h.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
    }
    out
}

fn hex_str(bytes: &[u8]) -> String {
    let mut s = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        let _ = write!(&mut s, "{b:02x}");
    }
    s
}

fn u32_le(data: &[u8], off: usize) -> Option<u32> {
    let slice = data.get(off..off + 4)?;
    Some(u32::from_le_bytes(slice.try_into().ok()?))
}

fn inflate_raw(packed: &[u8], expected_len: usize) -> Option<Vec<u8>> {
    let mut state = zlib_rs::Inflate::new(false, 15);
    let mut out = Vec::with_capacity(expected_len.min(1 << 20));
    let mut in_pos = 0usize;
    let mut out_pos = 0usize;
    loop {
        if out_pos == expected_len {
            let mut extra = [0u8; 1];
            let status = state
                .decompress(&packed[in_pos..], &mut extra, zlib_rs::InflateFlush::NoFlush)
                .ok()?;
            return (status == zlib_rs::Status::StreamEnd
                && state.total_out() as usize == expected_len)
                .then_some(out);
        }
        if out_pos == out.len() {
            let next_len = if out.is_empty() {
                expected_len.min(packed.len().saturating_mul(4).max(4096))
            } else {
                out.len().saturating_mul(2).min(expected_len)
            };
            out.resize(next_len, 0);
        }
        let status = state
            .decompress(&packed[in_pos..], &mut out[out_pos..], zlib_rs::InflateFlush::NoFlush)
            .ok()?;
        let next_in = state.total_in() as usize;
        let next_out = state.total_out() as usize;
        match status {
            zlib_rs::Status::StreamEnd => {
                out.truncate(next_out);
                return (next_out == expected_len).then_some(out);
            }
            zlib_rs::Status::Ok if next_in != in_pos || next_out != out_pos => {
                in_pos = next_in;
                out_pos = next_out;
            }
            _ => return None,
        }
    }
}

struct FoundContainer {
    source_file: String,
    name: String,
    sha256: [u8; 32],
    dxbc_hash: [u8; 16],
    bytes: Vec<u8>,
    blake3: OnceLock<String>,
}

impl FoundContainer {
    fn blake3(&self) -> &str {
        self.blake3.get_or_init(|| emit::blake3_hash16(&self.bytes))
    }
}

fn name_before_sgd5(file: &[u8], nul: usize) -> Option<String> {
    let run = file[..nul]
        .iter()
        .rposition(|b| !b.is_ascii_graphic())
        .map_or(0, |p| p + 1);
    (run.saturating_sub(1)..nul)
        .find(|&l| usize::from(file[l]) == nul - l)
        .and_then(|l| std::str::from_utf8(&file[l + 1..nul]).ok())
        .map(|s| s.to_owned())
}

fn scan_file(path: &Path, seen: &mut HashSet<[u8; 32]>, out: &mut Vec<FoundContainer>) -> Result<(usize, usize), String> {
    let data = fs::read(path).map_err(|e| format!("read {}: {e}", path.display()))?;
    let fname = path.file_name().and_then(|s| s.to_str()).unwrap_or("?").to_owned();
    let mut added = 0usize;
    let mut dupes = 0usize;

    if memchr::memmem::find(&data, b"SGD5").is_some() {
        for at in memchr::memmem::find_iter(&data, &SGD5_MARKER) {
            let Some(n_pre) = at.checked_sub(4).and_then(|o| u32_le(&data, o)) else { continue };
            let Some(n_post) = u32_le(&data, at + 4) else { continue };
            let Some(unpacked_len) = u32_le(&data, at + 8) else { continue };
            let n = n_pre as usize;
            let unpacked = unpacked_len as usize;
            if n_pre != n_post || n < 12 || unpacked > MAX_UNPACKED {
                continue;
            }
            let Some(packed) = data.get(at + 12..at + n) else { continue };
            let Some(raw) = inflate_raw(packed, unpacked) else { continue };
            if raw.len() < 32 || &raw[..4] != b"DXBC" || Container::parse(&raw).is_err() {
                continue;
            }
            let total = u32_le(&raw, 24).unwrap_or(0) as usize;
            if total < 32 || total > raw.len() {
                continue;
            }
            let slice = &raw[..total];
            let digest = sha256(slice);
            if !seen.insert(digest) {
                dupes += 1;
                continue;
            }
            let mut dxbc_hash = [0u8; 16];
            dxbc_hash.copy_from_slice(&slice[4..20]);
            let name = at
                .checked_sub(6)
                .filter(|&nul| data[nul] == 0)
                .and_then(|nul| name_before_sgd5(&data, nul))
                .unwrap_or_else(|| format!("@{at:#x}"));
            out.push(FoundContainer {
                source_file: fname.clone(),
                name,
                sha256: digest,
                dxbc_hash,
                bytes: slice.to_vec(),
                blake3: OnceLock::new(),
            });
            added += 1;
        }
    }

    for at in memchr::memmem::find_iter(&data, b"DXBC") {
        let Some(total_u32) = u32_le(&data, at + 24) else { continue };
        let total = total_u32 as usize;
        if total < 32 || total > MAX_UNPACKED || at + total > data.len() {
            continue;
        }
        let slice = &data[at..at + total];
        if Container::parse(slice).is_err() {
            continue;
        }
        let digest = sha256(slice);
        if !seen.insert(digest) {
            dupes += 1;
            continue;
        }
        let mut dxbc_hash = [0u8; 16];
        dxbc_hash.copy_from_slice(&slice[4..20]);
        out.push(FoundContainer {
            source_file: fname.clone(),
            name: format!("raw@{at:#x}"),
            sha256: digest,
            dxbc_hash,
            bytes: slice.to_vec(),
            blake3: OnceLock::new(),
        });
        added += 1;
    }

    Ok((added, dupes))
}

fn stage_code(stage: HwStage) -> u32 {
    match stage {
        HwStage::Ps => 0,
        HwStage::Vs => 1,
        HwStage::Cs => 5,
        HwStage::Ms => 13,
        HwStage::Gs => 2,
        HwStage::Hs => 3,
        HwStage::Ls => 4,
        HwStage::Es => 6,
    }
}

fn root_kind_and_code(rt: RootType) -> (u8, u32) {
    match rt {
        RootType::Constants => (0, 0),
        RootType::Descriptor => (1, 0),
        RootType::Table => (3, 0),
        RootType::ImmediateSampler => (4, 0),
        RootType::ResourceHeap => (5, 0),
        RootType::SamplerHeap => (6, 0),
        RootType::Other(c) => (255, c),
    }
}

fn sfi0_flags(dxil_container: &[u8]) -> u64 {
    let Ok(c) = Container::parse(dxil_container) else { return 0 };
    for part in &c.parts {
        if part.fourcc.0 == *b"SFI0" && part.data.len() >= 8 {
            return u64::from_le_bytes(part.data[..8].try_into().unwrap());
        }
    }
    0
}

fn compute_feature_mask(shader: &HostShader) -> u32 {
    let mut mask = 0u32;
    if shader.root_srvs.contains(&SLOT_STRIDES) {
        mask |= FEAT_SLOT_STRIDES;
    }
    if shader.root_srvs.contains(&SLOT_TABLE_STRIDES) {
        mask |= FEAT_SLOT_TABLE_STRIDES;
    }
    if shader.root_srvs.contains(&SLOT_VIEW_ADDRESSES) {
        mask |= FEAT_SLOT_VIEW_ADDRESSES;
    }
    if shader.root_srvs.contains(&SLOT_MEMORY) || shader.root_uavs.contains(&SLOT_FAULTS) {
        mask |= FEAT_SLOT_MEMORY;
        if shader.stage == HwStage::Cs && shader.slot_memory_read_only {
            mask |= FEAT_SLOT_MEMORY_READ_ONLY;
        }
    }
    if shader.user_data.iter().any(|u| matches!(u.root, RootType::Other(_))) {
        mask |= FEAT_SPECIAL_USER_DATA;
    }
    if !shader.root_indexed_views.is_empty() {
        mask |= FEAT_ROOT_INDEXED_VIEWS;
    }
    let sfi = sfi0_flags(&shader.dxil);
    if (sfi & (SFI0_RESOURCE_DESCRIPTOR_HEAP_INDEXING | SFI0_SAMPLER_DESCRIPTOR_HEAP_INDEXING)) != 0 {
        mask |= FEAT_DIRECT_HEAP;
    }
    if (sfi & SFI0_WAVE_OPS) != 0 {
        mask |= FEAT_WAVE_OPS;
    }
    if !shader.static_samplers.is_empty() {
        mask |= FEAT_STATIC_SAMPLERS;
    }
    if shader.root_cbvs.iter().any(|&r| r < MIN_SYNTHETIC_ROOT_SLOT)
        || shader
            .root_srvs
            .iter()
            .any(|&r| r < MIN_SYNTHETIC_ROOT_SLOT
                && r != SLOT_DYNAMIC_TLAS
                && !is_hw_rt_tlas_slot(r)
                && !is_hw_rt_geometry_slot(r))
        || shader.root_uavs.iter().any(|&r| r < MIN_SYNTHETIC_ROOT_SLOT)
    {
        mask |= FEAT_ROOT_DESCRIPTORS;
    }
    if !shader.half_views.is_empty() {
        mask |= FEAT_HALF_VIEWS;
    }
    if !shader.tlas_bindings.is_empty() {
        mask |= FEAT_HW_RT_RAYQUERY;
    }
    if shader.root_srvs.contains(&SLOT_DYNAMIC_TLAS) {
        mask |= FEAT_HW_RT_DYNAMIC_TLAS;
    }
    if shader.root_srvs.iter().copied().any(is_hw_rt_geometry_slot) ||
        shader.direct_heap.dynamic_tlas_geometry
    {
        mask |= FEAT_HW_RT_TRIANGLE_POSITIONS;
    }
    if shader
        .user_data
        .iter()
        .any(|u| matches!(u.root, RootType::Other(code) if code == USER_BVH_EMPTY))
    {
        mask |= FEAT_BVH_EMPTY_BRANCH;
    }
    // Always emit exact direct-heap classification alongside legacy SFI0 bit 5.
    mask |= FEAT_PRECISE_DIRECT_HEAP_CLASS;
    if shader.direct_heap.resource_heap_read() {
        mask |= FEAT_DIRECT_RESOURCE_HEAP_READ;
    }
    if shader.direct_heap.resource_heap_uav() {
        mask |= FEAT_DIRECT_RESOURCE_HEAP_UAV;
    }
    if shader.direct_heap.sampler_heap {
        mask |= FEAT_DIRECT_SAMPLER_HEAP;
    }
    if shader.direct_heap.resource_heap_buffer_read {
        mask |= FEAT_DIRECT_RESOURCE_HEAP_BUFFER_READ;
    }
    if shader.direct_heap.resource_heap_texture_read {
        mask |= FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_READ;
    }
    if shader.direct_heap.resource_heap_buffer_uav {
        mask |= FEAT_DIRECT_RESOURCE_HEAP_BUFFER_UAV;
    }
    if shader.direct_heap.resource_heap_texture_uav {
        mask |= FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_UAV;
    }
    if let Some(writes) = shader.uav_writes {
        mask |= FEAT_UAV_WRITE_KINDS;
        if writes & UAV_WRITE_BUFFER != 0 {
            mask |= FEAT_BUFFER_UAV_WRITE;
        }
        if writes & UAV_WRITE_TEXTURE != 0 {
            mask |= FEAT_TEXTURE_UAV_WRITE;
        }
    }
    mask
}

fn encode_pcsh_record(
    sha: [u8; 32],
    dxbc_hash: [u8; 16],
    target_flags: u32,
    view_heap_limit: u32,
    raw_views_base: u32,
    shader: &HostShader,
) -> (u32, Vec<u8>) {
    let table_spans = &shader.table_spans;
    let feature_mask = compute_feature_mask(shader);
    let mut half_views = shader.half_views.clone();
    half_views.sort_unstable();
    half_views.dedup();
    let has_half_views = !half_views.is_empty();
    let mut tlas_bindings = shader.tlas_bindings.clone();
    tlas_bindings.sort_unstable_by_key(|&(slot, _, _)| slot);
    tlas_bindings.dedup_by_key(|&mut (slot, _, _)| slot);
    let has_tlas_bindings = !tlas_bindings.is_empty();
    if has_tlas_bindings {
        assert!(
            tlas_bindings.len() <= 12,
            "PCSH v4 supports at most 12 TLAS bindings, got {}",
            tlas_bindings.len()
        );
        for &(tlas_slot, _, _) in &tlas_bindings {
            assert!(
                is_hw_rt_tlas_slot(tlas_slot) && shader.root_srvs.contains(&tlas_slot),
                "PCSH v4 TLAS slot t{tlas_slot} must be in 230..=241 and present in root_srvs"
            );
        }
        for &srv_slot in &shader.root_srvs {
            assert!(
                !is_hw_rt_tlas_slot(srv_slot)
                    || tlas_bindings.iter().any(|&(slot, _, _)| slot == srv_slot),
                "root_srvs TLAS slot t{srv_slot} missing from tlas_bindings"
            );
        }
    } else {
        assert!(
            !shader.root_srvs.iter().any(|&r| is_hw_rt_tlas_slot(r)),
            "non-v4 PCSH record must not reference TLAS root slots 230..=241"
        );
    }
    for &geometry_slot in shader.root_srvs.iter().filter(|&&slot| is_hw_rt_geometry_slot(slot)) {
        let tlas_slot = SLOT_TLAS_BASE + (geometry_slot - SLOT_RT_GEOMETRY_BASE);
        assert!(
            tlas_bindings.iter().any(|&(slot, _, _)| slot == tlas_slot)
                && shader.user_data.iter().any(|entry| {
                    entry.root == RootType::Other(USER_RT_GEOMETRY_HEAP_BASE)
                        && entry.slot == tlas_slot
                        && entry.dword == 0
                }),
            "triangle position SRV t{geometry_slot} requires TLAS t{tlas_slot} and its heap base"
        );
    }
    for entry in shader.user_data.iter().filter(|entry| {
        entry.root == RootType::Other(USER_RT_GEOMETRY_HEAP_BASE)
    }) {
        assert!(
            entry.dword == 0
                && is_hw_rt_tlas_slot(entry.slot)
                && shader.root_srvs.contains(&(SLOT_RT_GEOMETRY_BASE + (entry.slot - SLOT_TLAS_BASE))),
            "triangle geometry heap base must name a paired instance SRV"
        );
    }
    let record_version = if has_tlas_bindings {
        PCSH_HWRT_RECORD_VERSION
    } else if has_half_views {
        PCSH_HALF_VIEWS_RECORD_VERSION
    } else {
        PCSH_RECORD_VERSION
    };
    let root_bytes = shader.root_cbvs.len() + shader.root_srvs.len() + shader.root_uavs.len();
    let root_pad = (4 - (root_bytes % 4)) % 4;
    let trailer_bytes = if has_tlas_bindings {
        16 + (table_spans.len() + half_views.len() + tlas_bindings.len()) * 8
    } else if has_half_views {
        8 + (table_spans.len() + half_views.len()) * 8
    } else {
        table_spans.len() * 8
    };
    let total_est = 108
        + shader.user_data.len() * 16
        + shader.static_samplers.len() * 40
        + root_bytes
        + root_pad
        + shader.root_indexed_views.len() * 12
        + shader.dxil.len()
        + trailer_bytes;
    let mut buf = Vec::with_capacity(total_est);

    buf.extend_from_slice(PCSH_MAGIC);
    buf.extend_from_slice(&record_version.to_le_bytes());
    buf.extend_from_slice(&stage_code(shader.stage).to_le_bytes());
    buf.extend_from_slice(&target_flags.to_le_bytes());
    buf.extend_from_slice(&view_heap_limit.to_le_bytes());
    buf.extend_from_slice(&raw_views_base.to_le_bytes());
    buf.extend_from_slice(&shader.user_data_dwords().to_le_bytes());
    buf.extend_from_slice(&(shader.user_data.len() as u32).to_le_bytes());
    buf.extend_from_slice(&(shader.static_samplers.len() as u32).to_le_bytes());
    buf.extend_from_slice(&(shader.root_cbvs.len() as u32).to_le_bytes());
    buf.extend_from_slice(&(shader.root_srvs.len() as u32).to_le_bytes());
    buf.extend_from_slice(&(shader.root_uavs.len() as u32).to_le_bytes());
    buf.extend_from_slice(&(shader.root_indexed_views.len() as u32).to_le_bytes());
    buf.extend_from_slice(&(shader.dxil.len() as u32).to_le_bytes());
    buf.extend_from_slice(&sha);
    buf.extend_from_slice(&dxbc_hash);
    buf.extend_from_slice(&feature_mask.to_le_bytes());
    debug_assert_eq!(buf.len(), 108);

    for u in &shader.user_data {
        let (rk, oc) = root_kind_and_code(u.root);
        buf.extend_from_slice(&u.index.to_le_bytes());
        buf.push(u.slot);
        buf.push(rk);
        buf.extend_from_slice(&0u16.to_le_bytes());
        buf.extend_from_slice(&oc.to_le_bytes());
        buf.extend_from_slice(&u.dword.to_le_bytes());
    }

    for s in &shader.static_samplers {
        buf.extend_from_slice(&s.filter.to_le_bytes());
        buf.extend_from_slice(&s.address[0].to_le_bytes());
        buf.extend_from_slice(&s.address[1].to_le_bytes());
        buf.extend_from_slice(&s.address[2].to_le_bytes());
        buf.extend_from_slice(&StaticSampler::clamp_mip_lod_bias(s.mip_lod_bias).to_le_bytes());
        buf.extend_from_slice(&s.max_anisotropy.to_le_bytes());
        buf.extend_from_slice(&s.comparison.to_le_bytes());
        buf.extend_from_slice(&s.border.to_le_bytes());
        buf.extend_from_slice(&s.min_lod.to_le_bytes());
        buf.extend_from_slice(&s.max_lod.to_le_bytes());
    }

    buf.extend_from_slice(&shader.root_cbvs);
    buf.extend_from_slice(&shader.root_srvs);
    buf.extend_from_slice(&shader.root_uavs);
    for _ in 0..root_pad {
        buf.push(0);
    }

    for v in &shader.root_indexed_views {
        buf.push(v.table_slot);
        buf.push(v.constant_slot);
        buf.push(v.shift);
        buf.push(0);
        buf.extend_from_slice(&v.constant_dword.to_le_bytes());
        buf.extend_from_slice(&v.byte_offset.to_le_bytes());
    }

    let write_table_spans = |out: &mut Vec<u8>| {
        let classified_uav = TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_UAV;
        for (&slot, &(span, has_cbv, access_flags)) in table_spans {
            let tail_mask = if target_flags & TARGET_FLAG_RAW_TAIL_PROOF != 0
                && raw_views_base != 0
                && shader.stage == HwStage::Cs
                && span != 0
                && access_flags & (classified_uav | TABLE_ACCESS_DYNAMIC_SPAN) == classified_uav
            {
                shader.raw_uav_tail_masks.get(&slot).copied().unwrap_or(0)
            } else {
                0
            };
            out.extend_from_slice(&[slot, u8::from(has_cbv), access_flags, tail_mask]);
            out.extend_from_slice(&span.to_le_bytes());
        }
    };
    buf.extend_from_slice(&shader.dxil);
    if has_tlas_bindings {
        buf.extend_from_slice(&(table_spans.len() as u32).to_le_bytes());
        buf.extend_from_slice(&(half_views.len() as u32).to_le_bytes());
        buf.extend_from_slice(&(tlas_bindings.len() as u32).to_le_bytes());
        buf.extend_from_slice(&0u32.to_le_bytes());
        write_table_spans(&mut buf);
        for (slot, dword_offset) in half_views {
            buf.extend_from_slice(&[slot, 0, 0, 0]);
            buf.extend_from_slice(&dword_offset.to_le_bytes());
        }
        for (tlas_slot, table_slot, table_dword) in tlas_bindings {
            buf.extend_from_slice(&[tlas_slot, table_slot, 0, 0]);
            buf.extend_from_slice(&table_dword.to_le_bytes());
        }
    } else if has_half_views {
        buf.extend_from_slice(&(table_spans.len() as u32).to_le_bytes());
        buf.extend_from_slice(&(half_views.len() as u32).to_le_bytes());
        write_table_spans(&mut buf);
        for (slot, dword_offset) in half_views {
            buf.extend_from_slice(&[slot, 0, 0, 0]);
            buf.extend_from_slice(&dword_offset.to_le_bytes());
        }
    } else {
        write_table_spans(&mut buf);
    }
    (feature_mask, buf)
}

struct TranslatedRecord {
    sha256: [u8; 32],
    dxbc_hash: [u8; 16],
    stage: u32,
    feature_mask: u32,
    dxil_size: u32,
    source_file: String,
    name: String,
    record_bytes: Vec<u8>,
    half_views: Vec<(u8, u32)>,
    table_spans: TableSpanMap,
}

fn decode_sha256(hex: &str) -> Option<[u8; 32]> {
    if hex.len() != 64 || !hex.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    let mut sha = [0; 32];
    for (byte, i) in sha.iter_mut().zip((0..64).step_by(2)) {
        *byte = u8::from_str_radix(&hex[i..i + 2], 16).ok()?;
    }
    Some(sha)
}

fn resolve_raw_views_settings(
    raw_views_base: u32,
    view_heap_limit: u32,
    view_heap_limit_explicit: bool,
) -> Result<(u32, u32), String> {
    if raw_views_base == 0 {
        return Ok((view_heap_limit, 0));
    }
    if raw_views_base > (1u32 << 30) {
        return Err(format!(
            "invalid --raw-views-base {raw_views_base}: must be <= {}",
            1u32 << 30
        ));
    }
    let effective_limit = if view_heap_limit_explicit {
        view_heap_limit
    } else {
        raw_views_base - 1
    };
    if raw_views_base <= effective_limit {
        return Err(format!(
            "invalid --raw-views-base {raw_views_base} with --view-heap-limit {effective_limit}: raw-views-base must be > view-heap-limit (e.g. --raw-views-base 500000 --view-heap-limit 499999 or --raw-views-base 2097152 --view-heap-limit 2097151)"
        ));
    }
    Ok((effective_limit, raw_views_base))
}

fn extract_rage_interface_suffix(symbol: &str) -> Option<&str> {
    let stem = symbol.strip_suffix("_Wrapped")?;
    let (_, suffix) = stem.rsplit_once('_')?;
    (suffix.len() == 8 && suffix.bytes().all(|b| b.is_ascii_hexdigit())).then_some(suffix)
}

fn read_shader_pair_manifest(path: &Path) -> Result<Vec<([u8; 32], [u8; 32])>, String> {
    let manifest = fs::read_to_string(path).map_err(|err| format!("{}: {err}", path.display()))?;
    let mut out = Vec::new();
    for (index, line) in manifest.lines().enumerate() {
        let trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with('#') {
            continue;
        }
        let (mesh_sha, pixel_sha) = trimmed
            .split_once('\t')
            .and_then(|(mesh, pixel)| Some((decode_sha256(mesh)?, decode_sha256(pixel)?)))
            .ok_or_else(|| format!("invalid shader pair in {} line {}", path.display(), index + 1))?;
        out.push((mesh_sha, pixel_sha));
    }
    Ok(out)
}

struct LinkedMeshSummary {
    depth_only: usize,
    ms_ps_pairs: usize,
    covered_meshes: HashSet<[u8; 32]>,
}

fn mesh_pair_key(mesh_sha: &[u8; 32], pixel_sha: &[u8; 32]) -> [u8; 32] {
    let mut pair_input = b"PCSH-MESH-PAIR-1".to_vec();
    pair_input.extend_from_slice(mesh_sha);
    pair_input.extend_from_slice(pixel_sha);
    sha256(&pair_input)
}

fn has_mesh_pair(records: &[TranslatedRecord], mesh_sha: &[u8; 32], pixel_sha: &[u8; 32]) -> bool {
    let has_stage = |stage, sha: &[u8; 32]| records
        .binary_search_by_key(&(stage_code(stage), *sha), |rec| (rec.stage, rec.sha256))
        .is_ok();
    let depth_only = *pixel_sha == [0; 32];
    if has_stage(HwStage::Ms, mesh_sha) && (depth_only || has_stage(HwStage::Ps, pixel_sha)) {
        return true;
    }
    let key = mesh_pair_key(mesh_sha, pixel_sha);
    has_stage(HwStage::Ms, &key) && (depth_only || has_stage(HwStage::Ps, &key))
}

fn link_mesh_pairs_parallel(
    raw_pairs: &[([u8; 32], [u8; 32])],
    containers: &[FoundContainer],
    cached_ms: &HashMap<[u8; 32], HostShader>,
    records: &mut Vec<TranslatedRecord>,
    validator_dll: Option<&Path>,
    target_flags: u32,
    view_heap_limit: u32,
    raw_views_base: u32,
    jobs: usize,
) -> Result<LinkedMeshSummary, String> {
    let by_hash: HashMap<[u8; 32], &FoundContainer> =
        containers.iter().map(|c| (c.sha256, c)).collect();
    let standalone_mesh: HashSet<[u8; 32]> = records
        .iter()
        .filter(|r| r.stage == stage_code(HwStage::Ms) && r.dxbc_hash != [0; 16])
        .map(|r| r.sha256)
        .collect();
    let mut seen_pairs = HashSet::new();
    let mut work: Vec<([u8; 32], [u8; 32])> = Vec::new();
    for &(mesh_sha, pixel_sha) in raw_pairs {
        if seen_pairs.insert((mesh_sha, pixel_sha)) && !standalone_mesh.contains(&mesh_sha) {
            work.push((mesh_sha, pixel_sha));
        }
    }
    if work.is_empty() {
        return Ok(LinkedMeshSummary {
            depth_only: 0,
            ms_ps_pairs: 0,
            covered_meshes: HashSet::new(),
        });
    }

    // Retain the front end only for shaders used by this link batch. A decoded
    // program can serve several pairs, each with different signature omissions.
    let mut sources = Vec::new();
    let mut queued = HashSet::new();
    for &(mesh_sha, pixel_sha) in &work {
        if by_hash.contains_key(&mesh_sha) && queued.insert(mesh_sha) {
            sources.push(mesh_sha);
        }
        if pixel_sha != [0; 32]
            && by_hash.contains_key(&pixel_sha)
            && queued.insert(pixel_sha)
        {
            sources.push(pixel_sha);
        }
    }
    let prepared = Mutex::new(HashMap::with_capacity(sources.len()));
    let pre_next = AtomicUsize::new(0);
    let worker_count = jobs.max(1);
    std::thread::scope(|scope| {
        for _ in 0..worker_count.min(sources.len()) {
            let sources = &sources;
            let by_hash = &by_hash;
            let pre_next = &pre_next;
            let prepared = &prepared;
            scope.spawn(move || {
                let mut local = Vec::new();
                loop {
                    let idx = pre_next.fetch_add(1, Ordering::Relaxed);
                    let Some(&sha) = sources.get(idx) else { break };
                    let src = by_hash[&sha];
                    let result = (|| {
                        let program = emit::prepare(&src.bytes)?;
                        let shader = if cached_ms.contains_key(&sha) {
                            None
                        } else {
                            Some(emit::with_program(src.blake3(), || program.translate())?)
                        };
                        Ok::<_, ShaderError>((program, shader))
                    })().map_err(|err| err.to_string());
                    local.push((sha, result));
                }
                prepared.lock().unwrap().extend(local);
            });
        }
    });
    let prepared = prepared.into_inner().unwrap();

    let next_pair = AtomicUsize::new(0);
    let out_records: Mutex<Vec<TranslatedRecord>> = Mutex::new(Vec::new());
    let depth_only = AtomicUsize::new(0);
    let ms_ps_pairs = AtomicUsize::new(0);
    let covered_meshes: Mutex<HashSet<[u8; 32]>> = Mutex::new(HashSet::new());

    std::thread::scope(|scope| {
        for _ in 0..worker_count.min(work.len().max(1)) {
            let work = &work;
            let by_hash = &by_hash;
            let cached_ms = &cached_ms;
            let prepared = &prepared;
            let next_pair = &next_pair;
            let out_records = &out_records;
            let depth_only = &depth_only;
            let ms_ps_pairs = &ms_ps_pairs;
            let covered_meshes = &covered_meshes;
            scope.spawn(move || {
                let mut validator =
                    Validator::load(validator_dll).expect("load pair validator on worker");
                let mut local_records = Vec::new();
                let mut local_covered = HashSet::new();
                loop {
                    let idx = next_pair.fetch_add(1, Ordering::Relaxed);
                    if idx >= work.len() {
                        break;
                    }
                    let (mesh_sha, pixel_sha) = work[idx];
                    let make_pair = || -> Result<Vec<(&FoundContainer, HostShader)>, String> {
                        let mesh = by_hash.get(&mesh_sha).copied().ok_or("mesh source missing")?;
                        let (ms_source, ms) = prepared.get(&mesh_sha)
                            .ok_or("mesh source missing")?.as_ref().map_err(String::as_str)?;
                        let ms = cached_ms.get(&mesh_sha).or(ms.as_ref()).ok_or("mesh shader missing")?;
                        if pixel_sha == [0; 32] {
                            let linked_ms = emit::link_mesh_depth_only(ms_source, ms)
                                .map_err(|err| err.to_string())?
                                .ok_or("mesh depth-only link unavailable")?;
                            return Ok(vec![(mesh, linked_ms)]);
                        }
                        let pixel =
                            by_hash.get(&pixel_sha).copied().ok_or("pixel source missing")?;
                        let (ps_source, ps) = prepared.get(&pixel_sha)
                            .ok_or("pixel source missing")?.as_ref().map_err(String::as_str)?;
                        let ps = ps.as_ref().ok_or("pixel shader missing")?;
                        let (linked_ms, linked_ps) = emit::link_mesh(ms_source, ms, ps_source, ps)
                            .map_err(|err| err.to_string())?
                            .ok_or("mesh and pixel link unavailable")?;
                        Ok(vec![(mesh, linked_ms), (pixel, linked_ps)])
                    };
                    let result = make_pair().and_then(|mut stages| {
                        for (_, shader) in &mut stages {
                            validator.validate(&mut shader.dxil)?;
                        }
                        Ok(stages)
                    });
                    let stages = match result {
                        Ok(stages) => stages,
                        Err(err) => {
                            eprintln!(
                                "Mesh pair {} + {} skipped: {}",
                                hex_str(&mesh_sha),
                                hex_str(&pixel_sha),
                                err.lines().next().unwrap_or("unknown error")
                            );
                            continue;
                        }
                    };
                    let key = mesh_pair_key(&mesh_sha, &pixel_sha);
                    for (source, shader) in stages {
                        let (feature_mask, record_bytes) = encode_pcsh_record(
                            key,
                            [0; 16],
                            target_flags,
                            view_heap_limit,
                            raw_views_base,
                            &shader,
                        );
                        local_records.push(TranslatedRecord {
                            sha256: key,
                            dxbc_hash: [0; 16],
                            stage: stage_code(shader.stage),
                            feature_mask,
                            dxil_size: shader.dxil.len() as u32,
                            source_file: source.source_file.clone(),
                            name: source.name.clone(),
                            record_bytes,
                            half_views: shader.half_views,
                            table_spans: shader.table_spans,
                        });
                    }
                    if pixel_sha == [0; 32] {
                        depth_only.fetch_add(1, Ordering::Relaxed);
                    } else {
                        ms_ps_pairs.fetch_add(1, Ordering::Relaxed);
                    }
                    local_covered.insert(mesh_sha);
                }
                out_records.lock().unwrap().extend(local_records);
                covered_meshes.lock().unwrap().extend(local_covered);
            });
        }
    });

    records.extend(out_records.into_inner().unwrap());
    Ok(LinkedMeshSummary {
        depth_only: depth_only.load(Ordering::Relaxed),
        ms_ps_pairs: ms_ps_pairs.load(Ordering::Relaxed),
        covered_meshes: covered_meshes.into_inner().unwrap(),
    })
}

// Canonicalize only the path that exists, appending the not-yet-created tail.
fn physical_output_path(path: &Path) -> std::io::Result<PathBuf> {
    use std::io::ErrorKind;
    use std::path::Component;

    let absolute = std::path::absolute(path)?;
    for ancestor in absolute.ancestors() {
        match fs::canonicalize(ancestor) {
            Ok(physical) => {
                let tail = absolute.strip_prefix(ancestor).expect("ancestor is a prefix");
                let mut path = physical;
                for part in tail.components() {
                    let Component::Normal(name) = part else {
                        return Err(std::io::Error::new(ErrorKind::InvalidInput, "unresolved path component"));
                    };
                    #[cfg(windows)]
                    if matches!(name.as_encoded_bytes().last(), Some(b' ' | b'.')) {
                        return Err(std::io::Error::new(ErrorKind::InvalidInput, "ambiguous Windows path component"));
                    }
                    path.push(name);
                }
                return Ok(path);
            }
            Err(err) if err.kind() == ErrorKind::NotFound => {
                // Do not treat an unresolved/dangling link as an ordinary new name.
                if !matches!(fs::symlink_metadata(ancestor), Err(probe) if probe.kind() == ErrorKind::NotFound) {
                    return Err(err);
                }
            }
            Err(err) => return Err(err),
        }
    }
    Err(std::io::Error::new(ErrorKind::NotFound, "no existing output ancestor"))
}

fn same_output_path(a: &Path, b: &Path) -> std::io::Result<bool> {
    #[cfg(windows)]
    {
        use std::os::windows::ffi::OsStrExt;
        use windows_sys::Win32::Globalization::{CSTR_EQUAL, CompareStringOrdinal};

        let a: Vec<_> = a.as_os_str().encode_wide().chain([0]).collect();
        let b: Vec<_> = b.as_os_str().encode_wide().chain([0]).collect();
        // Both strings are live and NUL-terminated for the call.
        match unsafe { CompareStringOrdinal(a.as_ptr(), -1, b.as_ptr(), -1, 1) } {
            0 => Err(std::io::Error::last_os_error()),
            order => Ok(order == CSTR_EQUAL),
        }
    }
    #[cfg(not(windows))]
    Ok(a == b)
}

fn prepare_filtered_output(
    out_dir: &Path, pack_name: &str, excluded_dir: Option<&Path>,
) -> std::io::Result<PathBuf> {
    let pack_name = Path::new(pack_name);
    if pack_name.file_name() != Some(pack_name.as_os_str()) {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidInput, "--pack-name must be a filename for filtered translation",
        ));
    }
    let out_dir = physical_output_path(out_dir)?;
    if let Some(excluded) = excluded_dir {
        let excluded = physical_output_path(excluded)?;
        if same_output_path(&out_dir, &excluded)? {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput, "filtered translation must not use the manifest pack directory",
            ));
        }
    }
    // Use the resolved path for all writes, not a junction that may be retargeted.
    if let Some(parent) = out_dir.parent() {
        fs::create_dir_all(parent)?;
    }
    // Exclusive creation protects the reports as well as the pack.
    fs::create_dir(&out_dir)?;
    Ok(out_dir)
}

fn publish_translation(
    pack_path: &Path, pack_layout: std::io::Result<pack::PackLayout>, records: &[TranslatedRecord],
    filtered: bool, incomplete: bool,
) -> ExitCode {
    let mode = if filtered || incomplete { pack::PublishMode::FreshOnly } else { pack::PublishMode::Replace };
    if let Err(err) = pack_layout.and_then(|layout| layout.publish(pack_path, records, mode)) {
        eprintln!("ERROR: publish {}: {err}", pack_path.display());
        return ExitCode::FAILURE;
    }
    println!("Published {}{}", pack_path.display(), if incomplete { " (partial candidate)" } else { "" });
    if incomplete { ExitCode::FAILURE } else { ExitCode::SUCCESS }
}

fn main() -> ExitCode {
    assert_eq!(
        hex_str(&sha256(b"abc")),
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    );

    let args: Vec<String> = std::env::args().collect();
    let mut out_dir = PathBuf::new();
    let mut pack_name = "shaders_rtx4070.pcshp".to_owned();
    let mut mesh_pairs = None;
    let mut auto_link_mesh_depth: bool = true;
    let mut auto_link_mesh_suffix: bool = false;
    let mut half_views: bool = false;
    let mut dump_half_views = false;
    let mut bvh_empty_branch: bool = true;
    let mut hw_rt_arg: Option<bool> = None;
    let mut shader_opt_arg: Option<u32> = None;
    let mut filter_hashes: Option<PathBuf> = None;
    let mut filter_exclude_dir: Option<PathBuf> = None;
    let mut inputs: Vec<PathBuf> = Vec::new();
    let mut max_wave: u32 = 32;
    let mut rdna: bool = false;
    let mut view_heap_limit: u32 = 999_999;
    let mut view_heap_limit_explicit: bool = false;
    let mut raw_views_base: u32 = 0;
    let mut validate: bool = false;
    let mut allow_partial: bool = false;
    let mut jobs: usize = std::thread::available_parallelism().map_or(8, |n| n.get());

    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--out" => { i += 1; out_dir = PathBuf::from(&args[i]); }
            "--pack-name" => { i += 1; pack_name = args[i].clone(); }
            "--mesh-pairs" => { i += 1; mesh_pairs = Some(PathBuf::from(&args[i])); }
            "--no-auto-link-mesh-depth" => { auto_link_mesh_depth = false; }
            "--auto-link-mesh-suffix" => { auto_link_mesh_suffix = true; }
            "--half-views" => { half_views = true; }
            "--dump-half-views" => { dump_half_views = true; }
            "--no-bvh-empty-branch" => { bvh_empty_branch = false; }
            "--hw-rt" => { hw_rt_arg = Some(true); }
            "--no-hw-rt" => { hw_rt_arg = Some(false); }
            "--shader-opt" => {
                i += 1;
                let raw = args[i].trim();
                let parsed = match raw.strip_prefix("0x") {
                    Some(hex) => u32::from_str_radix(hex, 16),
                    None => raw.parse::<u32>(),
                }
                .expect("valid --shader-opt");
                shader_opt_arg = Some(parsed);
            }
            "--filter-hashes" => { i += 1; filter_hashes = Some(PathBuf::from(&args[i])); }
            "--filter-exclude-dir" => { i += 1; filter_exclude_dir = Some(PathBuf::from(&args[i])); }
            "--max-wave" => { i += 1; max_wave = args[i].parse().expect("valid --max-wave"); }
            "--rdna" => { rdna = true; }
            "--view-heap-limit" => {
                i += 1;
                view_heap_limit = args[i].parse().expect("valid --view-heap-limit");
                view_heap_limit_explicit = true;
            }
            "--raw-views" | "--raw-views-base" => {
                i += 1;
                raw_views_base = args[i].parse().expect("valid --raw-views-base");
            }
            "--validate" => { validate = true; }
            "--allow-partial" => { allow_partial = true; }
            "--jobs" => { i += 1; jobs = args[i].parse().expect("valid --jobs"); }
            other => { inputs.push(PathBuf::from(other)); }
        }
        i += 1;
    }

    if out_dir.as_os_str().is_empty() || inputs.is_empty() {
        eprintln!(
            "Usage: pc_compat_shader_transcoder --out <dir> [--pack-name shaders_rtx4070.pcshp] [--mesh-pairs <tsv>] [--no-auto-link-mesh-depth] [--auto-link-mesh-suffix] [--half-views] [--dump-half-views] [--no-bvh-empty-branch] [--shader-opt 63] [--filter-hashes <file> [--filter-exclude-dir <dir>]] [--max-wave 32] [--rdna] [--view-heap-limit 999999] [--raw-views-base 0] [--validate] [--allow-partial (new destination only)] [--jobs N] <input_files...>"
        );
        std::process::exit(2);
    }

    if mesh_pairs.is_some() && !validate {
        eprintln!("ERROR: --mesh-pairs requires --validate");
        std::process::exit(2);
    }
    if auto_link_mesh_suffix && !validate {
        eprintln!("ERROR: --auto-link-mesh-suffix requires --validate");
        std::process::exit(2);
    }
    if !matches!(max_wave, 32 | 64) {
        eprintln!("ERROR: PCSH runtime supports --max-wave 32 or 64");
        std::process::exit(2);
    }
    let (view_heap_limit, raw_views_base) =
        match resolve_raw_views_settings(raw_views_base, view_heap_limit, view_heap_limit_explicit) {
            Ok(pair) => pair,
            Err(err) => {
                eprintln!("ERROR: {err}");
                std::process::exit(2);
            }
        };
    emit::set_host_max_wave(max_wave);
    emit::set_host_rdna(rdna);
    emit::set_view_heap_limit(view_heap_limit);
    emit::set_raw_views(raw_views_base);
    emit::set_half_views(half_views);
    emit::set_bvh_empty_branch(bvh_empty_branch);
    if let Some(on) = hw_rt_arg {
        emit::set_hw_rt(on);
    }
    let hw_rt = emit::hw_rt();
    if let Some(mask) = shader_opt_arg {
        emit::set_shader_opt(mask);
    }
    let active_shader_opt = emit::shader_opt();
    let opt_wide = (active_shader_opt & emit::SHADER_OPT_WIDE) != 0;
    let opt_hoist = (active_shader_opt & emit::SHADER_OPT_HOIST) != 0;

    let mut target_flags = ((max_wave & 0xFF) << 8)
        | TARGET_FLAG_PRECISE_DIRECT_HEAP
        | TARGET_FLAG_RESOURCE_KIND_CLASS;
    if rdna { target_flags |= TARGET_FLAG_RDNA; }
    if validate { target_flags |= TARGET_FLAG_VALIDATED; }
    if half_views { target_flags |= TARGET_FLAG_HALF_VIEWS; }
    if bvh_empty_branch { target_flags |= TARGET_FLAG_BVH_EMPTY_BRANCH; }
    if hw_rt { target_flags |= TARGET_FLAG_HW_RT_RAYQUERY; }
    if raw_views_base != 0 { target_flags |= TARGET_FLAG_RAW_TAIL_PROOF; }

    let validator_dll = if validate {
        let p = Validator::default_path();
        if let Err(e) = Validator::load(p.as_deref()) {
            eprintln!("ERROR: cannot load dxil.dll validator: {e}");
            std::process::exit(1);
        }
        println!("Validator DLL: {}", p.as_ref().map_or("dxil.dll".into(), |x| x.display().to_string()));
        p
    } else {
        None
    };

    let filtered = filter_hashes.is_some();
    if filtered {
        out_dir = match prepare_filtered_output(&out_dir, &pack_name, filter_exclude_dir.as_deref()) {
            Ok(path) => path,
            Err(err) => {
                eprintln!("ERROR: --filter-hashes requires a new --out directory ({}): {err}", out_dir.display());
                return ExitCode::FAILURE;
            }
        };
    }

    let t0 = Instant::now();
    let mut seen = HashSet::<[u8; 32]>::new();
    let mut containers = Vec::<FoundContainer>::new();
    let mut failed_inputs = 0usize;
    for input in &inputs {
        match scan_file(input, &mut seen, &mut containers) {
            Ok((added, dupes)) => {
                println!("Scanned {}: {} unique DXBC ({} duplicates skipped)", input.display(), added, dupes);
            }
            Err(e) => {
                failed_inputs += 1;
                eprintln!("ERROR: {e}");
            }
        }
    }
    // An explicit pipeline pair is a dependency, not a standalone shader hash.
    // Read manifests once before filtering so both stages remain available for linking.
    let mut pair_requests = mesh_pairs.as_deref().map(read_shader_pair_manifest)
        .transpose().expect("read --mesh-pairs").unwrap_or_default();
    pair_requests.sort_unstable();
    pair_requests.dedup();
    let explicit_pair_count = pair_requests.len();

    let mut missing_filter_queries = 0usize;
    if let Some(ref fpath) = filter_hashes {
        let text = fs::read_to_string(fpath).expect("read --filter-hashes");
        let mut wanted = HashSet::<[u8; 32]>::new();
        let mut wanted_blake3 = HashSet::<String>::new();
        for line in text.lines() {
            for tok in line.split(|c: char| c.is_whitespace() || c == '=' || c == ',') {
                if let Some(sha) = decode_sha256(tok) {
                    wanted.insert(sha);
                } else if let Some(prefix) = tok.strip_prefix("blake3:") {
                    assert!(prefix.len() == 16 && prefix.bytes().all(|b| b.is_ascii_hexdigit()),
                        "expected 16 hexadecimal digits after blake3:");
                    wanted_blake3.insert(prefix.to_ascii_lowercase());
                }
            }
        }
        for &(producer, pixel) in pair_requests.iter() {
            wanted.insert(producer);
            if pixel != [0; 32] {
                wanted.insert(pixel);
            }
        }
        containers.retain(|c| wanted.contains(&c.sha256) ||
            (!wanted_blake3.is_empty() && wanted_blake3.contains(c.blake3())));
        println!("Filtered to {} containers matching {} SHA-256 hashes and {} BLAKE3 prefixes from {} and explicit pipeline dependencies", containers.len(), wanted.len(), wanted_blake3.len(), fpath.display());
        let check_prefixes = !wanted_blake3.is_empty();
        for c in &containers {
            wanted.remove(&c.sha256);
            if check_prefixes {
                wanted_blake3.remove(c.blake3());
            }
        }
        missing_filter_queries = wanted.len() + wanted_blake3.len();
        if missing_filter_queries != 0 {
            eprintln!("WARN: {missing_filter_queries} requested shader identities were not found");
        }
    }
    let lds_mesh_free = emit::lds_mesh_free();
    let face_matches = AtomicUsize::new(0);
    let scan_secs = t0.elapsed().as_secs_f64();
    println!(
        "Total unique Xbox DXBC containers: {} (scanned in {:.2}s). Translating on {} threads (wave={}, rdna={}, view_limit={}, raw_views={}, half_views={}, bvh_empty_branch={}, hw_rt={}, shader_opt={} [wide={}, hoist={}], lds_mesh_free={}, validate={})...",
        containers.len(), scan_secs, jobs, max_wave, rdna, view_heap_limit, raw_views_base, half_views, bvh_empty_branch, hw_rt, active_shader_opt, opt_wide, opt_hoist, lds_mesh_free, validate
    );

    let t1 = Instant::now();
    let next_idx = AtomicUsize::new(0);
    let done_count = AtomicUsize::new(0);
    let ok_count = AtomicUsize::new(0);
    let fail_count = AtomicUsize::new(0);
    let val_fail_count = AtomicUsize::new(0);
    let results: Mutex<Vec<TranslatedRecord>> = Mutex::new(Vec::with_capacity(containers.len()));
    let failures: Mutex<Vec<(usize, String)>> = Mutex::new(Vec::new());
    let oversized_meshes: Mutex<HashMap<[u8; 32], HostShader>> = Mutex::new(HashMap::new());
    let total_n = containers.len();

    std::thread::scope(|scope| {
        for _ in 0..jobs.max(1) {
            let containers = &containers;
            let next_idx = &next_idx;
            let done_count = &done_count;
            let ok_count = &ok_count;
            let fail_count = &fail_count;
            let val_fail_count = &val_fail_count;
            let results = &results;
            let failures = &failures;
            let oversized_meshes = &oversized_meshes;
            let face_matches = &face_matches;
            let validator_dll = &validator_dll;

            scope.spawn(move || {
                let mut validator = validate.then(|| {
                    Validator::load(validator_dll.as_deref())
                        .expect("load DXIL validator on translation worker")
                });
                let mut local_ok: Vec<TranslatedRecord> = Vec::new();
                let mut local_fail = Vec::new();
                let mut local_oversized: Vec<([u8; 32], HostShader)> = Vec::new();

                loop {
                    let idx = next_idx.fetch_add(1, Ordering::Relaxed);
                    if idx >= containers.len() { break; }
                    let c = &containers[idx];
                    // Use the same identity for policy lowering and the report,
                    // so the whole pack is hashed only on translation workers.
                    let hash = c.blake3();
                    if emit::is_default_face_program(hash) {
                        face_matches.fetch_add(1, Ordering::Relaxed);
                    }
                    match emit::with_program(hash, || emit::translate(&c.bytes)) {
                        Ok(mut shader) => {
                            let mut val_ok = true;
                            if let Some(v) = validator.as_mut() {
                                if let Err(err_txt) = v.validate(&mut shader.dxil) {
                                    val_ok = false;
                                    val_fail_count.fetch_add(1, Ordering::Relaxed);
                                    let first = err_txt
                                        .lines()
                                        .find(|l| l.contains("error"))
                                        .unwrap_or(err_txt.lines().next().unwrap_or("validation failed"));
                                    local_fail.push((idx, format!("validator: {first}")));
                                    if shader.stage == HwStage::Ms
                                        && !emit::mesh_fits(&shader.dxil).unwrap_or(true)
                                    {
                                        local_oversized.push((c.sha256, shader.clone()));
                                    }
                                }
                            }
                            if val_ok {
                                let st = stage_code(shader.stage);
                                let dxil_sz = shader.dxil.len() as u32;
                                let (fmask, rec_bytes) = encode_pcsh_record(
                                    c.sha256, c.dxbc_hash, target_flags, view_heap_limit, raw_views_base, &shader,
                                );
                                local_ok.push(TranslatedRecord {
                                    sha256: c.sha256,
                                    dxbc_hash: c.dxbc_hash,
                                    stage: st,
                                    feature_mask: fmask,
                                    dxil_size: dxil_sz,
                                    source_file: c.source_file.clone(),
                                    name: c.name.clone(),
                                    record_bytes: rec_bytes,
                                    half_views: shader.half_views,
                                    table_spans: shader.table_spans,
                                });
                                ok_count.fetch_add(1, Ordering::Relaxed);
                            }
                        }
                        Err(e) => {
                            fail_count.fetch_add(1, Ordering::Relaxed);
                            let reason = match e {
                                ShaderError::Unsupported { what, .. } => format!("unsupported: {what}"),
                                ShaderError::Isa { reason, .. } => format!("isa: {reason}"),
                                ShaderError::Malformed(m) => format!("malformed: {m}"),
                                ShaderError::NotDxbc => "not-dxbc".to_owned(),
                            };
                            local_fail.push((idx, reason));
                        }
                    }

                    let d = done_count.fetch_add(1, Ordering::Relaxed) + 1;
                    if d % 1000 == 0 || d == total_n {
                        println!(
                            "Progress: {d}/{total_n} (ok={}, fail={}, val_fail={}, {:.1}s)",
                            ok_count.load(Ordering::Relaxed),
                            fail_count.load(Ordering::Relaxed),
                            val_fail_count.load(Ordering::Relaxed),
                            t1.elapsed().as_secs_f64()
                        );
                    }
                }

                results.lock().unwrap().extend(local_ok);
                failures.lock().unwrap().extend(local_fail);
                oversized_meshes.lock().unwrap().extend(local_oversized);
            });
        }
    });

    let translate_secs = t1.elapsed().as_secs_f64();
    let mut records = results.into_inner().unwrap();
    let oversized_meshes = oversized_meshes.into_inner().unwrap();
    let oversized_mesh_total = oversized_meshes.len();
    let standalone_count = ok_count.load(Ordering::Relaxed);
    if validate && auto_link_mesh_depth && !oversized_meshes.is_empty() {
        for &mesh_sha in oversized_meshes.keys() {
            pair_requests.push((mesh_sha, [0; 32]));
        }
    }
    if validate && auto_link_mesh_suffix && !oversized_meshes.is_empty() {
        let mut ps_by_suffix: HashMap<String, Vec<[u8; 32]>> = HashMap::new();
        for r in &records {
            if r.stage == stage_code(HwStage::Ps) && r.dxbc_hash != [0; 16] {
                if let Some(suf) = extract_rage_interface_suffix(&r.name) {
                    ps_by_suffix
                        .entry(suf.to_ascii_lowercase())
                        .or_default()
                        .push(r.sha256);
                }
            }
        }
        let name_by_sha: HashMap<[u8; 32], &str> =
            containers.iter().map(|c| (c.sha256, c.name.as_str())).collect();
        for &mesh_sha in oversized_meshes.keys() {
            if let Some(name) = name_by_sha.get(&mesh_sha) {
                if let Some(suf) = extract_rage_interface_suffix(name) {
                    if let Some(ps_list) = ps_by_suffix.get(&suf.to_ascii_lowercase()) {
                        for &ps_sha in ps_list {
                            pair_requests.push((mesh_sha, ps_sha));
                        }
                    }
                }
            }
        }
    }
    let linked_summary = if !pair_requests.is_empty() {
        let summary = link_mesh_pairs_parallel(
            &pair_requests,
            &containers,
            &oversized_meshes,
            &mut records,
            validator_dll.as_deref(),
            target_flags,
            view_heap_limit,
            raw_views_base,
            jobs,
        )
        .expect("link mesh pairs");
        println!(
            "Validated {} linked mesh PSOs (depth_only={}, ms_ps={}, oversized_ms_covered={}/{})",
            summary.depth_only + summary.ms_ps_pairs,
            summary.depth_only,
            summary.ms_ps_pairs,
            summary.covered_meshes.len(),
            oversized_mesh_total,
        );
        summary
    } else {
        LinkedMeshSummary {
            depth_only: 0,
            ms_ps_pairs: 0,
            covered_meshes: HashSet::new(),
        }
    };
    let linked_count = linked_summary.depth_only + linked_summary.ms_ps_pairs;
    let mut failures = failures.into_inner().unwrap();
    failures.sort_unstable_by_key(|(idx, _)| containers[*idx].sha256);

    records.sort_unstable_by(|a, b| a.stage.cmp(&b.stage).then_with(|| a.sha256.cmp(&b.sha256)));

    #[derive(Default)]
    struct StageDirectHeapStats {
        sfi0_direct_heap: usize,
        res_read: usize,
        res_buf_read: usize,
        res_tex_read: usize,
        res_uav: usize,
        res_buf_uav: usize,
        res_tex_uav: usize,
        sampler_heap: usize,
        any_title_direct: usize,
        table_or_mem_only: usize,
    }

    #[derive(Default)]
    struct StageTableAccessStats {
        tables: usize,
        classified: usize,
        dynamic_span: usize,
        dce_empty: usize,
        cbv: usize,
        buf_srv: usize,
        tex_srv: usize,
        buf_uav: usize,
        tex_uav: usize,
    }

    let mut by_stage: BTreeMap<u32, usize> = BTreeMap::new();
    let mut by_source: BTreeMap<String, usize> = BTreeMap::new();
    let mut feat_counts = [0usize; 27];
    let mut clean_no_special_by_stage: BTreeMap<u32, usize> = BTreeMap::new();
    let mut clean_without_mem_by_stage: BTreeMap<u32, usize> = BTreeMap::new();
    let mut direct_heap_by_stage: BTreeMap<u32, StageDirectHeapStats> = BTreeMap::new();
    let mut table_access_by_stage: BTreeMap<u32, StageTableAccessStats> = BTreeMap::new();
    let mut total_dxil_bytes: u64 = 0;

    for r in &records {
        *by_stage.entry(r.stage).or_default() += 1;
        *by_source.entry(r.source_file.clone()).or_default() += 1;
        total_dxil_bytes += r.dxil_size as u64;
        for bit in 0..feat_counts.len() {
            if (r.feature_mask & (1u32 << bit)) != 0 { feat_counts[bit] += 1; }
        }
        let dh = direct_heap_by_stage.entry(r.stage).or_default();
        let has_sfi0 = (r.feature_mask & FEAT_DIRECT_HEAP) != 0;
        let has_res_read = (r.feature_mask & FEAT_DIRECT_RESOURCE_HEAP_READ) != 0;
        let has_res_buf_read = (r.feature_mask & FEAT_DIRECT_RESOURCE_HEAP_BUFFER_READ) != 0;
        let has_res_tex_read = (r.feature_mask & FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_READ) != 0;
        let has_res_uav = (r.feature_mask & FEAT_DIRECT_RESOURCE_HEAP_UAV) != 0;
        let has_res_buf_uav = (r.feature_mask & FEAT_DIRECT_RESOURCE_HEAP_BUFFER_UAV) != 0;
        let has_res_tex_uav = (r.feature_mask & FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_UAV) != 0;
        let has_sampler = (r.feature_mask & FEAT_DIRECT_SAMPLER_HEAP) != 0;
        let has_any_direct = has_res_read || has_res_uav || has_sampler;
        if has_sfi0 { dh.sfi0_direct_heap += 1; }
        if has_res_read { dh.res_read += 1; }
        if has_res_buf_read { dh.res_buf_read += 1; }
        if has_res_tex_read { dh.res_tex_read += 1; }
        if has_res_uav { dh.res_uav += 1; }
        if has_res_buf_uav { dh.res_buf_uav += 1; }
        if has_res_tex_uav { dh.res_tex_uav += 1; }
        if has_sampler { dh.sampler_heap += 1; }
        if has_any_direct { dh.any_title_direct += 1; }
        if has_sfi0 && !has_any_direct { dh.table_or_mem_only += 1; }
        let ta = table_access_by_stage.entry(r.stage).or_default();
        for &(_, _, flags) in r.table_spans.values() {
            ta.tables += 1;
            let classified = (flags & TABLE_ACCESS_CLASSIFIED) != 0;
            if classified {
                ta.classified += 1;
                if (flags & TABLE_ACCESS_KIND_MASK) == 0 {
                    ta.dce_empty += 1;
                }
            }
            if (flags & TABLE_ACCESS_DYNAMIC_SPAN) != 0 { ta.dynamic_span += 1; }
            if (flags & TABLE_ACCESS_CBV) != 0 { ta.cbv += 1; }
            if (flags & TABLE_ACCESS_BUFFER_SRV) != 0 { ta.buf_srv += 1; }
            if (flags & TABLE_ACCESS_TEXTURE_SRV) != 0 { ta.tex_srv += 1; }
            if (flags & TABLE_ACCESS_BUFFER_UAV) != 0 { ta.buf_uav += 1; }
            if (flags & TABLE_ACCESS_TEXTURE_UAV) != 0 { ta.tex_uav += 1; }
        }
        let special_mask = FEAT_SLOT_STRIDES
            | FEAT_SLOT_TABLE_STRIDES
            | FEAT_SLOT_VIEW_ADDRESSES
            | FEAT_SLOT_MEMORY
            | FEAT_SPECIAL_USER_DATA;
        if (r.feature_mask & special_mask) == 0 {
            *clean_no_special_by_stage.entry(r.stage).or_default() += 1;
        }
        let heavy_mask = FEAT_SLOT_MEMORY | FEAT_SPECIAL_USER_DATA;
        if (r.feature_mask & heavy_mask) == 0 {
            *clean_without_mem_by_stage.entry(r.stage).or_default() += 1;
        }
    }

    if !filtered {
        fs::create_dir_all(&out_dir).expect("create out dir");
    }
    let pack_path = out_dir.join(&pack_name);
    let pack_parent = pack_path.parent().expect("pack output directory");
    if pack_parent.canonicalize().is_ok_and(|dir| out_dir.canonicalize().is_ok_and(|out| out == dir))
        && pack_path.file_name().is_some_and(|name| {
            ["summary.txt", "failures.tsv", "half_views.tsv"]
                .iter().any(|report| name.eq_ignore_ascii_case(std::ffi::OsStr::new(report)))
        })
    {
        eprintln!("ERROR: pack destination conflicts with an output report");
        std::process::exit(2);
    }
    // Oversized standalone mesh shaders can be recovered by validated linked
    // records. Explicit pairs still need both of their requested stages.
    let missing_shaders = failures.iter().filter(|(index, _)| {
        !linked_summary.covered_meshes.contains(&containers[*index].sha256)
    }).count();
    let missing_pairs = pair_requests[..explicit_pair_count].iter()
        .filter(|(mesh, pixel)| !has_mesh_pair(&records, mesh, pixel)).count();
    let incomplete = missing_shaders != 0 || missing_pairs != 0 || missing_filter_queries != 0;
    let can_publish = failed_inputs == 0 && !records.is_empty() && (!incomplete || allow_partial);
    let pack_layout = can_publish.then(|| pack::PackLayout::new(
        &records, target_flags, view_heap_limit, raw_views_base,
    ));
    let pack_bytes = pack_layout.as_ref().and_then(|layout| layout.as_ref().ok())
        .map_or(0, pack::PackLayout::size);
    let stage_name = |st: u32| match st {
        0 => "PS", 1 => "VS", 2 => "GS", 5 => "CS", 13 => "MS", _ => "OTHER",
    };

    let half_view_places: usize = records.iter().map(|r| r.half_views.len()).sum();
    if dump_half_views {
        let mut hv_tsv = String::from("sha256\tstage\tslot\tdword_offset\tsource\tsymbol\n");
        for r in &records {
            for &(slot, dword) in &r.half_views {
                let _ = writeln!(
                    &mut hv_tsv,
                    "{}\t{}\t{}\t{}\t{}\t{}",
                    hex_str(&r.sha256),
                    stage_name(r.stage),
                    slot,
                    dword,
                    r.source_file.replace(['\t', '\r', '\n'], " "),
                    r.name.replace(['\t', '\r', '\n'], " "),
                );
            }
        }
        fs::write(out_dir.join("half_views.tsv"), hv_tsv).expect("write half_views.tsv");
    }

    let mut report = String::new();
    let _ = writeln!(&mut report, "Offline Translated Shader Cache Summary");
    let _ = writeln!(&mut report, "=======================================");
    let _ = writeln!(&mut report, "Pack file         : {}{}", pack_path.display(),
        if pack_bytes == 0 { " (not published)" } else { "" });
    let _ = writeln!(&mut report, "Pack size         : {:.2} MiB ({} bytes)", pack_bytes as f64 / (1024.0 * 1024.0), pack_bytes);
    let _ = writeln!(&mut report,
        "Missing coverage  : input_files={failed_inputs}, requested_ids={missing_filter_queries}, shaders={missing_shaders}, explicit_pairs={missing_pairs}");
    let _ = writeln!(&mut report, "Raw DXIL total    : {:.2} MiB", total_dxil_bytes as f64 / (1024.0 * 1024.0));
    let _ = writeln!(&mut report, "Target settings   : max_wave={}, rdna={}, view_heap_limit={}, raw_views={}, half_views={}, bvh_empty_branch={}, hw_rt={}, shader_opt={} (wide={}, hoist={}), lds_mesh_free={}, face_lds_exempt={}/25, validated={}", max_wave, rdna, view_heap_limit, raw_views_base, half_views, bvh_empty_branch, hw_rt, active_shader_opt, opt_wide, opt_hoist, lds_mesh_free, face_matches.load(Ordering::Relaxed), validate);
    let _ = writeln!(&mut report, "Timing            : scan={:.2}s, translate={:.2}s ({} threads)", scan_secs, translate_secs, jobs);
    let _ = writeln!(&mut report, "Unique containers : {}", total_n);
    let _ = writeln!(&mut report, "Translated OK     : {} ({:.2}%)", standalone_count, (standalone_count as f64 * 100.0) / total_n.max(1) as f64);
    let _ = writeln!(
        &mut report,
        "Linked mesh PSOs  : {linked_count} (depth_only={}, ms_ps={}, oversized_ms_covered={}/{})",
        linked_summary.depth_only,
        linked_summary.ms_ps_pairs,
        linked_summary.covered_meshes.len(),
        oversized_mesh_total,
    );
    if half_views || half_view_places > 0 || dump_half_views {
        let tsv = if dump_half_views { " (see half_views.tsv)" } else { "" };
        let _ = writeln!(&mut report, "Half-view places  : {half_view_places}{tsv}");
    }
    let _ = writeln!(&mut report, "Pack entries      : {}", records.len());
    let _ = writeln!(&mut report, "Translate failed  : {}", fail_count.load(Ordering::Relaxed));
    let _ = writeln!(&mut report, "Validate failed   : {}", val_fail_count.load(Ordering::Relaxed));
    let _ = writeln!(&mut report, "\nBy Stage:");
    for (&st, &cnt) in &by_stage {
        let clean = clean_no_special_by_stage.get(&st).copied().unwrap_or(0);
        let no_mem = clean_without_mem_by_stage.get(&st).copied().unwrap_or(0);
        let _ = writeln!(
            &mut report,
            "  {:<5} total={:<6}  standard_only(no_strides/mem/other)={:<6}  without_mem/other={:<6}",
            stage_name(st), cnt, clean, no_mem
        );
    }
    let _ = writeln!(&mut report, "\nDirect Heap Classification By Stage:");
    for (&st, &cnt) in &by_stage {
        let empty = StageDirectHeapStats::default();
        let d = direct_heap_by_stage.get(&st).unwrap_or(&empty);
        let _ = writeln!(
            &mut report,
            "  {:<5} total={:<6}  sfi0_heap={:<6}  title_direct={:<6} (res_read={:<5} [res_buf_read={:<5} res_tex_read={:<5}] res_uav={:<5} [res_buf_uav={:<5} res_tex_uav={:<5}] sampler={:<5})  table_or_mem_only={:<6}",
            stage_name(st),
            cnt,
            d.sfi0_direct_heap,
            d.any_title_direct,
            d.res_read,
            d.res_buf_read,
            d.res_tex_read,
            d.res_uav,
            d.res_buf_uav,
            d.res_tex_uav,
            d.sampler_heap,
            d.table_or_mem_only
        );
    }
    let _ = writeln!(&mut report, "\nTable Access Classification By Stage:");
    for (&st, &cnt) in &by_stage {
        let empty = StageTableAccessStats::default();
        let t = table_access_by_stage.get(&st).unwrap_or(&empty);
        let _ = writeln!(
            &mut report,
            "  {:<5} shaders={:<6} tables={:<6} classified={:<6} dynamic={:<5} dce_empty={:<5} (cbv={:<5} buf_srv={:<5} tex_srv={:<5} buf_uav={:<5} tex_uav={:<5})",
            stage_name(st),
            cnt,
            t.tables,
            t.classified,
            t.dynamic_span,
            t.dce_empty,
            t.cbv,
            t.buf_srv,
            t.tex_srv,
            t.buf_uav,
            t.tex_uav
        );
    }
    let _ = writeln!(&mut report, "\nBy Source File:");
    for (src, cnt) in &by_source {
        let _ = writeln!(&mut report, "  {:<36} {}", src, cnt);
    }
    let feat_names = [
        "SLOT_STRIDES (t255)",
        "SLOT_TABLE_STRIDES (t252)",
        "SLOT_MEMORY/FAULTS (t254/u253)",
        "SPECIAL_USER_DATA (Other>=0x100)",
        "ROOT_INDEXED_VIEWS",
        "DIRECT_HEAP_INDEXING (SFI0)",
        "STATIC_SAMPLERS",
        "ROOT_DESCRIPTORS (cbv/srv/uav<251)",
        "WAVE_OPS (SFI0)",
        "HALF_VIEWS (16-bit typed SRV/UAV)",
        "BVH_EMPTY_BRANCH (USER_BVH_EMPTY)",
        "PRECISE_DIRECT_HEAP_CLASS",
        "DIRECT_RESOURCE_HEAP_READ",
        "DIRECT_RESOURCE_HEAP_UAV",
        "DIRECT_SAMPLER_HEAP",
        "DIRECT_RESOURCE_HEAP_BUFFER_READ",
        "DIRECT_RESOURCE_HEAP_TEXTURE_READ",
        "DIRECT_RESOURCE_HEAP_BUFFER_UAV",
        "DIRECT_RESOURCE_HEAP_TEXTURE_UAV",
        "SLOT_VIEW_ADDRESSES (t251)",
        "HW_RT_RAYQUERY (t230..t241)",
        "SLOT_MEMORY_READ_ONLY",
        "HW_RT_TRIANGLE_POSITIONS (t218..t229)",
        "HW_RT_DYNAMIC_TLAS (t217)",
        "UAV_WRITE_KINDS",
        "BUFFER_UAV_WRITE",
        "TEXTURE_UAV_WRITE",
    ];
    let _ = writeln!(&mut report, "\nFeature Mask Counts (across {} translated shaders):", records.len());
    for (bit, name) in feat_names.iter().enumerate() {
        let _ = writeln!(&mut report, "  bit{:<2} {:<38} {}", bit, name, feat_counts[bit]);
    }
    let _ = writeln!(&mut report, "\nSample Translated Shaders (first 5 per stage):");
    for st in [5u32, 1u32, 2u32, 0u32, 13u32] {
        let mut shown = 0usize;
        for r in records.iter().filter(|r| r.stage == st) {
            if shown >= 5 { break; }
            let _ = writeln!(
                &mut report,
                "  {} sha256={} dxbc16={} feat=0x{:05x} dxil={}B src={}:{}",
                stage_name(st), hex_str(&r.sha256), hex_str(&r.dxbc_hash), r.feature_mask, r.dxil_size, r.source_file, r.name
            );
            shown += 1;
        }
    }
    let mut failure_counts = BTreeMap::new();
    let mut failure_report = String::from("sha256\tsource\tsymbol\treason\n");
    for (idx, reason) in &failures {
        let c = &containers[*idx];
        let _ = writeln!(
            &mut failure_report,
            "{}\t{}\t{}\t{}",
            hex_str(&c.sha256),
            c.source_file.replace(['\t', '\r', '\n'], " "),
            c.name.replace(['\t', '\r', '\n'], " "),
            reason.replace(['\t', '\r', '\n'], " "),
        );
        let (count, _) = failure_counts
            .entry(reason)
            .or_insert_with(|| (0, format!("{}:{}", c.source_file, c.name)));
        *count += 1;
    }
    fs::write(out_dir.join("failures.tsv"), failure_report).expect("write failures.tsv");
    if !failure_counts.is_empty() {
        let mut sorted_fail: Vec<_> = failure_counts.into_iter().collect();
        sorted_fail.sort_by(|a, b| b.1.0.cmp(&a.1.0));
        let _ = writeln!(&mut report, "\nTop Failure Reasons (up to 25):");
        for (reason, (cnt, ex)) in sorted_fail.into_iter().take(25) {
            let _ = writeln!(&mut report, "  {:>5}x  {}  (e.g. {})", cnt, reason, ex);
        }
    }

    fs::write(out_dir.join("summary.txt"), &report).expect("write summary.txt");
    println!("\n{report}");
    // All diagnostics have landed before this final operation can replace the
    // destination. Failed generation or reporting leaves the old pack intact.
    let Some(pack_layout) = pack_layout else {
        if records.is_empty() {
            eprintln!("ERROR: no valid shader records; existing pack was not modified");
        } else if failed_inputs != 0 {
            eprintln!("ERROR: input read failed; existing pack was not modified");
        } else {
            eprintln!("ERROR: incomplete translation; use --allow-partial with a new output path to retain a candidate");
        }
        std::process::exit(1);
    };
    publish_translation(&pack_path, pack_layout, &records, filtered, incomplete)
}

#[cfg(test)]
mod tests {
    use super::*;
    use victory_shader::emit::DirectHeapUsage;

    #[test]
    fn sha256_covers_both_padding_lengths() {
        let input: Vec<u8> = (0..120).collect();
        for (length, expected) in [
            (55, "463eb28e72f82e0a96c0a4cc53690c571281131f672aa229e0d45ae59b598b59"),
            (56, "da2ae4d6b36748f2a318f23e7ab1dfdf45acdc9d049bd80e59de82a60895f562"),
            (64, "fdeab9acf3710362bd2658cdc9a29e8f9c757fcf9811603a8c447cd1d9151108"),
            (120, "f52b23db1fbb6ded89ef42a23ce0c8922c45f25c50b568a93bf1c075420bbb7c"),
        ] {
            assert_eq!(hex_str(&sha256(&input[..length])), expected, "input length {length}");
        }
    }

    fn dummy_host_shader(half_views: Vec<(u8, u32)>) -> HostShader {
        HostShader {
            stage: HwStage::Cs,
            dxil: vec![0x44, 0x58, 0x42, 0x43, 1, 2, 3, 4],
            user_data: Vec::new(),
            samplers: Vec::new(),
            static_samplers: Vec::new(),
            root_cbvs: Vec::new(),
            root_srvs: Vec::new(),
            root_uavs: Vec::new(),
            root_indexed_views: Vec::new(),
            half_views,
            direct_heap: DirectHeapUsage::default(),
            table_access: BTreeMap::new(),
            table_spans: Default::default(),
        tlas_bindings: Vec::new(),
        hw_rt_ray_query: false,
        slot_memory_read_only: false,
        raw_uav_tail_masks: Default::default(),
        uav_writes: None,
        }
    }

    #[test]
    fn encode_pcsh_record_keeps_v2_when_half_views_empty() {
        let shader = dummy_host_shader(Vec::new());
        let (mask, bytes) = encode_pcsh_record(
            [0x11; 32],
            [0x22; 16],
            (32u32 << 8)
                | TARGET_FLAG_VALIDATED
                | TARGET_FLAG_PRECISE_DIRECT_HEAP
                | TARGET_FLAG_RESOURCE_KIND_CLASS,
            999_999,
            0,
            &shader,
        );
        assert!(shader.table_spans.is_empty());
        assert_eq!(mask & FEAT_HALF_VIEWS, 0);
        assert_ne!(mask & FEAT_PRECISE_DIRECT_HEAP_CLASS, 0);
        assert_eq!(
            mask & DIRECT_HEAP_CLASS_BITS,
            0
        );
        assert_eq!(&bytes[0..4], PCSH_MAGIC);
        assert_eq!(u32_le(&bytes, 4), Some(PCSH_RECORD_VERSION));
        assert_eq!(u32_le(&bytes, 52), Some(shader.dxil.len() as u32));
        assert_eq!(bytes.len(), 108 + shader.dxil.len());
    }

    #[test]
    fn encode_pcsh_record_preserves_precise_uav_write_kinds() {
        let mut shader = dummy_host_shader(Vec::new());
        for (proof, expected) in [
            (None, 0),
            (Some(0), FEAT_UAV_WRITE_KINDS),
            (Some(UAV_WRITE_BUFFER), FEAT_UAV_WRITE_KINDS | FEAT_BUFFER_UAV_WRITE),
            (Some(UAV_WRITE_TEXTURE), FEAT_UAV_WRITE_KINDS | FEAT_TEXTURE_UAV_WRITE),
            (Some(UAV_WRITE_BUFFER | UAV_WRITE_TEXTURE),
                FEAT_UAV_WRITE_KINDS | FEAT_BUFFER_UAV_WRITE | FEAT_TEXTURE_UAV_WRITE),
        ] {
            shader.uav_writes = proof;
            let (mask, bytes) = encode_pcsh_record([0; 32], [0; 16], 32 << 8, 999_999, 0, &shader);
            let write_bits = FEAT_UAV_WRITE_KINDS | FEAT_BUFFER_UAV_WRITE | FEAT_TEXTURE_UAV_WRITE;
            assert_eq!(mask & write_bits, expected);
            assert_eq!(u32_le(&bytes, 4), Some(PCSH_RECORD_VERSION));
            assert_eq!(u32_le(&bytes, 104), Some(mask));
        }
    }

    #[test]
    fn encode_pcsh_record_emits_canonical_v3_trailer_for_half_views() {
        let shader = dummy_host_shader(vec![(4, 24), (1, 0), (4, 8), (1, 0)]);
        let (mask, bytes) = encode_pcsh_record(
            [0xAA; 32],
            [0xBB; 16],
            (32u32 << 8) | TARGET_FLAG_VALIDATED | TARGET_FLAG_HALF_VIEWS,
            999_999,
            0,
            &shader,
        );
        assert_ne!(mask & FEAT_HALF_VIEWS, 0);
        assert_eq!(u32_le(&bytes, 4), Some(PCSH_HALF_VIEWS_RECORD_VERSION));
        let trailer = &bytes[108 + shader.dxil.len()..];
        let expected: Vec<u8> = [
            0u32.to_le_bytes().as_slice(),
            3u32.to_le_bytes().as_slice(),
            &[1, 0, 0, 0],
            0u32.to_le_bytes().as_slice(),
            &[4, 0, 0, 0],
            8u32.to_le_bytes().as_slice(),
            &[4, 0, 0, 0],
            24u32.to_le_bytes().as_slice(),
        ]
        .concat();
        assert_eq!(trailer, expected.as_slice());
    }

    #[test]
    fn encode_pcsh_record_marks_bvh_empty_branch_metadata() {
        let mut shader = dummy_host_shader(Vec::new());
        shader.user_data.push(victory_shader::emit::UserData {
            index: 0,
            slot: 0,
            root: RootType::Other(USER_BVH_EMPTY),
            dword: 0,
        });
        let (mask, bytes) = encode_pcsh_record(
            [0x33; 32],
            [0x44; 16],
            (32u32 << 8) | TARGET_FLAG_VALIDATED | TARGET_FLAG_BVH_EMPTY_BRANCH,
            999_999,
            0,
            &shader,
        );
        assert_ne!(mask & FEAT_SPECIAL_USER_DATA, 0);
        assert_ne!(mask & FEAT_BVH_EMPTY_BRANCH, 0);
        assert_eq!(u32_le(&bytes, 4), Some(PCSH_RECORD_VERSION));
        assert_eq!(u32_le(&bytes, 104), Some(mask));
    }

    #[test]
    fn encode_pcsh_record_marks_paired_rt_geometry_binding() {
        let mut shader = dummy_host_shader(Vec::new());
        let slot = SLOT_TLAS_BASE + 3;
        shader.root_srvs = vec![SLOT_RT_GEOMETRY_BASE + 3, slot];
        shader.tlas_bindings = vec![(slot, 2, 8)];
        shader.user_data.push(victory_shader::emit::UserData {
            index: 0,
            slot,
            root: RootType::Other(USER_RT_GEOMETRY_HEAP_BASE),
            dword: 0,
        });
        let (mask, bytes) = encode_pcsh_record(
            [0x8c; 32],
            [0x01; 16],
            (32u32 << 8) | TARGET_FLAG_VALIDATED | TARGET_FLAG_HW_RT_RAYQUERY,
            499_999,
            500_000,
            &shader,
        );
        assert_ne!(mask & FEAT_HW_RT_TRIANGLE_POSITIONS, 0);
        assert_ne!(mask & FEAT_HW_RT_RAYQUERY, 0);
        assert_eq!(mask & FEAT_ROOT_DESCRIPTORS, 0);
        assert_eq!(u32_le(&bytes, 4), Some(PCSH_HWRT_RECORD_VERSION));
        assert_eq!(u32_le(&bytes, 104), Some(mask));
    }

    #[test]
    fn encode_pcsh_record_keeps_dynamic_tlas_in_v2() {
        let mut shader = dummy_host_shader(Vec::new());
        shader.root_srvs = vec![SLOT_DYNAMIC_TLAS, SLOT_VIEW_ADDRESSES];
        shader.direct_heap.dynamic_tlas_geometry = true;

        // A one-chunk DXBC fixture supplies the resource-heap SFI0 flag.
        shader.dxil.resize(52, 0);
        shader.dxil[20..24].copy_from_slice(&1u32.to_le_bytes());
        shader.dxil[24..28].copy_from_slice(&52u32.to_le_bytes());
        shader.dxil[28..32].copy_from_slice(&1u32.to_le_bytes());
        shader.dxil[32..36].copy_from_slice(&36u32.to_le_bytes());
        shader.dxil[36..40].copy_from_slice(b"SFI0");
        shader.dxil[40..44].copy_from_slice(&8u32.to_le_bytes());
        shader.dxil[44..52].copy_from_slice(&SFI0_RESOURCE_DESCRIPTOR_HEAP_INDEXING.to_le_bytes());

        let (mask, bytes) = encode_pcsh_record(
            [0x8d; 32],
            [0x02; 16],
            (32u32 << 8) | TARGET_FLAG_VALIDATED | TARGET_FLAG_HW_RT_RAYQUERY,
            499_999,
            500_000,
            &shader,
        );
        let expected = FEAT_HW_RT_DYNAMIC_TLAS | FEAT_SLOT_VIEW_ADDRESSES | FEAT_DIRECT_HEAP
            | FEAT_HW_RT_TRIANGLE_POSITIONS | FEAT_PRECISE_DIRECT_HEAP_CLASS;
        assert_eq!(mask, expected);
        assert_eq!(u32_le(&bytes, 4), Some(PCSH_RECORD_VERSION));
        assert_eq!(u32_le(&bytes, 104), Some(mask));
    }

    #[test]
    fn resolve_raw_views_settings_validates_and_adjusts_heap_limit() {
        assert_eq!(resolve_raw_views_settings(0, 999_999, false), Ok((999_999, 0)));
        assert_eq!(resolve_raw_views_settings(500_000, 999_999, false), Ok((499_999, 500_000)));
        assert_eq!(resolve_raw_views_settings(1 << 21, 999_999, false), Ok(((1 << 21) - 1, 1 << 21)));
        assert_eq!(resolve_raw_views_settings(500_000, 499_999, true), Ok((499_999, 500_000)));
        assert!(resolve_raw_views_settings(500_000, 999_999, true).is_err());
        assert!(resolve_raw_views_settings(500_000, 500_000, true).is_err());
        assert!(resolve_raw_views_settings((1u32 << 30) + 1, 999_999, false).is_err());
    }

    #[test]
    fn extract_rage_interface_suffix_parses_wrapped_symbols() {
        assert_eq!(
            extract_rage_interface_suffix("MS_VS_TransformSkinD_NoDeform_34f92402_Wrapped"),
            Some("34f92402")
        );
        assert_eq!(extract_rage_interface_suffix("raw@0x1234"), None);
        assert_eq!(extract_rage_interface_suffix("PS_Short_1234_Wrapped"), None);
    }

    const S_ENDPGM: u32 = 0xBF81_0000;

    const fn s_mov_b32(sdst: u8, src0: u8) -> u32 {
        0xBE80_0000 | (sdst as u32) << 16 | 0x03 << 8 | src0 as u32
    }

    const fn s_cmp_eq_u32(src0: u8, src1: u8) -> u32 {
        0xBF06_0000 | (src1 as u32) << 8 | src0 as u32
    }

    const fn s_cselect_b32(sdst: u8, src0: u8, src1: u8) -> u32 {
        0x8000_0000 | (0x0A << 23) | ((sdst as u32 & 0x7F) << 16) | ((src1 as u32) << 8) | src0 as u32
    }

    const fn s_cbranch_scc1(simm16: i16) -> u32 {
        0xBF85_0000 | (simm16 as u16 as u32)
    }

    const fn s_branch(simm16: i16) -> u32 {
        0xBF82_0000 | (simm16 as u16 as u32)
    }

    const fn s_load_dwordx4(dst: u8, base: u8, byte_off: u32) -> [u32; 2] {
        [
            0x3D << 26 | 0x02 << 18 | (dst as u32) << 6 | (base as u32 >> 1),
            (125 << 25) | (byte_off & 0x1F_FFFF),
        ]
    }

    const fn s_load_dwordx8(dst: u8, base: u8, byte_off: u32) -> [u32; 2] {
        [
            0x3D << 26 | 0x03 << 18 | (dst as u32) << 6 | (base as u32 >> 1),
            (125 << 25) | (byte_off & 0x1F_FFFF),
        ]
    }

    const fn v_mov_b32(vdst: u8, src0: u16) -> u32 {
        0x7E00_0000 | (vdst as u32) << 17 | (0x001 << 9) | (src0 as u32 & 0x1FF)
    }

    const fn buffer_load_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
        [
            0x38 << 26 | 0x0C << 18 | (byte_off as u32 & 0xFFF),
            0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
        ]
    }

    const fn buffer_store_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
        [
            0x38 << 26 | 0x1C << 18 | (byte_off as u32 & 0xFFF),
            0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
        ]
    }

    const fn buffer_atomic_add(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
        [
            0x38 << 26 | 0x32 << 18 | (byte_off as u32 & 0xFFF),
            0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
        ]
    }

    const fn s_buffer_load_dword(dst: u8, srsrc: u8, byte_off: u32) -> [u32; 2] {
        [
            0x3D << 26 | 0x08 << 18 | (dst as u32) << 6 | (srsrc as u32 >> 1),
            (125 << 25) | (byte_off & 0x1F_FFFF),
        ]
    }

    const fn image_load_2d(vdata: u8, vaddr: u8, srsrc: u8) -> [u32; 2] {
        [
            0xF000_1108,
            (((srsrc as u32 >> 2) & 0x1F) << 16) | ((vdata as u32) << 8) | (vaddr as u32),
        ]
    }

    const fn image_store_2d(vdata: u8, vaddr: u8, srsrc: u8) -> [u32; 2] {
        [
            0xF020_1F08,
            (((srsrc as u32 >> 2) & 0x1F) << 16) | ((vdata as u32) << 8) | (vaddr as u32),
        ]
    }

    fn root_param(root: RootType, user_data: u8, sgprs: u32, slot: u8) -> victory_shader::RootParam {
        victory_shader::RootParam {
            root,
            table_offset_dwords: 0,
            sgprs,
            base_register: 0,
            user_data,
            slot,
        }
    }

    fn used_table(
        kind: ResourceType,
        table_offset_dwords: u32,
        dwords: u8,
        user_data: u8,
        slot: u8,
    ) -> victory_shader::UsedResource {
        victory_shader::UsedResource {
            kind,
            root: RootType::Table,
            table_offset_dwords,
            lower_bound: 0,
            stride: 0,
            dwords,
            user_data,
            slot,
        }
    }

    fn translate_synthetic_cs(
        words: &[u32],
        layout: Vec<victory_shader::RootParam>,
        used: Vec<victory_shader::UsedResource>,
        user_sgprs: u32,
    ) -> (NativeProgram, HostShader) {
        let native = NativeProgram {
            stage: HwStage::Cs,
            wave64: false,
            vgprs: 32,
            layout,
            used,
            io: victory_shader::native::StageIo::Cs(victory_shader::native::ComputeIo {
                rsrc2: user_sgprs << 1,
                threads: [32, 1, 1],
            }),
            code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let p = victory_shader::spill::build(&native).expect("spill::build");
        let st = victory_shader::structure::structure(&p).expect("structure");
        let res = victory_shader::resource::track(&p, &native.layout, native.stage, Some(&st))
            .expect("resource::track");
        let io = victory_shader::io::raise(&p, &native).expect("io::raise");
        let empty = Container {
            digest: [0; 16],
            version: (1, 0),
            parts: Vec::new(),
        };
        let shader = emit::emit(&empty, &native, &p, &st, &io, &res).expect("emit");
        (native, shader)
    }

    const DIRECT_HEAP_CLASS_BITS: u32 = FEAT_DIRECT_RESOURCE_HEAP_READ
        | FEAT_DIRECT_RESOURCE_HEAP_UAV
        | FEAT_DIRECT_SAMPLER_HEAP
        | FEAT_DIRECT_RESOURCE_HEAP_BUFFER_READ
        | FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_READ
        | FEAT_DIRECT_RESOURCE_HEAP_BUFFER_UAV
        | FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_UAV;

    #[test]
    fn feature_mask_table_only_srv_and_uav_sets_bit5_and_bit11_only() {
        let mut words = Vec::new();
        words.push(s_mov_b32(2, 0));
        words.push(s_mov_b32(3, 0x80));
        words.extend(s_load_dwordx4(8, 2, 0));
        words.extend(s_load_dwordx4(12, 2, 32));
        words.extend(buffer_load_dword(0, 8, 0));
        words.extend(buffer_store_dword(0, 12, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![root_param(RootType::Table, 0, 1, 0)],
            vec![
                used_table(ResourceType::Srv, 0, 4, 0, 0),
                used_table(ResourceType::Uav, 8, 4, 0, 0),
            ],
            1,
        );
        let mask = compute_feature_mask(&shader);
        assert_eq!(
            mask & (FEAT_DIRECT_HEAP | FEAT_PRECISE_DIRECT_HEAP_CLASS | DIRECT_HEAP_CLASS_BITS),
            FEAT_DIRECT_HEAP | FEAT_PRECISE_DIRECT_HEAP_CLASS
        );
    }

    #[test]
    fn feature_mask_resource_heap_srv_read_sets_bit12_only() {
        let mut words = vec![
            s_mov_b32(2, 0),
            s_mov_b32(3, 0x80),
            s_mov_b32(4, 1),
            s_mov_b32(5, 0x80),
        ];
        words.extend(s_load_dwordx4(8, 2, 0));
        words.extend(s_load_dwordx4(12, 4, 0));
        words.extend(buffer_load_dword(0, 8, 0));
        words.extend(buffer_store_dword(0, 12, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::ResourceHeap, 0, 1, 0),
                root_param(RootType::Table, 1, 1, 1),
            ],
            vec![used_table(ResourceType::Uav, 0, 4, 1, 1)],
            2,
        );
        let mask = compute_feature_mask(&shader);
        assert_ne!(mask & FEAT_DIRECT_HEAP, 0);
        assert_ne!(mask & FEAT_PRECISE_DIRECT_HEAP_CLASS, 0);
        assert_eq!(
            mask & DIRECT_HEAP_CLASS_BITS,
            FEAT_DIRECT_RESOURCE_HEAP_READ | FEAT_DIRECT_RESOURCE_HEAP_BUFFER_READ
        );
    }

    #[test]
    fn feature_mask_resource_heap_texture_read_sets_bits_12_and_16_only() {
        let mut words = vec![
            s_mov_b32(2, 0),
            s_mov_b32(3, 0x80),
            s_mov_b32(4, 1),
            s_mov_b32(5, 0x80),
        ];
        words.extend(s_load_dwordx8(8, 2, 0));
        words.extend(s_load_dwordx4(16, 4, 0));
        words.push(v_mov_b32(2, 0x80));
        words.push(v_mov_b32(3, 0x80));
        words.extend(image_load_2d(0, 2, 8));
        words.extend(buffer_store_dword(0, 16, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::ResourceHeap, 0, 1, 0),
                root_param(RootType::Table, 1, 1, 1),
            ],
            vec![used_table(ResourceType::Uav, 0, 4, 1, 1)],
            2,
        );
        let mask = compute_feature_mask(&shader);
        assert_ne!(mask & FEAT_DIRECT_HEAP, 0);
        assert_ne!(mask & FEAT_PRECISE_DIRECT_HEAP_CLASS, 0);
        assert_eq!(
            mask & DIRECT_HEAP_CLASS_BITS,
            FEAT_DIRECT_RESOURCE_HEAP_READ | FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_READ
        );
    }

    #[test]
    fn feature_mask_resource_heap_uav_store_and_atomic_set_bit13() {
        for use_atomic in [false, true] {
            let mut words = Vec::new();
            words.push(s_mov_b32(2, 0));
            words.push(s_mov_b32(3, 0x80));
            words.extend(s_load_dwordx4(8, 2, 0));
            words.push(v_mov_b32(0, 0x81));
            if use_atomic {
                words.extend(buffer_atomic_add(0, 8, 0));
            } else {
                words.extend(buffer_store_dword(0, 8, 0));
            }
            words.push(S_ENDPGM);

            let (_, shader) = translate_synthetic_cs(
                &words,
                vec![root_param(RootType::ResourceHeap, 0, 1, 0)],
                Vec::new(),
                1,
            );
            let mask = compute_feature_mask(&shader);
            assert_ne!(mask & FEAT_DIRECT_HEAP, 0);
            assert_ne!(mask & FEAT_PRECISE_DIRECT_HEAP_CLASS, 0);
            assert_eq!(
                mask & DIRECT_HEAP_CLASS_BITS,
                FEAT_DIRECT_RESOURCE_HEAP_UAV | FEAT_DIRECT_RESOURCE_HEAP_BUFFER_UAV
            );
        }
    }

    #[test]
    fn feature_mask_resource_heap_texture_uav_store_sets_bits_13_and_18_only() {
        let mut words = vec![s_mov_b32(2, 0), s_mov_b32(3, 0x80)];
        words.extend(s_load_dwordx8(8, 2, 0));
        words.push(v_mov_b32(0, 0x81));
        words.push(v_mov_b32(1, 0x81));
        words.push(v_mov_b32(2, 0x81));
        words.push(v_mov_b32(3, 0x81));
        words.push(v_mov_b32(4, 0x80));
        words.push(v_mov_b32(5, 0x80));
        words.extend(image_store_2d(0, 4, 8));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![root_param(RootType::ResourceHeap, 0, 1, 0)],
            Vec::new(),
            1,
        );
        let mask = compute_feature_mask(&shader);
        assert_ne!(mask & FEAT_DIRECT_HEAP, 0);
        assert_ne!(mask & FEAT_PRECISE_DIRECT_HEAP_CLASS, 0);
        assert_eq!(
            mask & DIRECT_HEAP_CLASS_BITS,
            FEAT_DIRECT_RESOURCE_HEAP_UAV | FEAT_DIRECT_RESOURCE_HEAP_TEXTURE_UAV
        );
    }

    #[test]
    fn feature_mask_sampler_heap_sets_bit14_only() {
        let mut words = vec![
            s_mov_b32(4, 0),
            s_mov_b32(5, 0x80),
            s_mov_b32(6, 1),
            s_mov_b32(7, 0x80),
        ];
        words.extend(s_load_dwordx8(12, 4, 0));
        words.extend(s_load_dwordx4(8, 6, 0));
        words.extend(s_load_dwordx4(20, 4, 64));
        words.push(v_mov_b32(2, 0x80));
        words.push(v_mov_b32(3, 0x80));
        words.extend([0xF09C_0F08, 0x0043_0C02]); // image_sample_lz
        words.extend(buffer_store_dword(12, 20, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::Table, 0, 1, 0),
                root_param(RootType::SamplerHeap, 1, 1, 1),
            ],
            vec![
                used_table(ResourceType::Srv, 0, 8, 0, 0),
                used_table(ResourceType::Uav, 16, 4, 0, 0),
            ],
            2,
        );
        let mask = compute_feature_mask(&shader);
        assert_ne!(mask & FEAT_DIRECT_HEAP, 0);
        assert_ne!(mask & FEAT_PRECISE_DIRECT_HEAP_CLASS, 0);
        assert_eq!(mask & DIRECT_HEAP_CLASS_BITS, FEAT_DIRECT_SAMPLER_HEAP);
    }

    #[test]
    fn feature_mask_mixed_table_and_resource_heap_select_and_phi_preserve_bits() {
        // Select case (bit 12)
        let mut sel_words = vec![
            s_mov_b32(4, 1),
            s_mov_b32(5, 0x80),
            s_mov_b32(6, 2),
            s_mov_b32(7, 0x80),
        ];
        sel_words.extend(s_load_dwordx4(8, 4, 0));
        sel_words.extend(s_load_dwordx4(12, 6, 0));
        sel_words.extend(s_load_dwordx4(20, 4, 32));
        sel_words.push(s_cmp_eq_u32(0, 0x80));
        for k in 0..4u8 {
            sel_words.push(s_cselect_b32(16 + k, 8 + k, 12 + k));
        }
        sel_words.extend(buffer_load_dword(0, 16, 0));
        sel_words.extend(buffer_store_dword(0, 20, 0));
        sel_words.push(S_ENDPGM);

        let (_, sel_shader) = translate_synthetic_cs(
            &sel_words,
            vec![
                root_param(RootType::Constants, 0, 1, 0),
                root_param(RootType::Table, 1, 1, 1),
                root_param(RootType::ResourceHeap, 2, 1, 2),
            ],
            vec![
                used_table(ResourceType::Srv, 0, 4, 1, 1),
                used_table(ResourceType::Uav, 8, 4, 1, 1),
            ],
            3,
        );
        assert_eq!(
            compute_feature_mask(&sel_shader) & DIRECT_HEAP_CLASS_BITS,
            FEAT_DIRECT_RESOURCE_HEAP_READ | FEAT_DIRECT_RESOURCE_HEAP_BUFFER_READ
        );

        // Phi case (bit 13)
        let mut phi_words = vec![
            s_mov_b32(4, 1),
            s_mov_b32(5, 0x80),
            s_mov_b32(6, 2),
            s_mov_b32(7, 0x80),
            s_cmp_eq_u32(0, 0x80),
            s_cbranch_scc1(3),
        ];
        phi_words.extend(s_load_dwordx4(8, 4, 0));
        phi_words.push(s_branch(2));
        phi_words.extend(s_load_dwordx4(8, 6, 0));
        phi_words.push(v_mov_b32(0, 0x81));
        phi_words.extend(buffer_store_dword(0, 8, 0));
        phi_words.push(S_ENDPGM);

        let (_, phi_shader) = translate_synthetic_cs(
            &phi_words,
            vec![
                root_param(RootType::Constants, 0, 1, 0),
                root_param(RootType::Table, 1, 1, 1),
                root_param(RootType::ResourceHeap, 2, 1, 2),
            ],
            vec![used_table(ResourceType::Uav, 0, 4, 1, 1)],
            3,
        );
        assert_eq!(
            compute_feature_mask(&phi_shader) & DIRECT_HEAP_CLASS_BITS,
            FEAT_DIRECT_RESOURCE_HEAP_UAV | FEAT_DIRECT_RESOURCE_HEAP_BUFFER_UAV
        );
    }

    #[test]
    fn feature_mask_dead_resource_heap_branch_clears_bits_12_and_13() {
        let mut words = vec![
            s_mov_b32(4, 0),
            s_mov_b32(5, 0x80),
            s_mov_b32(6, 1),
            s_mov_b32(7, 0x80),
            s_cmp_eq_u32(0x80, 0x80),
            s_cbranch_scc1(7),
        ];
        words.extend(s_load_dwordx4(8, 6, 0));
        words.extend(buffer_load_dword(0, 8, 0));
        words.extend(buffer_store_dword(0, 8, 0));
        words.push(s_branch(5));
        words.extend(s_load_dwordx4(12, 4, 0));
        words.push(v_mov_b32(1, 0x81));
        words.extend(buffer_store_dword(1, 12, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::Table, 0, 1, 0),
                root_param(RootType::ResourceHeap, 1, 1, 1),
            ],
            vec![used_table(ResourceType::Uav, 0, 4, 0, 0)],
            2,
        );
        let mask = compute_feature_mask(&shader);
        assert_eq!(
            mask & (FEAT_DIRECT_HEAP | FEAT_PRECISE_DIRECT_HEAP_CLASS | DIRECT_HEAP_CLASS_BITS),
            FEAT_DIRECT_HEAP | FEAT_PRECISE_DIRECT_HEAP_CLASS
        );
    }

    #[test]
    fn feature_mask_slot_memory_read_only_distinguishes_page_writes() {
        let mut body = vec![s_mov_b32(4, 2), s_mov_b32(5, 0x80)];
        body.extend(s_load_dwordx4(8, 4, 0));
        body.extend([v_mov_b32(2, 0), v_mov_b32(3, 1)]);
        body.extend([0xDC30_8000, 0x007D_0002]); // global_load_dword v0, v[2:3], off
        body.extend(buffer_store_dword(0, 8, 0));
        let checked = FEAT_SLOT_MEMORY
            | FEAT_SLOT_MEMORY_READ_ONLY
            | FEAT_DIRECT_HEAP
            | FEAT_PRECISE_DIRECT_HEAP_CLASS
            | DIRECT_HEAP_CLASS_BITS;
        let base = FEAT_SLOT_MEMORY | FEAT_DIRECT_HEAP | FEAT_PRECISE_DIRECT_HEAP_CLASS;
        for (write, expected) in [
            (None, base | FEAT_SLOT_MEMORY_READ_ONLY),
            (Some(0xDC70_8000), base), // global_store_dword v[2:3], v0, off
            (Some(0xDCC8_8000), base), // global_atomic_add v[2:3], v0, off
        ] {
            let mut words = body.clone();
            if let Some(op) = write {
                words.extend([op, 0x007D_0002]);
            }
            words.push(S_ENDPGM);
            let (_, shader) = translate_synthetic_cs(
                &words,
                vec![
                    root_param(RootType::Constants, 0, 2, 0),
                    root_param(RootType::Table, 2, 1, 1),
                ],
                vec![used_table(ResourceType::Uav, 0, 4, 2, 1)],
                3,
            );
            assert!(shader.root_uavs.contains(&SLOT_FAULTS));
            assert_eq!(compute_feature_mask(&shader) & checked, expected, "{write:08x?}");
        }
    }

    #[test]
    fn feature_mask_slot_memory_read_only_excludes_spilled_root_uav_stores() {
        // Use the structure builder's spilled-table sequence from spill.rs:
        // s[0:1] points to user data, with the root UAV address at byte 0
        // and the output table pointer at byte 8. Each lane copies a dword
        // to the regular output UAV. With writeback, it also writes the
        // corresponding entry in a second block of the root UAV.
        let mut body = vec![
            0x8703_FF01, 0x0000_00FF, // s_and_b32 s3, s1, 0xff
            s_mov_b32(2, 0),          // s_mov_b32 s2, s0
            0xF404_0201, 0xFA00_0000, // s_load_dwordx2 s[8:9], s[2:3], 0
            s_mov_b32(10, 0xC1),      // s_mov_b32 s10, -1
            s_mov_b32(11, 0xFF), 0x1101_4FAC, // raw buffer descriptor word 3
            0xF400_0101, 0xFA00_0008, // s_load_dword s4, s[2:3], 8
            s_mov_b32(5, 0x80),       // s_mov_b32 s5, 0
            0x3404_0082,              // v_lshlrev_b32 v2, 2, v0 (lane byte offset)
        ];
        body.extend(s_load_dwordx4(12, 4, 0));
        let lane_offset = |[op, args]: [u32; 2]| [op | (1 << 12), args | 2]; // offen v2
        body.extend(lane_offset(buffer_load_dword(1, 8, 0)));
        body.extend(lane_offset(buffer_store_dword(1, 12, 0)));

        for writeback in [false, true] {
            let mut words = body.clone();
            if writeback {
                words.extend(lane_offset(buffer_store_dword(1, 8, 32 * 4)));
            }
            words.push(S_ENDPGM);
            let (_, shader) = translate_synthetic_cs(
                &words,
                vec![
                    root_param(RootType::Descriptor, 16, 2, 0),
                    root_param(RootType::Table, 18, 1, 1),
                ],
                vec![
                    victory_shader::UsedResource {
                        kind: ResourceType::Uav,
                        root: RootType::Descriptor,
                        table_offset_dwords: 0,
                        lower_bound: 0,
                        stride: 0,
                        dwords: 2,
                        user_data: 16,
                        slot: 0,
                    },
                    used_table(ResourceType::Uav, 0, 4, 18, 1),
                ],
                2,
            );
            assert!(shader.user_data.iter().any(|u| {
                u.slot == 0
                    && u.root == RootType::Other(victory_shader::emit::USER_ROOT_ADDRESS)
            }));
            let mask = compute_feature_mask(&shader);
            assert_ne!(mask & FEAT_SLOT_MEMORY, 0);
            assert_eq!(mask & FEAT_SLOT_MEMORY_READ_ONLY != 0, !writeback);
        }
    }

    #[test]
    fn pcsh_bounded_table_raw_tail_proof_covers_dword_atomics_and_excludes_narrow_stores() {
        let mut body = vec![s_mov_b32(4, 0), s_mov_b32(5, 0x80)];
        body.extend(s_load_dwordx4(8, 4, 0));
        body.push(v_mov_b32(1, 0x81));
        body.extend(buffer_atomic_add(1, 8, 0));
        body.extend(buffer_atomic_add(1, 8, 4));
        for (narrow, expected) in [(false, 0b11), (true, 0)] {
            let mut words = body.clone();
            if narrow {
                // buffer_store_short v1, s[8:11], offset:16
                words.extend([0x38 << 26 | 0x1A << 18 | 16, 0x8002_0100]);
            }
            words.push(S_ENDPGM);
            let (_, shader) = translate_synthetic_cs(
                &words,
                vec![root_param(RootType::Table, 0, 1, 0)],
                vec![used_table(ResourceType::Uav, 0, 4, 0, 0)],
                1,
            );
            assert_eq!(shader.raw_uav_tail_masks.get(&0).copied().unwrap_or(0), expected);
            for enabled in [false, true] {
                let mut flags = (32u32 << 8) | TARGET_FLAG_RESOURCE_KIND_CLASS;
                if enabled {
                    flags |= TARGET_FLAG_RAW_TAIL_PROOF;
                }
                let (_, bytes) = encode_pcsh_record(
                    [0; 32], [0; 16], flags, 499_999, 500_000, &shader,
                );
                let trailer = &bytes[bytes.len() - 8..];
                assert_eq!(trailer[3], if enabled { expected } else { 0 });
            }
        }
    }

    #[test]
    fn compute_table_spans_marks_source_fetched_on_table_dynamic() {
        // Per-lane `global_load_dwordx4` waterfall over Table slot 0 (`Source::Fetched`),
        // plus a static Table slot 2 UAV so we verify only slot 0 is dropped as dynamic.
        let words: &[u32] = &[
            0xBE84_0300, // s_mov_b32 s4, s0 (dynamic table slot 0)
            0xBE85_0380, // s_mov_b32 s5, 0
            0xBE86_0301, // s_mov_b32 s6, s1 (sampler table slot 1)
            0xBE87_0380, // s_mov_b32 s7, 0
            0xBE9A_0302, // s_mov_b32 s26, s2 (static table slot 2)
            0xBE9B_0380, // s_mov_b32 s27, 0
            0x3402_0085, // v_lshlrev_b32 v1, 5, v0
            0xDC38_8000, 0x0404_0001, // global_load_dwordx4 v[4:7], v1, s[4:5]
            0xDC38_8010, 0x0804_0001, // global_load_dwordx4 v[8:11], v1, s[4:5] offset:16
            0xF408_0203, 0xFA00_0000, // s_load_dwordx4 s[8:11], s[6:7], 0x0
            0xF408_070D, 0xFA00_0000, // s_load_dwordx4 s[28:31], s[26:27], 0x0
            0x7E04_0D00, // v_cvt_f32_u32 v2, v0
            0x7E06_0302, // v_mov_b32 v3, v2
            0xBF8C_0070, // s_waitcnt vmcnt(0) lgkmcnt(0)
            0xBE94_037E, // s_mov_b32 s20, exec_lo
            0x7E18_0504, // v_readfirstlane_b32 s12, v4
            0x7E1A_0505, // v_readfirstlane_b32 s13, v5
            0x7E1C_0506, // v_readfirstlane_b32 s14, v6
            0x7E1E_0507, // v_readfirstlane_b32 s15, v7
            0x7E20_0508, // v_readfirstlane_b32 s16, v8
            0x7E22_0509, // v_readfirstlane_b32 s17, v9
            0x7E24_050A, // v_readfirstlane_b32 s18, v10
            0x7E26_050B, // v_readfirstlane_b32 s19, v11
            0xD4E2_0015, 0x0002_080C, // v_cmp_eq_u64_e64 s21, s[12:13], v[4:5]
            0xD4E2_0016, 0x0002_0C0E, // v_cmp_eq_u64_e64 s22, s[14:15], v[6:7]
            0x8715_1615, // s_and_b32 s21, s21, s22
            0xD4E2_0016, 0x0002_1010, // v_cmp_eq_u64_e64 s22, s[16:17], v[8:9]
            0x8715_1615, // s_and_b32 s21, s21, s22
            0xD4E2_0016, 0x0002_1412, // v_cmp_eq_u64_e64 s22, s[18:19], v[10:11]
            0x8715_1615, // s_and_b32 s21, s21, s22
            0xBE95_3C15, // s_and_saveexec_b32 s21, s21
            0xBF80_0000, // s_nop 0
            0xF09C_0F08, 0x0043_0C02, // image_sample_lz v[12:15], v[2:3], s[12:19], s[8:11]
            0xBF8C_3F70, // s_waitcnt vmcnt(0)
            0x897E_157E, // s_xor_b32 exec_lo, exec_lo, s21
            0xBF89_FFE6, // s_cbranch_execnz -> readfirstlane loop
            0xBEFE_0314, // s_mov_b32 exec_lo, s20
            0xE070_0000, 0x8007_0C00, // buffer_store_dword v12, off, s[28:31], 0
            S_ENDPGM,
        ];
        let (program, shader) = translate_synthetic_cs(
            words,
            vec![
                root_param(RootType::Table, 0, 1, 0),
                root_param(RootType::Table, 1, 1, 1),
                root_param(RootType::Table, 2, 1, 2),
            ],
            vec![
                // Seed `program.used` with an incomplete static span for slot 0 to verify
                // `Source::Fetched` overrides it by marking slot 0 dynamic.
                used_table(ResourceType::Srv, 0, 8, 0, 0),
                used_table(ResourceType::Sampler, 0, 4, 1, 1),
                used_table(ResourceType::Uav, 0, 4, 2, 2),
            ],
            3,
        );
        let spans = &shader.table_spans;
        let ir_prog = victory_shader::spill::build(&program).expect("spill::build");
        let st = victory_shader::structure::structure(&ir_prog).expect("structure");
        let res = victory_shader::resource::track(&ir_prog, &program.layout, program.stage, Some(&st))
            .expect("resource::track");
        assert!(
            res.descriptors.iter().any(|d| d.source.leaves().iter().any(|l| matches!(l, Source::Fetched { .. }))),
            "test program must contain a Source::Fetched descriptor leaf"
        );
        assert_eq!(
            spans.get(&0),
            Some(&(
                0,
                false,
                TABLE_ACCESS_DYNAMIC_SPAN | TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_TEXTURE_SRV
            )),
            "Source::Fetched table slot 0 must emit span=0 with dynamic + texture SRV access flags"
        );
        assert!(!spans.contains_key(&1), "sampler-only table slot 1 must be excluded");
        assert_eq!(
            spans.get(&2),
            Some(&(1, false, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_UAV)),
            "static table slot 2 must retain span=1 and buffer UAV access flags"
        );
    }

    #[test]
    fn compute_table_spans_and_trailer_encode_buffer_texture_cbv_and_dce_tables() {
        // Slot 0: static texture SRV (span 1)
        // Slot 1: static CBV (span 1)
        // Slot 2: static buffer UAV (span 2, descriptor at byte 32)
        // Slot 3: resource table whose handle is in a provably dead branch (DCE-cleared -> CLASSIFIED only)
        let mut words = vec![
            s_mov_b32(4, 0),  // Table 0
            s_mov_b32(5, 0x80),
            s_mov_b32(6, 1),  // Table 1
            s_mov_b32(7, 0x80),
            s_mov_b32(8, 2),  // Table 2
            s_mov_b32(9, 0x80),
            s_mov_b32(10, 3), // Table 3 (dead arm only)
            s_mov_b32(11, 0x80),
            s_cmp_eq_u32(0x80, 0x80),
            s_cbranch_scc1(4), // skip 4 words of dead Table 3 load + store
        ];
        words.extend(s_load_dwordx4(28, 10, 0)); // 2 words (dead)
        words.extend(buffer_store_dword(0, 28, 0)); // 2 words (dead)
        words.extend(s_load_dwordx8(12, 4, 0)); // Table 0 texture SRV
        words.extend(s_load_dwordx4(20, 6, 0)); // Table 1 CBV
        words.extend(s_load_dwordx4(24, 8, 32)); // Table 2 buffer UAV at offset 32 -> span 2
        words.extend(s_buffer_load_dword(32, 20, 0));
        words.push(v_mov_b32(2, 32));
        words.push(v_mov_b32(3, 0x80));
        words.extend(image_load_2d(0, 2, 12));
        words.extend(buffer_store_dword(0, 24, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::Table, 0, 1, 0),
                root_param(RootType::Table, 1, 1, 1),
                root_param(RootType::Table, 2, 1, 2),
                root_param(RootType::Table, 3, 1, 3),
            ],
            vec![
                used_table(ResourceType::Srv, 0, 8, 0, 0),
                used_table(ResourceType::Cbv, 0, 4, 1, 1),
                used_table(ResourceType::Uav, 8, 4, 2, 2),
                used_table(ResourceType::Uav, 0, 4, 3, 3),
            ],
            4,
        );
        let spans = &shader.table_spans;
        assert_eq!(
            spans.get(&0),
            Some(&(1, false, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_TEXTURE_SRV))
        );
        assert_eq!(
            spans.get(&1),
            Some(&(1, true, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_CBV))
        );
        assert_eq!(
            spans.get(&2),
            Some(&(2, false, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_UAV))
        );
        assert_eq!(
            spans.get(&3),
            Some(&(1, false, TABLE_ACCESS_CLASSIFIED)),
            "DCE-eliminated table slot 3 must be classified with 0 resource access bits"
        );

        // Verify exact 8-byte trailer layout: [slot, has_cbv, access_flags, 0] + span.to_le_bytes()
        let (_, bytes_v2) = encode_pcsh_record(
            [0x77; 32],
            [0x88; 16],
            (32u32 << 8)
                | TARGET_FLAG_VALIDATED
                | TARGET_FLAG_PRECISE_DIRECT_HEAP
                | TARGET_FLAG_RESOURCE_KIND_CLASS,
            999_999,
            0,
            &shader,
        );
        assert_eq!(u32_le(&bytes_v2, 4), Some(PCSH_RECORD_VERSION));
        let trailer_v2 = &bytes_v2[bytes_v2.len() - spans.len() * 8..];
        let expected_entries: Vec<u8> = [
            &[0, 0, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_TEXTURE_SRV, 0][..],
            &1u32.to_le_bytes(),
            &[1, 1, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_CBV, 0],
            &1u32.to_le_bytes(),
            &[2, 0, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_UAV, 0],
            &2u32.to_le_bytes(),
            &[3, 0, TABLE_ACCESS_CLASSIFIED, 0],
            &1u32.to_le_bytes(),
        ]
        .concat();
        assert_eq!(trailer_v2, expected_entries.as_slice());

        // Also verify v3 record layout with half_views preserves the exact table_spans entries.
        let mut shader_v3 = shader.clone();
        shader_v3.half_views = vec![(2, 8)];
        let (_, bytes_v3) = encode_pcsh_record(
            [0x77; 32],
            [0x88; 16],
            (32u32 << 8)
                | TARGET_FLAG_VALIDATED
                | TARGET_FLAG_HALF_VIEWS
                | TARGET_FLAG_PRECISE_DIRECT_HEAP
                | TARGET_FLAG_RESOURCE_KIND_CLASS,
            999_999,
            0,
            &shader_v3,
        );
        assert_eq!(u32_le(&bytes_v3, 4), Some(PCSH_HALF_VIEWS_RECORD_VERSION));
        let trailer_v3 = &bytes_v3[bytes_v3.len() - (8 + (spans.len() + 1) * 8)..];
        let expected_v3: Vec<u8> = [
            &(spans.len() as u32).to_le_bytes()[..],
            &1u32.to_le_bytes(),
            expected_entries.as_slice(),
            &[2, 0, 0, 0],
            &8u32.to_le_bytes(),
        ]
        .concat();
        assert_eq!(trailer_v3, expected_v3.as_slice());
    }

    #[test]
    fn compute_table_spans_and_trailer_encode_root_indexed_dynamic_table() {
        // s0 = root constant index, s1 = dynamic Table slot 1 (CBV), s2 = static Table slot 2 (buffer UAV)
        let mut words = vec![
            0x8F06_8500, // s_lshl_b32 s6, s0, 5
            s_mov_b32(4, 1),
            s_mov_b32(5, 0x80),
            s_mov_b32(8, 2),
            s_mov_b32(9, 0x80),
            // s_load_dwordx4 s[12:15], s[4:5], s6 (dynamic offset -> root_indexed_views + addr.dynamic)
            0x3D << 26 | 0x02 << 18 | (12u32) << 6 | (4u32 >> 1),
            6u32 << 25,
        ];
        words.extend(s_load_dwordx4(16, 8, 0)); // static Table 2 buffer UAV
        words.extend(s_buffer_load_dword(20, 12, 0)); // CBV load from dynamic Table 1
        words.push(v_mov_b32(0, 20));
        words.extend(buffer_store_dword(0, 16, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::Constants, 0, 1, 0),
                root_param(RootType::Table, 1, 1, 1),
                root_param(RootType::Table, 2, 1, 2),
            ],
            vec![
                used_table(ResourceType::Cbv, 0, 4, 1, 1),
                used_table(ResourceType::Uav, 0, 4, 2, 2),
            ],
            3,
        );
        assert!(!shader.root_indexed_views.is_empty());
        let spans = &shader.table_spans;
        assert_eq!(
            spans.get(&1),
            Some(&(
                0,
                true,
                TABLE_ACCESS_DYNAMIC_SPAN | TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_CBV
            )),
            "root-indexed dynamic CBV table must emit span=0 with has_cbv=true and DYNAMIC|CLASSIFIED|CBV"
        );
        assert_eq!(
            spans.get(&2),
            Some(&(1, false, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_UAV))
        );

        let (_, bytes) = encode_pcsh_record(
            [0x99; 32],
            [0xAA; 16],
            (32u32 << 8)
                | TARGET_FLAG_VALIDATED
                | TARGET_FLAG_PRECISE_DIRECT_HEAP
                | TARGET_FLAG_RESOURCE_KIND_CLASS,
            999_999,
            0,
            &shader,
        );
        let trailer = &bytes[bytes.len() - spans.len() * 8..];
        let expected: Vec<u8> = [
            &[
                1,
                1,
                TABLE_ACCESS_DYNAMIC_SPAN | TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_CBV,
                0,
            ][..],
            &0u32.to_le_bytes(),
            &[2, 0, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_UAV, 0],
            &1u32.to_le_bytes(),
        ]
        .concat();
        assert_eq!(trailer, expected.as_slice());
    }

    #[test]
    fn feature_mask_slot_view_addresses_sets_bit19_without_root_descriptors() {
        let mut words = Vec::new();
        // s0 = ResourceHeap, s1 = dynamic slot index, s2 = output UAV table
        words.push(0x8000_0000 | (0x1E << 23) | (4 << 16) | ((0x80 + 5) << 8) | 1); // s_lshl_b32 s4, s1, 5
        words.push(0x8000_0000 | (4 << 16) | (4 << 8) | 0); // s_add_u32 s4, s0, s4
        words.push(s_mov_b32(5, 0x80)); // s_mov_b32 s5, 0
        words.extend(s_load_dwordx4(8, 4, 0));
        words.push(s_mov_b32(6, 2));
        words.push(s_mov_b32(7, 0x80));
        words.extend(s_load_dwordx4(12, 6, 0));
        words.push(0xBF8C_0070); // s_waitcnt 0
        words.push(v_mov_b32(4, 8));
        words.extend(buffer_store_dword(4, 12, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::ResourceHeap, 0, 1, 0),
                root_param(RootType::Constants, 1, 1, 1),
                root_param(RootType::Table, 2, 1, 2),
            ],
            vec![used_table(ResourceType::Uav, 0, 4, 2, 2)],
            3,
        );
        assert!(shader.root_srvs.contains(&SLOT_VIEW_ADDRESSES));
        let mask = compute_feature_mask(&shader);
        assert_ne!(
            mask & FEAT_SLOT_VIEW_ADDRESSES,
            0,
            "FEAT_SLOT_VIEW_ADDRESSES (bit 19) must be set, mask={mask:#x}"
        );
        assert_eq!(
            mask & FEAT_ROOT_DESCRIPTORS,
            0,
            "synthetic t251 must not set FEAT_ROOT_DESCRIPTORS, mask={mask:#x}"
        );
    }

    #[test]
    fn compute_table_spans_marks_dynamic_view_address_table_dynamic_buffer_srv() {
        let mut words = Vec::new();
        // s0 = Table (slot 3), s1 = dynamic slot index, s2 = output UAV table (slot 2)
        words.push(0x8000_0000 | (0x1E << 23) | (4 << 16) | ((0x80 + 5) << 8) | 1); // s_lshl_b32 s4, s1, 5
        words.push(0x8000_0000 | (4 << 16) | (4 << 8) | 0); // s_add_u32 s4, s0, s4
        words.push(s_mov_b32(5, 0x80)); // s_mov_b32 s5, 0
        words.extend(s_load_dwordx4(8, 4, 0));
        words.push(s_mov_b32(6, 2));
        words.push(s_mov_b32(7, 0x80));
        words.extend(s_load_dwordx4(12, 6, 0));
        words.push(0xBF8C_0070); // s_waitcnt 0
        words.push(v_mov_b32(4, 8));
        words.extend(buffer_store_dword(4, 12, 0));
        words.push(S_ENDPGM);

        let (_, shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::Table, 0, 1, 3),
                root_param(RootType::Constants, 1, 1, 1),
                root_param(RootType::Table, 2, 1, 2),
            ],
            vec![
                used_table(ResourceType::Srv, 0, 4, 0, 3),
                used_table(ResourceType::Uav, 0, 4, 2, 2),
            ],
            3,
        );
        let mask = compute_feature_mask(&shader);
        assert_ne!(mask & FEAT_SLOT_VIEW_ADDRESSES, 0);
        assert_eq!(mask & FEAT_ROOT_DESCRIPTORS, 0);

        let spans = &shader.table_spans;
        assert_eq!(
            spans.get(&3),
            Some(&(
                0,
                false,
                TABLE_ACCESS_DYNAMIC_SPAN | TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_SRV
            )),
            "dynamic Table view-address read must emit dynamic buffer-SRV span, spans={spans:?}"
        );
        assert_eq!(
            spans.get(&2),
            Some(&(1, false, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_UAV)),
            "output UAV table span must remain exact, spans={spans:?}"
        );
    }

    #[test]
    fn encode_pcsh_record_emits_v4_for_hw_rt_tlas_bindings() {
        for with_half_views in [false, true] {
            let half_views = if with_half_views {
                vec![(2u8, 16u32), (1u8, 8u32)]
            } else {
                Vec::new()
            };
            let mut shader = dummy_host_shader(half_views);
            shader.root_srvs = vec![SLOT_TLAS_BASE, SLOT_TLAS_BASE + 1, SLOT_MEMORY];
            shader.tlas_bindings = vec![(SLOT_TLAS_BASE + 1, 1, 24), (SLOT_TLAS_BASE, 1, 8)];
            shader.hw_rt_ray_query = true;

            shader.table_spans.insert(1, (4, false, TABLE_ACCESS_CLASSIFIED | TABLE_ACCESS_BUFFER_SRV));

            let (mask, bytes) = encode_pcsh_record(
                [0xAA; 32],
                [0xBB; 16],
                (32u32 << 8)
                    | TARGET_FLAG_VALIDATED
                    | TARGET_FLAG_PRECISE_DIRECT_HEAP
                    | TARGET_FLAG_RESOURCE_KIND_CLASS
                    | TARGET_FLAG_HW_RT_RAYQUERY,
                499_999,
                500_000,
                &shader,
            );
            assert_eq!(u32_le(&bytes, 4), Some(PCSH_HWRT_RECORD_VERSION));
            assert_ne!(mask & FEAT_HW_RT_RAYQUERY, 0);
            assert_eq!(mask & FEAT_ROOT_DESCRIPTORS, 0);
            assert_eq!((mask & FEAT_HALF_VIEWS) != 0, with_half_views);

            // Header (108) + root_srvs (3) + pad (1) + dxil (8) = 120.
            let trailer = &bytes[120..];
            let expected_hv = if with_half_views { 2usize } else { 0usize };
            assert_eq!(trailer.len(), 16 + (1 + expected_hv + 2) * 8);
            assert_eq!(u32_le(trailer, 0), Some(1));
            assert_eq!(u32_le(trailer, 4), Some(expected_hv as u32));
            assert_eq!(u32_le(trailer, 8), Some(2));
            assert_eq!(u32_le(trailer, 12), Some(0));

            let tlas_off = 16 + (1 + expected_hv) * 8;
            assert_eq!(&trailer[tlas_off..tlas_off + 4], &[SLOT_TLAS_BASE, 1, 0, 0]);
            assert_eq!(u32_le(trailer, tlas_off + 4), Some(8));
            assert_eq!(
                &trailer[tlas_off + 8..tlas_off + 12],
                &[SLOT_TLAS_BASE + 1, 1, 0, 0]
            );
            assert_eq!(u32_le(trailer, tlas_off + 12), Some(24));
        }
    }

    #[test]
    fn image_sample_lz_o_3d_a16_extracts_signed_z_offset() {
        let mut words = vec![
            s_mov_b32(4, 0),
            s_mov_b32(5, 0x80),
            s_mov_b32(6, 1),
            s_mov_b32(7, 0x80),
        ];
        words.extend(s_load_dwordx8(12, 4, 0)); // 3D texture SRV
        words.extend(s_load_dwordx4(8, 6, 0)); // sampler
        words.extend(s_load_dwordx4(20, 4, 64)); // output UAV
        // v2 = packed signed 6-bit offsets: x = +1 (0x01), y = -2 (0x3E), z = -3 (0x3D)
        words.push(v_mov_b32(2, 255));
        words.push(0x003D_3E01);
        words.push(v_mov_b32(3, 0x80)); // a16 u, v = 0.0h
        words.push(v_mov_b32(4, 0x80)); // a16 w = 0.0h
        // image_sample_lz_o (op=0x37), dim=2 (3D), dmask=0xF, a16=1, ssamp=s8, srsrc=s12, vdata=v12, vaddr=v2
        let w0 = 0xF000_0000 | (0x37 << 18) | (0xF << 8) | (2 << 3);
        let w1 = (1u32 << 30) | ((8u32 >> 2) << 21) | ((12u32 >> 2) << 16) | (12u32 << 8) | 2u32;
        words.extend([w0, w1]);
        words.extend(buffer_store_dword(12, 20, 0));
        words.push(S_ENDPGM);

        let (_, mut shader) = translate_synthetic_cs(
            &words,
            vec![
                root_param(RootType::Table, 0, 1, 0),
                root_param(RootType::SamplerHeap, 1, 1, 1),
            ],
            vec![
                used_table(ResourceType::Srv, 0, 8, 0, 0),
                used_table(ResourceType::Uav, 16, 4, 0, 0),
            ],
            2,
        );
        let mut validator = Validator::load(None).expect("dxil.dll validator");
        validator
            .validate(&mut shader.dxil)
            .expect("3D a16 image_sample_lz_o with Z offset must pass dxil.dll validation");
    }
}
