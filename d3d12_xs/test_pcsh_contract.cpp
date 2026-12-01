#include "scarlett_translated_shader_cache.h"
#include "translated/pipeline_cache_file.h"
#include "scarlett_sha256.h"
#include "translated/compute_resource_access.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
using namespace pc_compat::translated_shader_cache;
constexpr size_t kHeader = 48u;
constexpr size_t kIndex = 68u;
constexpr size_t kPayload = kHeader + 2u * kIndex;
constexpr size_t kDxil = 68u;
constexpr size_t kRecord = 108u + 16u + kDxil;

template<typename T>
void Put(std::vector<uint8_t>& bytes, size_t offset, T value)
{
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

std::vector<uint8_t> MakePack()
{
    // This is a structural parser fixture, not executable or validated DXIL.
    std::vector<uint8_t> bytes(kPayload + 2u * kRecord);
    std::memcpy(bytes.data(), "PCSHPK01", 8u);
    Put(bytes, 8u, 1u);
    Put(bytes, 12u, 2u);
    Put(bytes, 16u, 32u << 8u);
    Put(bytes, 20u, 999u);
    Put(bytes, 32u, uint64_t{kHeader});
    Put(bytes, 40u, uint64_t{kPayload});
    for (size_t i = 0u; i < 2u; ++i) {
        const size_t entry = kHeader + i * kIndex;
        const size_t record = kPayload + i * kRecord;
        bytes[entry] = static_cast<uint8_t>(i + 1u);
        Put(bytes, entry + 48u, 5u);
        Put(bytes, entry + 56u, static_cast<uint64_t>(record));
        Put(bytes, entry + 64u, static_cast<uint32_t>(kRecord));
        std::memcpy(bytes.data() + record, "PCSH", 4u);
        Put(bytes, record + 4u, 2u);
        Put(bytes, record + 8u, 5u);
        Put(bytes, record + 12u, 32u << 8u);
        Put(bytes, record + 16u, 999u);
        Put(bytes, record + 24u, 1u);
        Put(bytes, record + 28u, 1u);
        Put(bytes, record + 52u, static_cast<uint32_t>(kDxil));
        bytes[record + 56u] = bytes[entry];
        const size_t dxil = record + 124u;
        std::memcpy(bytes.data() + dxil, "DXBC", 4u);
        Put(bytes, dxil + 20u, 1u);
        Put(bytes, dxil + 24u, static_cast<uint32_t>(kDxil));
        Put(bytes, dxil + 28u, 1u);
        Put(bytes, dxil + 32u, 36u);
        std::memcpy(bytes.data() + dxil + 36u, "DXIL", 4u);
        Put(bytes, dxil + 40u, 24u);
        Put(bytes, dxil + 44u, (5u << 16u) | 0x66u);
        std::memcpy(bytes.data() + dxil + 52u, "DXIL", 4u);
    }
    return bytes;
}

struct TempFile {
    wchar_t path[MAX_PATH]{};
    TempFile()
    {
        wchar_t folder[MAX_PATH]{};
        const DWORD len = GetTempPathW(MAX_PATH, folder);
        if (len != 0u && len < MAX_PATH) {
            if (!GetTempFileNameW(folder, L"pcs", 0u, path)) {
                path[0] = L'\0';
            }
        }
    }
    ~TempFile() { if (path[0]) DeleteFileW(path); }

    bool Write(const std::vector<uint8_t>& bytes) const
    {
        HANDLE file = CreateFileW(path, GENERIC_WRITE, 0u, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return false;
        }
        DWORD written = 0u;
        const DWORD count = static_cast<DWORD>(bytes.size());
        const bool ok = WriteFile(file, bytes.data(), count, &written, nullptr) && written == count;
        CloseHandle(file);
        return ok;
    }
};

enum class Expected { Load, RejectPack, RejectRecord };

bool Check(const char* name, const std::vector<uint8_t>& bytes, Expected expected)
{
    TempFile file;
    if (!file.path[0] || !file.Write(bytes)) {
        std::printf("FAIL %s: temporary fixture write\n", name);
        return false;
    }
    PackCache pack;
    const bool opened = pack.Open(file.path);
    bool ok = opened == (expected != Expected::RejectPack);
    if (opened && expected != Expected::RejectPack) {
        std::array<uint8_t, 32> sha{};
        sha[0] = 1u;
        const auto* entry = pack.FindIndexEntry(Stage::Compute, sha);
        TranslatedShaderRecord record{};
        ok = entry && pack.LoadRecordFromEntry(*entry, record) == (expected == Expected::Load);
    }
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    return ok;
}
bool CheckCanonicalLookup()
{
    auto bytes = MakePack();
    // A title may pass alignment padding beyond the declared container size.
    std::vector<uint8_t> source(64u, 0u);
    std::memcpy(source.data(), "DXBC", 4u);
    source[4] = 0x42u;
    Put(source, 20u, 1u);
    Put(source, 24u, 32u);
    source[63] = 0xABu;
    const D3D12_SHADER_BYTECODE shader{source.data(), source.size()};
    const auto sha = pc_compat::ComputeSha256Array(source.data(), 32u);

    TempFile file;
    PackCache pack;
    if (!file.path[0] || !file.Write(bytes) || !pack.Open(file.path)) {
        return false;
    }
    ShaderAuditEntry audit{};
    bool ok = !pack.FindMatchingEntry(Stage::Compute, shader, 0u, &audit) &&
        audit.sourceSha256 == sha;
    pack.Close();

    // The exact linked depth-only key must win over a standalone entry
    // that shares only the original container's DXBC header digest.
    constexpr char domain[] = "PCSH-MESH-PAIR-1";
    std::array<uint8_t, sizeof(domain) - 1u + 64u> input{};
    std::memcpy(input.data(), domain, sizeof(domain) - 1u);
    std::memcpy(input.data() + sizeof(domain) - 1u, sha.data(), sha.size());
    const auto pairKey = pc_compat::ComputeSha256Array(input.data(), input.size());
    std::memcpy(bytes.data() + kHeader, pairKey.data(), pairKey.size());
    std::memset(bytes.data() + kHeader + kIndex, 0xFF, 32u);
    std::memcpy(bytes.data() + kHeader + kIndex + 32u, source.data() + 4u, 16u);
    Put(bytes, kHeader + 48u, 13u);
    Put(bytes, kHeader + kIndex + 48u, 13u);
    if (!file.Write(bytes) || !pack.Open(file.path)) {
        return false;
    }
    const PackIndexEntry* pixelEntry = nullptr;
    const PackCache::LinkedMeshLookup linked{{}, pixelEntry, true};
    const auto* entry = pack.FindMatchingEntry(Stage::Mesh, shader, 0u, &audit, &linked);
    ok = entry && entry->sourceSha256 == pairKey && !pixelEntry && ok;

    // A standalone record sharing only the guest DXBC digest must not match.
    TranslatedShaderRecord record{};
    ok = !pack.FindMatchingEntry(Stage::Mesh, shader, 0u, &audit) &&
        !pack.TryLoad(Stage::Mesh, shader, record, 0u) && ok;

    // Misses belong to the open pack, not a future pack at the same path.
    source[4] = 0u;
    ok = !pack.FindMatchingEntry(Stage::Mesh, shader, 0u, &audit, &linked) &&
        pack.SnapshotMissingMeshPairs().size() == 1u && ok;
    pack.Close();
    ok = pack.SnapshotMissingMeshPairs().empty() && ok;
    std::printf("%s canonical SHA and exact linked mesh lookup\n", ok ? "PASS" : "FAIL");
    return ok;
}
} // namespace

