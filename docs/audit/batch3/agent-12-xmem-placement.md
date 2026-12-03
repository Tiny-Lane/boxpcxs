# XMem-driven placement follow-up — 2026-12-03

Scope: fix the existing memory-placement contract before adding new pools/caches. Runtime branch audit/b3-integration based on e22b2fe. No shader translator/PCSH changes; no title or main checkout changes.

## Verified problems and repairs

1. QueryScarlettXMemRegionMetadata previously accepted only private committed and external static graphics sections. It returned the category alone for real dynamic physical pool mappings, losing physical bandwidth flags, virtual protection and commitment state. It now accepts live direct managed pool spans (MEM_MAPPED), validates the complete requested span and checks metadata at each 64 KiB physical page boundary. Mixed or incomplete spans remain rejected; remap generation still brackets the query. Dynamic pool import prohibition in DecodeScarlettXMemSemantics remains intact. Placement hints and direct heap import are distinct contracts.
2. The initial title resource query used desktop estimated allocation bytes, including desktop alignment/format expansion. Query now uses title buffer width or successfully computed Scarlett texture layout totalSizeBytes. Desktop estimate remains the budget input; if title layout cannot be computed, do not certify the span from a desktop footprint. Reuse that title layout in creation instead of recomputing it.
3. Lazy materialization previously copied initial metadata indefinitely and set hasTitleAddress=false to prevent in-place import, conflating backing strategy and title address contract. Query live title span at materialization; preserve hasTitleAddress, disable in-place selection explicitly through the existing headroom evaluator. Avoid selecting host-only GPU_UPLOAD/UPLOAD fast paths just because the resource was deferred. No new placement cache or compatibility mode.

## Validation

- Full d3d12_xs build and default test suite passed (14 executables, including live GPU resource/queue/UMA/depth/indirect regressions).
- Explicit d3d12_xs/build_ninja/d3d12_xs_placement_policy_test.exe xmem/build/xmem.dll passed. Extended existing real XMem test: allocate GPU-optimal-required and standard-preferred physical pages, reserve managed pool, map and inspect each, verify DefaultL1 preference for the GPU-optimal direct mapping without allowing in-place import; reject a hole and mixed physical flags; unmap/remap and verify changed classification/generation. Not just synthetic metadata.
- Initial compiler error from duplicate local texture layout declarations after hoisting fixed before successful build. git diff --check passed.

## Remaining memory architecture gates

- The XMem managed-pool alias metadata path currently infers possible peers by equal reservation size and offset; do not use that inference as a physical backing deduplication key. Alias-only metadata remains conservatively rejected by D3D12 full-span placement query. A correct shared backing must prove pool relationship, PFN/section offset, mapping generation, compatible GPU views and submission lifetime, including A-B-A remaps and simultaneous aliases. Do not enable writable dynamic in-place imports by relaxing existing safeguards.
- Current XMem logical accounting (conventionalCurrentBytes, physicalCurrentBytes, virtualCurrentBytes, gpuOptimalCurrentBytes) is not the host physical commit or DXGI local/nonlocal usage. GPU-optimal is a subset of the title allocation accounting. Need non-overlapping physical backing attribution across XMem sections, native GPU resources, staging, and mirror commit; account section demand commit separately from requested bytes, alias mappings once, and do not sum overlapping categories.
- Arena already charges GPU chunks as internal L1, with independently committed CPU mirrors; 768 MiB cap unchanged. Native resource reuse and physical identity dedup, not arbitrary Arena resizing, are the next priority.
- No actual game launch, new process-commit measurement or visual acceptance in this turn. The existing rendering and BVH output gates remain open. No claim of measured memory savings.
