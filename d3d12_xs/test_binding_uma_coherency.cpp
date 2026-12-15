// Unified structured regression driver for UMA buffer coherency, WriteWatch /
// RO-guard tracking, GPU ownership & readback, descriptor mirrors & root
// binding, 500k split-heap slot allocation, depth twins & compute PSO/indirect
// oracles, command-list/backing retirement, and projected/alias-pool coherency.
//
// Behavioral test implementations live under:
//   tests/memory/       uma_journal_and_ranges.cpp, write_watch_and_ro_guard.cpp,
//                       gpu_ownership_and_readback.cpp
//   tests/descriptors/  root_binding_and_descriptors.cpp, mirror_and_bindless_views.cpp
//   tests/rendering/    depth_twins_and_pso_indirect.cpp
//   tests/submission/   retirement_and_submission_plan.cpp
//   tests/integration/  uma_coherency_common.{h,cpp}, projected_and_alias_coherency.cpp

#include "tests/integration/uma_coherency_common.h"
#include "tests/memory/p07_registry_stress_oracle.h"
#include "tests/rendering/compute_depth_twin_presync_oracle.h"
#include "tests/rendering/mapped_texture_dma_readback_oracle.h"
#include "tests/submission/uma_copy_completion_oracle.h"

#include <string_view>

int main(int argc, char** argv)
{
    using namespace pc_compat::test_runner;
    using namespace pc_compat::uma_coherency_test;

    if (argc == 2 && std::strcmp(argv[1], pc_compat::tests::kDepthPreSyncChild) == 0)
        return pc_compat::tests::RunDepthPreSyncChild();
    if (argc == 2 && std::string_view(argv[1]) == pc_compat::tests::kMappedTextureDmaChild)
        return pc_compat::tests::RunMappedTextureDmaReadbackChild();

    std::vector<CaseSpec> cases;
    cases.reserve(100u);
    RegisterUmaJournalAndRangesCases(cases);
    RegisterWriteWatchAndRoGuardCases(cases);
    RegisterGpuOwnershipAndReadbackCases(cases);
    cases.push_back(CaseSpec{
        "uma-copy-partial-completion", "submission", "uma-texture", kDepGpu, true, true, false,
        "Native Copy queue preserves partial batch results and reports each callback once",
        &pc_compat::tests::RunUmaCopyPartialCompletion});

    RegisterRootBindingAndDescriptorsCases(cases);
    RegisterMirrorAndBindlessViewsCases(cases);
    RegisterDepthTwinsAndPsoIndirectCases(cases);
    RegisterRetirementAndSubmissionPlanCases(cases);
    RegisterProjectedAndAliasCoherencyCases(cases);
    // Registered last because the C03/P05 GPU oracles enable the D3D12 Debug Layer.
    RegisterC03P05BarriersStateCases(cases);
    // Same DebugGpuContext constraint: the statistics guard enables the Debug
    // Layer, after which hardware creation can fail in this process.
    RegisterDepthTwinPipelineStatisticsGuardCase(cases);

    cases.push_back(CaseSpec{
        pc_compat::tests::kDepthPreSyncCase, "rendering", "depth-twins,compute", kDepGpu, true, true, false,
        "Compute pre-sync preserves mixed depth array states and seeds both slices",
        &pc_compat::tests::RunIsolatedComputeDepthTwinPreSync});

    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_binding_uma_coherency_test";
    cfg.acceptXmemFlag = true;
    cfg.beforeRun = [](const RunOptions& opts, uint32_t, const std::vector<size_t>&) -> CaseResult {
        SetXmemOverridePath(opts.xmemPath);
        using Scratch = pc_compat::d3d12_internal::uma_refresh_detail::ThreadLocalScratch;
        std::printf("UMA refresh scratch: %zu bytes/thread (radix=%zu bytes)\n",
            sizeof(Scratch),
            pc_compat::UmaPageEpochRadix::SharedInstance().EstimatedMemoryBytes());
        return CaseResult::Pass();
    };

    return RunSuite(cfg, cases, argc, argv);
}