int main()
{
    const auto baseline = MakePack();
    bool ok = Check("valid structural pack", baseline, Expected::Load);
    ok = CheckCanonicalLookup() && ok;
    // Cache identity must survive allocations/processes, but change when
    // host code, root layout, shader stage, or fixed state changes.
    TranslatedShaderRecord a{}, b{};
    a.dxil = {1u, 2u, 3u};
    b.dxil = a.dxil;
    const uint8_t root[] = {4u, 5u, 6u};
    const uint8_t changedRoot[] = {4u, 5u, 7u};
    StageSynthesisInput sa[] = {{&a, D3D12_SHADER_VISIBILITY_ALL}};
    StageSynthesisInput sb[] = {{&b, D3D12_SHADER_VISIBILITY_ALL}};
    const auto identity = HostPipelineIdentity(root, sizeof(root), sa);
    bool stable = identity == HostPipelineIdentity(root, sizeof(root), sb) &&
        identity != HostPipelineIdentity(changedRoot, sizeof(changedRoot), sa);
    b.dxil[0] ^= 1u;
    stable = stable && identity != HostPipelineIdentity(root, sizeof(root), sb);
    b.dxil = a.dxil;
    sb[0].visibility = D3D12_SHADER_VISIBILITY_PIXEL;
    stable = stable && identity != HostPipelineIdentity(root, sizeof(root), sb);
    wchar_t keyA[96]{}, keyB[96]{};
    FormatHostPsoCacheKey(keyA, L'C', identity, 0u, true);
    FormatHostPsoCacheKey(keyB, L'C', identity, 1u, true);
    stable = stable && std::wstring_view(keyA) != std::wstring_view(keyB) &&
        std::wstring_view(keyA).ends_with(L"_ss");
    std::printf("%s exact host PSO identity\n", stable ? "PASS" : "FAIL");
    ok = stable && ok;
    const std::byte payload[] = {std::byte{1}, std::byte{2}};
    PipelineCacheHeader expected{};
    expected.adapterLow = 7u;
    expected.driverVersion = 9u;
    PipelineCacheHeader saved = expected;
    saved.payloadBytes = sizeof(payload);
    saved.checksum = PipelineCacheChecksum(payload, sizeof(payload));
    bool cacheContract = ValidatePipelineCache(saved, expected, payload, sizeof(payload));
    saved.version = 3u;
    cacheContract = cacheContract && !ValidatePipelineCache(saved, expected, payload, sizeof(payload));
    saved.version = kPipelineCacheVersion;
    saved.driverVersion++;
    cacheContract = cacheContract && !ValidatePipelineCache(saved, expected, payload, sizeof(payload));
    saved.driverVersion = expected.driverVersion;
    saved.checksum ^= 1u;
    cacheContract = cacheContract && !ValidatePipelineCache(saved, expected, payload, sizeof(payload));
    std::printf("%s shared pipeline library file contract\n", cacheContract ? "PASS" : "FAIL");
    ok = cacheContract && ok;
    auto mutate = [&](const char* name, size_t offset, uint32_t value, Expected expected) {
        auto bytes = baseline;
        Put(bytes, offset, value);
        ok = Check(name, bytes, expected) && ok;
    };
    mutate("unsupported target wave", 16u, 48u << 8u, Expected::RejectPack);
    mutate("unknown target flag", 16u, (32u << 8u) | 0x10u, Expected::RejectPack);
    mutate("duplicate index key", kHeader + kIndex, 1u, Expected::RejectPack);
    mutate("unsorted index key", kHeader + kIndex, 0u, Expected::RejectPack);
    mutate("overlapping index and payload", 40u, static_cast<uint32_t>(kPayload - 1u),
           Expected::RejectPack);
    mutate("record target mismatch", kPayload + 12u, 64u << 8u, Expected::RejectRecord);
    mutate("record heap limit mismatch", kPayload + 16u, 998u, Expected::RejectRecord);
    mutate("userdata index outside declared dwords", kPayload + 108u, 1u, Expected::RejectRecord);
    auto unknown = baseline;
    Put(unknown, kHeader + 52u, 1u << 31u);
    Put(unknown, kPayload + 104u, 1u << 31u);
    ok = Check("unknown feature even when index matches", unknown, Expected::RejectRecord) && ok;
    using pc_compat::scarlett_compute::ClassifyComputeResourceAccess;
    pc_compat::ComputePsv0Counts psv{};
    TranslatedComputePlan plan{};
    ok = ClassifyComputeResourceAccess(plan, psv).NeedsGlobalBarrier(false, false, false) && ok;
    psv.parsed = true;
    ok = !ClassifyComputeResourceAccess(plan, psv).mayWriteUav && ok;
    plan.featureMask = kFeatDirectHeap;
    ok = ClassifyComputeResourceAccess(plan, psv).NeedsGlobalBarrier(false, false, false) && ok;
    plan.featureMask = 0u;
    plan.memory.slotMemoryParamIndex = 0u;
    ok = ClassifyComputeResourceAccess(plan, psv).NeedsGlobalBarrier(false, false, false) && ok;
    std::printf("PCSH contract and resource-access tests: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
