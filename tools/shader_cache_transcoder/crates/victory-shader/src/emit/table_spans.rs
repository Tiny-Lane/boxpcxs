//! PCSH descriptor-table extents and surviving access kinds.

use super::{
    HostShader, TABLE_ACCESS_BUFFER_SRV, TABLE_ACCESS_BUFFER_UAV, TABLE_ACCESS_CBV,
    TABLE_ACCESS_CLASSIFIED, TABLE_ACCESS_DYNAMIC_SPAN, TABLE_ACCESS_TEXTURE_SRV,
    TABLE_ACCESS_TEXTURE_UAV,
};
use crate::gfx10::Fields;
use crate::ir;
use crate::native::{NativeProgram, ResourceType, RootType};
use crate::resource::{Resources, Role, Source};
use std::collections::{BTreeMap, HashSet};

pub const TABLE_ACCESS_KIND_MASK: u8 = TABLE_ACCESS_CBV
    | TABLE_ACCESS_BUFFER_SRV
    | TABLE_ACCESS_TEXTURE_SRV
    | TABLE_ACCESS_BUFFER_UAV
    | TABLE_ACCESS_TEXTURE_UAV;

/// Per-table `(span_descriptors, has_cbv, access_flags)` keyed by root parameter slot.
pub type TableSpanMap = BTreeMap<u8, (u32, bool, u8)>;

/// Computes `(span_descriptors, has_cbv, access_flags)` for each live non-sampler
/// `RootType::Table` slot.
///
/// - Static bounded tables emit `span > 0` with `TABLE_ACCESS_CLASSIFIED | live_kinds`.
/// - Dynamic / unbounded tables (`root_indexed_views`, `Source::Fetched`,
///   `addr.dynamic.is_some()`, or unknown static bound) emit `span = 0` with
///   `TABLE_ACCESS_DYNAMIC_SPAN | TABLE_ACCESS_CLASSIFIED | live_kinds`.
/// - Resource tables whose handles were all eliminated by DCE emit
///   `TABLE_ACCESS_CLASSIFIED` with 0 resource-kind bits.
/// - Sampler-only tables are excluded; opaque/untracked tables fail closed by omission.
pub(super) fn compute_table_spans(
    shader: &HostShader,
    program: &NativeProgram,
    ir_prog: &ir::Program,
    res: &Resources,
) -> TableSpanMap {
    let live_table_slots: HashSet<u8> = shader
        .user_data
        .iter()
        .filter(|u| u.root == RootType::Table)
        .map(|u| u.slot)
        .collect();
    if live_table_slots.is_empty() {
        return BTreeMap::new();
    }

    let mut static_spans = BTreeMap::<u8, (u32, bool)>::new();
    let mut resource_slots = HashSet::<u8>::new();
    let mut dynamic_slots = HashSet::<u8>::new();
    for riv in &shader.root_indexed_views {
        if live_table_slots.contains(&riv.table_slot) {
            resource_slots.insert(riv.table_slot);
            dynamic_slots.insert(riv.table_slot);
        }
    }

    for (&slot, &flags) in &shader.table_access {
        if (flags & TABLE_ACCESS_KIND_MASK) != 0 && live_table_slots.contains(&slot) {
            resource_slots.insert(slot);
        }
    }

    for used in program.used.iter().filter(|u| u.root == RootType::Table) {
        if used.kind == ResourceType::Sampler || !live_table_slots.contains(&used.slot) {
            continue;
        }
        resource_slots.insert(used.slot);
        let entry = static_spans.entry(used.slot).or_default();
        let last_dword = used.table_offset_dwords.saturating_add(
            u32::from(used.dwords).saturating_sub(1),
        );
        entry.0 = entry.0.max(last_dword / 8 + 1);
        entry.1 |= used.kind == ResourceType::Cbv;
    }

    for desc in &res.descriptors {
        if desc.role != Role::Resource {
            continue;
        }
        for leaf in desc.source.leaves() {
            // Handle both uniform (`Loaded`) and per-lane (`Fetched`) loads so a
            // per-lane table fetch marks the slot dynamic instead of leaving an
            // incomplete static span.
            let (Source::Loaded { load, first } | Source::Fetched { load, first }) = *leaf else {
                continue;
            };
            let Ok(idx) = res.scalar.binary_search_by_key(&load, |(site, _)| *site) else {
                continue;
            };
            let addr = res.scalar[idx].1;
            let Some(param) = program.layout.get(addr.param) else {
                continue;
            };
            if param.root != RootType::Table || !live_table_slots.contains(&param.slot) {
                continue;
            }
            resource_slots.insert(param.slot);
            if matches!(*leaf, Source::Fetched { .. }) || addr.dynamic.is_some() {
                dynamic_slots.insert(param.slot);
                continue;
            }
            let byte_start = addr.offset.wrapping_add(u32::from(first) * 4);
            let slot_end = byte_start / 32 + 1;
            let entry = static_spans.entry(param.slot).or_default();
            entry.0 = entry.0.max(slot_end);
        }
    }

    // Inspect scalar/flat loads for known resource tables so sized-only or
    // unused-descriptor `getDimensions` queries cannot miss a dynamic index
    // or higher static offset.
    for &(site, addr) in &res.scalar {
        let Some(param) = program.layout.get(addr.param) else {
            continue;
        };
        if param.root != RootType::Table || !resource_slots.contains(&param.slot) {
            continue;
        }
        let inst = &ir_prog.blocks[site.0].insts[site.1];
        if matches!(inst.fields, Fields::Flat { .. }) || addr.dynamic.is_some() {
            dynamic_slots.insert(param.slot);
            continue;
        }
        let slot_end = addr.offset / 32 + 1;
        let entry = static_spans.entry(param.slot).or_default();
        entry.0 = entry.0.max(slot_end);
    }

    let mut out = TableSpanMap::new();
    let mut sorted_live: Vec<u8> = live_table_slots.into_iter().collect();
    sorted_live.sort_unstable();
    for slot in sorted_live {
        if !resource_slots.contains(&slot) {
            // Either sampler-only (excluded) or opaque/untracked (fail closed by omission).
            continue;
        }
        let live_kinds = shader.table_access.get(&slot).copied().unwrap_or(0) & TABLE_ACCESS_KIND_MASK;
        let (static_span, used_has_cbv) = static_spans.get(&slot).copied().unwrap_or((0, false));
        let is_dynamic = dynamic_slots.contains(&slot) || static_span == 0;
        let (span, access_flags) = if is_dynamic {
            (0, TABLE_ACCESS_DYNAMIC_SPAN | TABLE_ACCESS_CLASSIFIED | live_kinds)
        } else {
            (static_span, TABLE_ACCESS_CLASSIFIED | live_kinds)
        };
        let has_cbv = used_has_cbv || (access_flags & TABLE_ACCESS_CBV) != 0;
        out.insert(slot, (span, has_cbv, access_flags));
    }
    out
}
