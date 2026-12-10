//! Typed buffer loads that move 16-bit halves without the d16 form: a
//! format load of whole dwords whose result the program reads only one
//! half of, as a half float, moves 16-bit integers, like a d16 access
//! ([`super::super::HostShader::half_views`]).

use rustc_hash::FxHashMap;
use std::collections::HashSet;

use super::{Fields, Inst, Lower, Operand, Program, Reg, Role, RootType, Source, Value};

const HALF: u8 = 1;
const WHOLE: u8 = 2;

/// Terminal operand uses reachable from each value, including through phis.
/// Writes that retain a masked-off lane's old contents are not operand uses.
#[derive(Default)]
pub(super) struct HalfUses(FxHashMap<Value, u8>);

impl HalfUses {
    fn build(program: &Program) -> Self {
        let mut uses = FxHashMap::<Value, u8>::default();
        let mut phi_sources = FxHashMap::<Value, &[Value]>::default();
        for block in &program.blocks {
            for phi in &block.phis {
                phi_sources.insert(phi.value, &phi.args);
            }
            for inst in &block.insts {
                if inst.reads.is_empty() {
                    continue;
                }
                let operands = crate::ir::operand_reads(program, inst);
                for &(reg, value) in &inst.reads {
                    if !operands.contains(&reg) {
                        continue;
                    }
                    let half = match (&inst.fields, inst.name()) {
                        (Fields::Valu(_), "v_cvt_f32_f16") => true,
                        (Fields::Valu(v), "v_fma_mix_f32" | "v_fma_mixlo_f16" | "v_fma_mixhi_f16") => {
                            !v.src.iter().enumerate().any(|(k, op)| {
                                matches!(*op, Operand::Vector { reg: input, .. } if reg == Reg::V(input))
                                    && v.opsel_hi >> k & 1 == 0
                            })
                        }
                        _ => false,
                    };
                    *uses.entry(value).or_default() |= if half { HALF } else { WHOLE };
                }
            }
        }
        // Walk from real reads back through their phi inputs. A flag crosses
        // a phi input at most once, even for cyclic loop-carried values.
        let mut pending: Vec<_> = uses.iter().map(|(&value, &flags)| (value, flags)).collect();
        while let Some((value, flags)) = pending.pop() {
            if let Some(inputs) = phi_sources.get(&value) {
                for &input in *inputs {
                    let entry = uses.entry(input).or_default();
                    let added = flags & !*entry;
                    if added != 0 {
                        *entry |= added;
                        pending.push((input, added));
                    }
                }
            }
        }
        Self(uses)
    }
}

impl<'a> Lower<'a> {
    /// Whether `inst` is a format load of whole dwords (not d16) whose
    /// results are used and each use reads just one half as a float.
    pub(super) fn format_load_read_as_halves(&self, inst: &Inst) -> bool {
        let Fields::Buffer {
            data: Some(Operand::Vector { reg, .. }),
            ..
        } = inst.fields
        else {
            return false;
        };
        let name = inst.name();
        let count = match name
            .strip_prefix("buffer_load_format_")
            .or(name.strip_prefix("tbuffer_load_format_"))
        {
            Some("x") => 1,
            Some("xy") => 2,
            Some("xyz") => 3,
            Some("xyzw") => 4,
            _ => return false,
        };
        let uses = self.half_uses.get_or_init(|| HalfUses::build(self.x.p));
        (0..count).all(|k| {
            inst.write(Reg::V(reg + k))
                .is_some_and(|v| uses.0.get(&v) == Some(&HALF))
        })
    }

    /// The table places ([`Self::table_place`]) every access through which
    /// moves halves: a d16 access, or a format load read only as halves
    /// ([`Self::format_load_read_as_halves`]). A place the program reaches
    /// otherwise too is left out (a format load of numbers beside one of
    /// halves, a raw or scalar load, a descriptor chosen by control flow),
    /// and so is every place of a table the program also picks from at run
    /// time: what the program makes of such a view is not halves alone.
    pub(super) fn places_read_as_halves(&self) -> std::collections::BTreeSet<(u8, u32)> {
        let mut halves = std::collections::BTreeSet::new();
        let mut other = std::collections::BTreeSet::new();
        let mut picked = HashSet::new();
        for d in &self.x.res.descriptors {
            if d.role == Role::Sampler {
                continue;
            }
            let inst = self
                .x
                .p
                .blocks
                .get(d.site.0)
                .and_then(|b| b.insts.get(d.site.1));
            let half = matches!(d.source, Source::Loaded { .. })
                && inst.is_some_and(|i| {
                    (i.name().starts_with("buffer_") && i.name().contains("_format_d16_"))
                        || self.format_load_read_as_halves(i)
                });
            for leaf in d.source.leaves() {
                let Source::Loaded { load, .. } = leaf else {
                    continue;
                };
                let Some(a) = self.scalar.get(load) else {
                    continue;
                };
                if a.dynamic.is_some() {
                    if let Some(rp) = self.x.native.layout.get(a.param)
                        && rp.root == RootType::Table
                    {
                        picked.insert(rp.slot);
                    }
                } else if let Some(place) = self.table_place(leaf) {
                    if half {
                        halves.insert(place);
                    } else {
                        other.insert(place);
                    }
                }
            }
        }
        halves.retain(|p| !other.contains(p) && !picked.contains(&p.0));
        halves
    }
}
