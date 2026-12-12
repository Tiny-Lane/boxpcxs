#include "scarlett_translated_shader_cache.h"
#include "scarlett_compute_binding.h"
#include "translated/translated_pipeline_library.h"
#include "../common/sha256.h"
#include "translated/compute_resource_access.h"
#include "translated/graphics_resource_access.h"
#include "translated/translated_rectlist.h"
#include "translated/translated_pso_cache_entries.h"
#include "test_common_runner.h"
#include "tests/fixtures/buffer_readback_fixture.h"
#include "tests/fixtures/environment_process_fixture.h"
#include "rectlist_oracle_vs.generated.h"
#include "rectlist_oracle_ps.generated.h"

#include <dxgi1_4.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {
using namespace pc_compat::translated_shader_cache;
constexpr char kPreciseClassificationOnProbe[] = "--pcsh-precise-classification-on";
constexpr char kPreciseClassificationOffProbe[] = "--pcsh-precise-classification-off";
constexpr char kGraphicsRootIndexOnProbe[] = "--pcsh-graphics-root-index-on";
constexpr char kGraphicsRootIndexOffProbe[] = "--pcsh-graphics-root-index-off";
constexpr size_t kHeader = 48u;
constexpr size_t kIndex = 68u;
constexpr size_t kPayload = kHeader + 2u * kIndex;
constexpr size_t kDxil = 68u;
constexpr size_t kRecord = 108u + 16u + kDxil;

DxilBytecode MakeOwnedTestDxil(std::vector<uint8_t> bytes)
{
    const auto storage = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
    return DxilBytecode(storage, *storage);
}

template<typename T>
void Put(std::vector<uint8_t>& bytes, size_t offset, T value)
{
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

std::vector<uint8_t> MakePsv0(Stage stage, uint32_t resourceType,
                             uint32_t resourceKind = 0u, uint32_t rangeCount = 1u)
{
    constexpr size_t chunk = 36u;
    constexpr size_t payload = chunk + 8u;
    constexpr uint32_t runtimeSize = 48u;
    constexpr size_t resources = payload + 4u + runtimeSize;
    const uint32_t bindSize = resourceKind == 0u ? 16u : 24u;
    std::vector<uint8_t> dxil(resources + 8u + size_t{rangeCount} * bindSize);
    std::memcpy(dxil.data(), "DXBC", 4u);
    Put(dxil, 20u, 1u);
    Put(dxil, 24u, static_cast<uint32_t>(dxil.size()));
    Put(dxil, 28u, 1u);
    Put(dxil, 32u, static_cast<uint32_t>(chunk));
    std::memcpy(dxil.data() + chunk, "PSV0", 4u);
    Put(dxil, chunk + 4u, static_cast<uint32_t>(dxil.size() - payload));
    Put(dxil, payload, runtimeSize);
    Put(dxil, payload + 4u + 24u, static_cast<uint8_t>(stage));
    Put(dxil, resources, rangeCount);
    Put(dxil, resources + 4u, bindSize);
    for (uint32_t slot = 0u; slot < rangeCount; ++slot) {
        const size_t bind = resources + 8u + size_t{slot} * bindSize;
        Put(dxil, bind, resourceType);
        Put(dxil, bind + 8u, slot);
        Put(dxil, bind + 12u, slot);
        if (resourceKind != 0u) {
            Put(dxil, bind + 16u, resourceKind);
        }
    }
    return dxil;
}

bool TestGuestComputeThreadGroupDimensions()
{
    using Group = std::array<UINT, 3>;
    using pc_compat::compute_detail::ParseGuestComputePsv0ThreadGroupDimensions;
    using pc_compat::scarlett_compute::ResolveTranslatedGuestDispatchGroups;
    auto dxbc = MakePsv0(Stage::Compute, 0u, 0u, 0u);
    constexpr size_t payload = 44u;
    const auto setDimensions = [&](Group dims) {
        for (size_t axis = 0u; axis < dims.size(); ++axis) {
            Put(dxbc, payload + 4u + 36u + axis * sizeof(UINT), dims[axis]);
        }
    };
    const auto parseGuest = [&]() {
        return ParseGuestComputePsv0ThreadGroupDimensions(std::span<const uint8_t>(dxbc).subspan(payload));
    };

    setDimensions({64u, 1u, 1u});
    const auto guest = parseGuest();
    setDimensions({32u, 1u, 1u});
    const auto host = detail::ParseComputeDxilPsv0ThreadGroupDimensions(dxbc);
    Group groups{64u, 1u, 1u};
    if (guest != Group{64u, 1u, 1u} || host != Group{32u, 1u, 1u} ||
        !ResolveTranslatedGuestDispatchGroups(groups, guest, true) ||
        groups != Group{1u, 1u, 1u}) return false;

    setDimensions({8u, 8u, 1u});
    groups = {16u, 8u, 1u};
    if (!ResolveTranslatedGuestDispatchGroups(groups, parseGuest(), true) ||
        groups != Group{2u, 1u, 1u}) return false;

    const Group unconverted{16u, 8u, 1u};
    groups = unconverted;
    if (!ResolveTranslatedGuestDispatchGroups(groups, {}, false) || groups != unconverted ||
        ResolveTranslatedGuestDispatchGroups(groups, {}, true) || groups != unconverted) return false;

    for (const Group invalid : {Group{0u, 1u, 1u}, Group{1u, 1u, 65u},
                                Group{64u, 32u, 1u}, Group{UINT_MAX, 1u, 1u}}) {
        setDimensions(invalid);
        if (parseGuest() != Group{}) return false;
    }
    setDimensions({64u, 1u, 1u});
    Put(dxbc, payload + 4u + 24u, static_cast<uint8_t>(Stage::Pixel));
    if (parseGuest() != Group{}) return false;
    Put(dxbc, payload + 4u + 24u, static_cast<uint8_t>(Stage::Compute));
    Put(dxbc, payload, 47u);
    if (parseGuest() != Group{}) return false;
    Put(dxbc, payload, 0x1000u);
    return parseGuest() == Group{};
}

// Exercise LLVM 3.7's inherited abbreviation and unabbreviated records in
// one module. This is a structural fixture and is never submitted to D3D12.
class DxilTestBits {
public:
    std::vector<uint8_t> bytes{'B', 'C', 0xC0u, 0xDEu};

    void Bits(uint32_t value, uint32_t width)
    {
        for (uint32_t i = 0u; i < width; ++i, ++pos_) {
            if (pos_ / 8u == bytes.size()) bytes.push_back(0u);
            bytes[pos_ / 8u] |= static_cast<uint8_t>(((value >> i) & 1u) << (pos_ % 8u));
        }
    }

    void Vbr(uint32_t value, uint32_t width)
    {
        const uint32_t carry = 1u << (width - 1u);
        while (value >= carry) {
            Bits((value & (carry - 1u)) | carry, width);
            value >>= width - 1u;
        }
        Bits(value, width);
    }

    size_t Enter(uint32_t id, uint32_t parentWidth, uint32_t width)
    {
        Bits(1u, parentWidth);
        Vbr(id, 8u);
        Vbr(width, 4u);
        Align();
        const size_t sizeOffset = bytes.size();
        Bits(0u, 32u);
        return sizeOffset;
    }

    void Leave(size_t sizeOffset, uint32_t width)
    {
        Bits(0u, width);
        Align();
        Put(bytes, sizeOffset, static_cast<uint32_t>((bytes.size() - sizeOffset - 4u) / 4u));
    }

    void Record(uint32_t code, uint32_t width, std::initializer_list<uint32_t> operands)
    {
        Bits(3u, width);
        Vbr(code, 6u);
        Vbr(static_cast<uint32_t>(operands.size()), 6u);
        for (const auto operand : operands) Vbr(operand, 6u);
    }

private:
    void Align() { Bits(0u, static_cast<uint32_t>((32u - pos_ % 32u) % 32u)); }
    size_t pos_ = 32u;
};

std::vector<uint8_t> MakeDxilAccessFixture(std::string_view extraOp, bool omitExternal = false,
                                          uint32_t terminator = 10u)
{
    DxilTestBits bc;
    const auto module = bc.Enter(8u, 2u, 3u);
    const auto blockInfo = bc.Enter(0u, 3u, 2u);
    bc.Record(1u, 2u, {14u}); // SETBID VALUE_SYMTAB
    bc.Bits(2u, 2u);
    bc.Vbr(4u, 5u); // [literal ENTRY, VBR(6) value ID, Array(Fixed(8))]
    bc.Bits(1u, 1u);
    bc.Vbr(1u, 8u);
    bc.Bits(2u << 1u, 4u);
    bc.Vbr(6u, 5u);
    bc.Bits(3u << 1u, 4u);
    bc.Bits(1u << 1u, 4u);
    bc.Vbr(8u, 5u);
    bc.Leave(blockInfo, 2u);
    bc.Record(1u, 3u, {1u}); // MODULE_CODE_VERSION
    bc.Record(8u, 3u, {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}); // Entry point
    bc.Record(8u, 3u, {0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u}); // Heap declaration
    if (!extraOp.empty()) bc.Record(8u, 3u, {0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u});
    const auto symtab = bc.Enter(14u, 3u, 3u);
    const auto symbol = [&](uint32_t id, std::string_view name, bool abbreviated) {
        bc.Bits(abbreviated ? 4u : 3u, 3u);
        if (!abbreviated) {
            bc.Vbr(1u, 6u);
            bc.Vbr(static_cast<uint32_t>(name.size()) + 1u, 6u);
        }
        bc.Vbr(id, 6u);
        if (abbreviated) bc.Vbr(static_cast<uint32_t>(name.size()), 6u);
        for (const char c : name) {
            if (abbreviated) bc.Bits(static_cast<uint8_t>(c), 8u);
            else bc.Vbr(static_cast<uint8_t>(c), 6u);
        }
    };
    symbol(0u, "main", false);
    symbol(1u, "dx.op.createHandleFromHeap", true);
    if (!extraOp.empty() && !omitExternal) symbol(2u, extraOp, true);
    bc.Leave(symtab, 3u);
    const auto function = bc.Enter(12u, 3u, 3u);
    bc.Record(1u, 3u, {1u}); // DECLAREBLOCKS
    bc.Record(terminator, 3u, {}); // RET void for a supported fixture
    bc.Leave(function, 3u);
    bc.Leave(module, 3u);

    auto bytes = MakePsv0(Stage::Compute, 0u, 0u, 0u);
    bytes.insert(bytes.begin() + 36u, 4u, 0u);
    const size_t chunk = bytes.size();
    constexpr size_t headerSize = 24u;
    const size_t programSize = headerSize + bc.bytes.size();
    bytes.resize(chunk + 8u + programSize);
    Put(bytes, 24u, static_cast<uint32_t>(bytes.size()));
    Put(bytes, 28u, 2u);
    Put(bytes, 32u, 40u);
    Put(bytes, 36u, static_cast<uint32_t>(chunk));
    std::memcpy(bytes.data() + chunk, "DXIL", 4u);
    Put(bytes, chunk + 4u, static_cast<uint32_t>(programSize));
    const size_t program = chunk + 8u;
    Put(bytes, program, (static_cast<uint32_t>(Stage::Compute) << 16u) | 0x66u);
    Put(bytes, program + 4u, static_cast<uint32_t>(programSize / 4u));
    std::memcpy(bytes.data() + program + 8u, "DXIL", 4u);
    Put(bytes, program + 12u, 0x106u);
    Put(bytes, program + 16u, 16u);
    Put(bytes, program + 20u, static_cast<uint32_t>(bc.bytes.size()));
    std::memcpy(bytes.data() + program + headerSize, bc.bytes.data(), bc.bytes.size());
    return bytes;
}

bool TestDxilUavWrites()
{
    using pc_compat::scarlett_compute::ClassifyComputeResourceAccess;
    struct Case {
        std::string_view symbol;
        bool buffer;
        bool texture;
        bool atomic;
        bool unknown;
    };
    constexpr Case cases[]{
        {"", false, false, false, false},
        {"dx.op.storeOutput.f32", false, false, false, false},
        {"dx.op.textureStore.f32", false, true, false, false},
        {"dx.op.rawBufferStore.i32", true, false, false, false},
        {"dx.op.bufferUpdateCounter", true, false, false, false},
        {"dx.op.atomicBinOp.i32", false, false, true, false},
        {"dx.op.writeSamplerFeedbackLevel", false, true, false, false},
        {"dx.op.futureStore.i32", true, true, false, true},
        {"dx.op.futureIntrinsic.i32", true, true, false, true},
    };
    pc_compat::ComputePsv0Counts counts{};
    TranslatedComputePlan plan{};
    plan.featureMask = kFeatDirectHeap;
    for (const auto& test : cases) {
        if (!ParseShaderPsv0Counts(MakeDxilAccessFixture(test.symbol), counts) ||
            !counts.dxilOpsParsed || !counts.hasDirectHeapOp || counts.uavCount != 0u ||
            counts.hasBufferUavWriteOp != test.buffer || counts.hasTextureUavWriteOp != test.texture ||
            counts.hasAtomicUavOp != test.atomic || counts.hasUnknownUavOp != test.unknown) return false;
        const auto access = ClassifyComputeResourceAccess(plan, counts);
        if (access.mayWriteBufferUav != (test.buffer || test.atomic) ||
            access.opaqueBufferUavAccess != access.mayWriteBufferUav ||
            access.mayWriteTextureUav != (test.texture || test.atomic) ||
            access.opaqueTextureUavAccess != access.mayWriteTextureUav ||
            access.HasUnknownBufferWrites(true, true) != access.mayWriteBufferUav ||
            access.HasUnknownTextureWrites(true, true) != access.mayWriteTextureUav) return false;
    }

    // The legacy opcode cannot identify an atomic's resource kind. The PCSH
    // producer proved the kind from its annotated handle before serialization.
    for (const uint32_t write : {kFeatBufferUavWrite, kFeatTextureUavWrite, kUavWriteKindBits}) {
        TranslatedShaderRecord record{};
        record.stage = Stage::Compute;
        record.featureMask = kFeatUavWriteKinds | kFeatDirectHeap | write;
        record.dxil = MakeOwnedTestDxil(MakeDxilAccessFixture("dx.op.atomicBinOp.i32"));
        plan.cs = MakeTranslatedStagePlan(record, 0u);
        const auto& proof = plan.cs.psv0;
        const auto access = ClassifyComputeResourceAccess(plan, proof);
        if (!proof.parsed || !proof.dxilOpsParsed || !proof.hasDirectHeapOp || proof.hasAtomicUavOp ||
            access.mayWriteBufferUav != ((write & kFeatBufferUavWrite) != 0u) ||
            access.mayWriteTextureUav != ((write & kFeatTextureUavWrite) != 0u)) return false;
    }
    plan.cs = {};
    if (!ParseShaderPsv0Counts(MakeDxilAccessFixture(""), counts, kFeatUavWriteKinds | kFeatDirectHeap) ||
        !counts.dxilOpsParsed || counts.hasBufferUavWriteOp || counts.hasTextureUavWriteOp) return false;
    if (!ParseShaderPsv0Counts(MakePsv0(Stage::Compute, 0u, 0u, 0u), counts, kFeatUavWriteKinds) ||
        !counts.dxilOpsInvalid || counts.dxilOpsParsed) return false;
    const auto missingSymbol = MakeDxilAccessFixture("dx.op.rawBufferStore.i32", true);
    const auto unsupportedRecord = MakeDxilAccessFixture("", false, 48u);
    auto malformed = MakeDxilAccessFixture("");
    uint32_t chunk = 0u;
    std::memcpy(&chunk, malformed.data() + 36u, sizeof(chunk));
    // Keep the container and bitcode magic intact, and overrun the module.
    Put(malformed, static_cast<size_t>(chunk) + 8u + 24u + 8u, UINT32_MAX);
    plan.featureMask = 0u;
    const std::vector<uint8_t>* invalidPrograms[]{&missingSymbol, &unsupportedRecord, &malformed};
    for (const auto* bytes : invalidPrograms) {
        if (!ParseShaderPsv0Counts(*bytes, counts) ||
            counts.dxilOpsParsed || !counts.dxilOpsInvalid) return false;
        const auto access = ClassifyComputeResourceAccess(plan, counts);
        if (!access.HasUnknownBufferWrites(false, false) ||
            !access.HasUnknownTextureWrites(false, false)) return false;
    }
    if (!ParseShaderPsv0Counts(MakeDxilAccessFixture(""), counts)) return false;
    plan.featureMask = kFeatSlotMemory;
    const auto slotMemory = ClassifyComputeResourceAccess(plan, counts);
    if (!slotMemory.opaqueBufferUavAccess || !slotMemory.opaqueTextureUavAccess) return false;
    std::puts("PASS DXIL LLVM 3.7 UAV-write classification and fail-closed paths");
    return true;
}

bool TestPsv0ResourceTypes()
{
    pc_compat::ComputePsv0Counts counts{};
    const auto acceleration = MakePsv0(Stage::Compute, 4u, 16u, 257u);
    if (!ParseShaderPsv0Counts(acceleration, counts) ||
        counts.srvCount != 257u || counts.uavCount != 0u) return false;
    for (const uint32_t kind : {17u, 18u}) {
        const auto feedback = MakePsv0(Stage::Pixel, 6u, kind);
        if (!ParseShaderPsv0Counts(feedback, counts) ||
            counts.uavCount != 1u || counts.srvCount != 0u) return false;
    }
    const auto counter = MakePsv0(Stage::Compute, 9u, 12u);
    if (!ParseShaderPsv0Counts(counter, counts) || counts.uavCount != 1u) return false;
    for (const uint32_t type : {0u, 10u, 11u}) {
        if (ParseShaderPsv0Counts(MakePsv0(Stage::Pixel, type), counts) ||
            counts.parsed || counts.totalResources != 0u) return false;
    }
    std::puts("PASS PSV0 resource types, extended bindings, and large resource tables");
    return true;
}

bool TestGraphicsResourceAccess()
{
    using pc_compat::translated_gfx::ClassifyGraphicsUavAccess;
    bool ok = true;
    for (const Stage kind : {Stage::Vertex, Stage::Mesh, Stage::Pixel}) {
        TranslatedGraphicsPlan plan{};
        plan.vs.psv0.parsed = true;
        plan.hasMs = kind == Stage::Mesh;
        plan.hasPs = kind == Stage::Pixel;
        auto& stage = plan.hasMs ? plan.ms : (plan.hasPs ? plan.ps : plan.vs);
        TranslatedShaderRecord record{};
        record.stage = kind;
        record.featureMask = kFeatSlotStrides | kFeatSlotTableStrides | kFeatRootIndexedViews;
        record.userData.emplace_back().rootKind = kRootKindTable;
        record.dxil = MakeOwnedTestDxil(MakePsv0(kind, 4u)); // Raw SRV
        stage = MakeTranslatedStagePlan(record, 0u);
        ok = stage.psv0.parsed && stage.psv0.srvCount == 1u && ok;
        auto access = ClassifyGraphicsUavAccess(plan);
        ok = !access.writes.Any() && ok;

        for (const uint32_t feature : {kFeatDirectHeap, kFeatSlotMemory}) {
            plan.featureMask = feature;
            access = ClassifyGraphicsUavAccess(plan);
            ok = access.opaque.Any() && access.writes.Any() &&
                 access.opaque.buffer && access.opaque.texture &&
                 access.writes.buffer && access.writes.texture && ok;
        }
        plan.featureMask = 0u;
        plan.rootDescriptors.emplace_back().paramType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        access = ClassifyGraphicsUavAccess(plan);
        ok = access.writes.Any() && ok;
        plan.rootDescriptors.clear();

        auto dxil = MakePsv0(kind, 7u); // Raw UAV
        ok = ParseShaderPsv0Counts(dxil, stage.psv0) &&
            stage.psv0.uavCount == 1u && ok;
        access = ClassifyGraphicsUavAccess(plan);
        ok = access.opaque.Any() && ok;
        stage.featureMask = 0u;
        access = ClassifyGraphicsUavAccess(plan);
        // Unknown-write derivation matches production:
        // opaque.<kind> || (incompleteTableAccess && writes.<kind>).
        // incompleteTableAccess is binding completeness at consumption time,
        // not part of the access classification result.
        ok = access.writes.Any() && !access.opaque.Any() &&
             access.writes.buffer && access.writes.texture &&
             !access.opaque.buffer && !access.opaque.texture &&
             !(access.opaque.buffer || (false && access.writes.buffer)) &&
             (access.opaque.buffer || (true && access.writes.buffer)) &&
             !(access.opaque.texture || (false && access.writes.texture)) &&
             (access.opaque.texture || (true && access.writes.texture)) && ok;

        dxil.pop_back();
        ok = !ParseShaderPsv0Counts(dxil, stage.psv0) && ok;
        access = ClassifyGraphicsUavAccess(plan);
        ok = access.opaque.Any() && access.writes.Any() && ok;
    }
    return ok;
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

bool Check(const char* name, const std::vector<uint8_t>& bytes, Expected expected, uint8_t rawMask = 0u)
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
        if (rawMask != 0u) {
            ok = ok && record.tableSpans.size() == 1u && record.tableSpans[0].slot == 1u &&
                record.tableSpans[0].rawUavDwordMask == rawMask;
        }
    }
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    return ok;
}

bool CheckMappedDxilLifetime()
{
    const auto bytes = MakePack();
    TempFile file;
    PackCache pack;
    if (!file.path[0] || !file.Write(bytes) || !pack.Open(file.path)) return false;
    std::array<uint8_t, 32> sha{};
    sha[0] = 1u;
    const auto* entry = pack.FindIndexEntry(Stage::Compute, sha);
    TranslatedShaderRecord first{}, second{};
    if (!entry || !pack.LoadRecordFromEntry(*entry, first) || !pack.LoadRecordFromEntry(*entry, second) ||
        first.dxil.size() != kDxil || first.dxil.data() != second.dxil.data()) {
        return false;
    }
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(first.dxil.data(), &region, sizeof(region)) ||
        region.State != MEM_COMMIT || region.Type != MEM_MAPPED) {
        return false;
    }
    const auto expected = std::span<const uint8_t>(bytes).subspan(kPayload + 124u, kDxil);
    DxilBytecode retained = std::move(first.dxil);
    pack.Close();
    second = {};
    // A prepared PSO can still read the original file bytes after cache
    // teardown. This is a mapped range, not a heap copy in the record.
    return first.dxil.empty() &&
        std::equal(retained.Bytes().begin(), retained.Bytes().end(), expected.begin(), expected.end());
}

bool CheckPsoCacheSecondChance()
{
    std::unordered_map<int, detail::PsoCacheEntry<int>> entries;
    entries.try_emplace(1, 11);
    entries.try_emplace(2, 22);
    entries.try_emplace(3, 33);
    detail::EvictOnePsoCacheEntry(entries);
    if (entries.size() != 2u) return false;
    const int active = entries.begin()->first;
    entries.at(active).Touch();
    detail::EvictOnePsoCacheEntry(entries);
    return entries.size() == 1u && entries.contains(active) && entries.at(active).value == 11 * active;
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

bool CheckComputeViewBiasRootLayout()
{
    using Microsoft::WRL::ComPtr;
    // Use WARP to exercise real root synthesis without requiring a hardware GPU.
    const HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto createFactory = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    const auto createDevice = d3d12 ? reinterpret_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> warp;
    ComPtr<ID3D12Device> device;
    if (!createFactory || !createDevice || FAILED(createFactory(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(createDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
        std::puts("FAIL compute view bias root layout: cannot create WARP device");
        return false;
    }
    const ScopedDeviceTranslationCacheCleanup cleanup(device.Get());

    TranslatedShaderRecord record{};
    record.stage = Stage::Compute;
    record.featureMask = kFeatRootDescriptors | kFeatSpecialUserData | kFeatSlotMemory |
        kFeatSlotStrides | kFeatSlotTableStrides;
    record.userDataDwords = 3u;
    record.userData = {{0u, 0u, kRootKindOther, kUserMemoryBase, 0u}};
    record.rootCbvs = {1u};
    record.rootSrvs = {2u, 3u, kSlotMemoryRegister};
    record.rootUavs = {4u, 5u, kSlotFaultsRegister};
    const StageSynthesisInput stage[] = {{&record, D3D12_SHADER_VISIBILITY_ALL}};
    constexpr std::array types{
        D3D12_ROOT_PARAMETER_TYPE_CBV, D3D12_ROOT_PARAMETER_TYPE_SRV,
        D3D12_ROOT_PARAMETER_TYPE_SRV, D3D12_ROOT_PARAMETER_TYPE_UAV,
        D3D12_ROOT_PARAMETER_TYPE_UAV};
    const auto checkLayout = [&](bool biased, std::array<uint8_t, 32>& identity) {
        std::vector<DesktopRootDescriptorBind> roots;
        ComPtr<ID3D12RootSignature> root;
        TranslatedStrideBindings strides{};
        TranslatedMemoryBindings memory{};
        const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
            device.Get(), stage, false, roots, root.GetAddressOf(), &strides, &memory, &identity);
        if (FAILED(hr) || !root || roots.size() != types.size()) {
            std::printf("FAIL synthesize %s compute root layout: HRESULT 0x%08lX\n",
                        biased ? "biased" : "legacy", static_cast<unsigned long>(hr));
            return false;
        }
        for (size_t i = 0u; i < roots.size(); ++i) {
            const UINT slot = static_cast<UINT>(i + 1u);
            const auto& bind = roots[i];
            if (bind.titleSlot != slot || bind.desktopParamIndex != slot || bind.paramType != types[i] ||
                bind.boundedTable != (biased && (slot == 2u || slot == 4u))) {
                return false;
            }
        }
        return strides.slotTableStridesParamIndex == 6u && strides.slotStridesParamIndex == 9u &&
            memory.slotFaultsParamIndex == 7u && memory.slotMemoryParamIndex == 8u;
    };

    std::array<uint8_t, 32> legacyIdentity{}, biasedIdentity{};
    const bool legacyOk = checkLayout(false, legacyIdentity);
    // Opt in one SRV and one UAV. Their neighbors still use direct root VAs.
    record.userData.push_back({1u, 2u, kRootKindOther, kUserViewBias, 0u});
    record.userData.push_back({2u, 4u, kRootKindOther, kUserViewBias, 0u});
    const bool biasedOk = checkLayout(true, biasedIdentity);
    const bool ok = legacyOk && biasedOk && legacyIdentity != biasedIdentity;
    std::printf("%s compute view bias root layout\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool CheckStablePipelineLibraryContract()
{
    const std::byte payload[] = {std::byte{1}, std::byte{2}};
    StablePipelineAdapterIdentity adapter{};
    adapter.vendorId = 0x10DEu;
    adapter.deviceId = 0x2786u;
    adapter.subSysId = 0x12345678u;
    adapter.revision = 0xA1u;
    adapter.driverVersion = 0x00200000000F19ECull;
    adapter.hasHardwareIds = true;

    const PipelineCacheHeader expected =
        MakeStablePipelineCacheHeader(adapter, adapter.driverVersion, 0u);
    const uint64_t stableHash = ExtractStableAdapterHash(expected);
    const std::wstring fileName = FormatStablePipelineLibraryFileName(stableHash);

    bool ok = kPipelineCacheVersion == 5u &&
        expected.version == kPipelineCacheVersion &&
        stableHash == ComputeStablePipelineAdapterHash(adapter, adapter.driverVersion) &&
        fileName.size() == 40u &&
        fileName.starts_with(L"pipeline_library_") &&
        fileName.ends_with(L".psolib");

    // Hardware ID or driver version changes must map to distinct cache identities.
    StablePipelineAdapterIdentity otherDevice = adapter;
    otherDevice.deviceId ^= 1u;
    ok = ok && ComputeStablePipelineAdapterHash(otherDevice, otherDevice.driverVersion) != stableHash;
    ok = ok && ComputeStablePipelineAdapterHash(adapter, adapter.driverVersion + 1u) != stableHash;

    // Module content hash changes must also map to a distinct cache identity
    // (and filename), without touching the per-entry host pipeline identity.
    StablePipelineAdapterIdentity otherModule = adapter;
    otherModule.moduleContentHash = adapter.moduleContentHash ^ 0x9E3779B97F4A7C15ull;
    const uint64_t otherModuleHash = ComputeStablePipelineAdapterHash(otherModule, otherModule.driverVersion);
    ok = ok && otherModuleHash != stableHash &&
        FormatStablePipelineLibraryFileName(otherModuleHash) != fileName;
    ok = ok && QuerySelfModuleContentHash() != 0ull &&
        QuerySelfModuleContentHash() == QuerySelfModuleContentHash();

    PipelineCacheHeader saved = expected;
    saved.payloadBytes = sizeof(payload);
    saved.checksum = PipelineCacheChecksum(payload, sizeof(payload));
    ok = ok && ValidateStablePipelineCache(saved, expected, payload, sizeof(payload));

    // Legacy v4 LUID-keyed headers must be rejected cleanly with no fallback.
    saved.version = 4u;
    ok = ok && !ValidateStablePipelineCache(saved, expected, payload, sizeof(payload));
    saved.version = kPipelineCacheVersion;

    // Hardware ID mismatch, driver version mismatch, and payload corruption must fail.
    saved.reserved[1] ^= 1u;
    ok = ok && !ValidateStablePipelineCache(saved, expected, payload, sizeof(payload));
    saved.reserved[1] = expected.reserved[1];
    saved.driverVersion++;
    ok = ok && !ValidateStablePipelineCache(saved, expected, payload, sizeof(payload));
    saved.driverVersion = expected.driverVersion;
    saved.checksum ^= 1u;
    ok = ok && !ValidateStablePipelineCache(saved, expected, payload, sizeof(payload));

    // Verify temp filename PID parsing for runtime and precompiler formats.
    DWORD parsedPid = 0u;
    ok = ok && detail::TryParsePipelineLibraryTempPid(
        L"pipeline_library_0123456789abcdef.psolib.4242.987654.0.tmp", parsedPid) && parsedPid == 4242u;
    ok = ok && detail::TryParsePipelineLibraryTempPid(
        L"pipeline_library_0123456789abcdef.psolib.777.123456.tmp", parsedPid) && parsedPid == 777u;
    ok = ok && !detail::TryParsePipelineLibraryTempPid(
        L"pipeline_library_0123456789abcdef.psolib", parsedPid);
    ok = ok && !detail::TryParsePipelineLibraryTempPid(
        L"pipeline_library_0123456789abcdef.psolib.0.123.tmp", parsedPid);
    ok = ok && !detail::TryParsePipelineLibraryTempPid(
        L"pipeline_library_0123456789abcdef.psolib.notapid.tmp", parsedPid);

    wchar_t tempBase[MAX_PATH]{};
    const DWORD tempLen = GetTempPathW(MAX_PATH, tempBase);
    if (tempLen == 0u || tempLen >= MAX_PATH) {
        return false;
    }
    const std::filesystem::path sweepDir =
        std::filesystem::path(tempBase) /
        (L"pcsh_psolib_sweep_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
         std::to_wstring(GetTickCount64()));
    std::error_code ec;
    std::filesystem::create_directories(sweepDir, ec);
    if (ec) {
        return false;
    }
    auto createMarkerFile = [](const std::filesystem::path& p, HANDLE* keepOpen) -> bool {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }
        if (keepOpen) {
            *keepOpen = h;
        } else {
            CloseHandle(h);
        }
        return true;
    };

    DWORD deadPid = 0xFFFFFFFCu;
    while (deadPid > 4u && detail::IsPipelineCacheProcessAlive(deadPid)) {
        deadPid -= 4u;
    }
    const std::filesystem::path liveLib = sweepDir / fileName;
    const std::filesystem::path liveTmp =
        sweepDir / (fileName + L"." + std::to_wstring(GetCurrentProcessId()) + L".100.0.tmp");
    const std::filesystem::path deadTmp =
        sweepDir / (fileName + L"." + std::to_wstring(deadPid) + L".100.0.tmp");
    const std::filesystem::path lockedDeadTmp =
        sweepDir / (fileName + L"." + std::to_wstring(deadPid) + L".200.0.tmp");

    HANDLE lockedHandle = INVALID_HANDLE_VALUE;
    const bool setupOk =
        !detail::IsPipelineCacheProcessAlive(deadPid) &&
        createMarkerFile(liveLib, nullptr) &&
        createMarkerFile(liveTmp, nullptr) &&
        createMarkerFile(deadTmp, nullptr) &&
        createMarkerFile(lockedDeadTmp, &lockedHandle);
    ok = ok && setupOk;
    if (setupOk) {
        const size_t swept = detail::SweepStalePipelineLibraryTempFiles(sweepDir);
        ok = ok && swept == 1u &&
            GetFileAttributesW(deadTmp.c_str()) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(liveLib.c_str()) != INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(liveTmp.c_str()) != INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(lockedDeadTmp.c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    if (lockedHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(lockedHandle);
    }
    std::filesystem::remove_all(sweepDir, ec);

    std::printf("%s shared pipeline library file contract\n", ok ? "PASS" : "FAIL");
    return ok;
}
} // namespace

static bool CheckPreciseDirectHeapRecordValidation(const std::vector<uint8_t>& baseline)
{
    bool ok = true;

    // Contract: bit 11..14 require target flag bit 4, and sub-bits require sentinel bit 11.
    {
        auto missingTargetFlag = baseline;
        Put(missingTargetFlag, kHeader + 52u, kFeatPreciseDirectHeapClass);
        Put(missingTargetFlag, kPayload + 104u, kFeatPreciseDirectHeapClass);
        ok = Check("precise feature without target flag", missingTargetFlag, Expected::RejectRecord) && ok;

        auto missingSentinel = baseline;
        Put(missingSentinel, 16u, (32u << 8u) | kPreciseDirectHeapTargetFlag);
        Put(missingSentinel, kPayload + 12u, (32u << 8u) | kPreciseDirectHeapTargetFlag);
        Put(missingSentinel, kHeader + 52u, kFeatDirectResourceHeapRead);
        Put(missingSentinel, kPayload + 104u, kFeatDirectResourceHeapRead);
        ok = Check("precise sub-bit without sentinel", missingSentinel, Expected::RejectRecord) && ok;

        auto validPrecise = baseline;
        Put(validPrecise, 16u, (32u << 8u) | kPreciseDirectHeapTargetFlag);
        Put(validPrecise, kPayload + 12u, (32u << 8u) | kPreciseDirectHeapTargetFlag);
        const uint32_t mask = kFeatDirectHeap | kFeatPreciseDirectHeapClass | kFeatDirectResourceHeapRead;
        Put(validPrecise, kHeader + 52u, mask);
        Put(validPrecise, kPayload + 104u, mask);
        ok = Check("valid precise direct heap record", validPrecise, Expected::Load) && ok;

        // Resource-kind bits 15..18 require target flag bit 5 and matching parent read/uav bit.
        auto missingKindFlag = baseline;
        Put(missingKindFlag, 16u, (32u << 8u) | kPreciseDirectHeapTargetFlag);
        Put(missingKindFlag, kPayload + 12u, (32u << 8u) | kPreciseDirectHeapTargetFlag);
        const uint32_t texReadMask =
            kFeatDirectHeap | kFeatPreciseDirectHeapClass |
            kFeatDirectResourceHeapRead | kFeatDirectResourceHeapTextureRead;
        Put(missingKindFlag, kHeader + 52u, texReadMask);
        Put(missingKindFlag, kPayload + 104u, texReadMask);
        ok = Check("resource-kind bit without target flag bit 5", missingKindFlag, Expected::RejectRecord) && ok;

        auto orphanKindBit = baseline;
        const uint32_t kindTargetFlags =
            (32u << 8u) | kPreciseDirectHeapTargetFlag | kResourceKindClassTargetFlag;
        Put(orphanKindBit, 16u, kindTargetFlags);
        Put(orphanKindBit, kPayload + 12u, kindTargetFlags);
        const uint32_t orphanMask =
            kFeatDirectHeap | kFeatPreciseDirectHeapClass | kFeatDirectResourceHeapTextureRead;
        Put(orphanKindBit, kHeader + 52u, orphanMask);
        Put(orphanKindBit, kPayload + 104u, orphanMask);
        ok = Check("resource-kind texture read without parent bit 12", orphanKindBit, Expected::RejectRecord) && ok;

        auto validKind = baseline;
        Put(validKind, 16u, kindTargetFlags);
        Put(validKind, kPayload + 12u, kindTargetFlags);
        Put(validKind, kHeader + 52u, texReadMask);
        Put(validKind, kPayload + 104u, texReadMask);
        ok = Check("valid resource-kind texture read record", validKind, Expected::Load) && ok;
    }

    return ok;
}

static bool TestPreciseDirectHeapClassification(bool expectedEnabled)
{
    using pc_compat::scarlett_compute::ClassifyComputeResourceAccess;
    using pc_compat::translated_gfx::ClassifyGraphicsUavAccess;

    // Check the latched startup mode before selecting independent expectations.
    if (const bool actual = PreciseDirectHeapEnabledByEnv(); actual != expectedEnabled) {
        std::printf("FAIL precise direct heap startup: expected=%d actual=%d\n", expectedEnabled, actual);
        return false;
    }
    bool ok = true;
    if (expectedEnabled) {
    const uint32_t tableOnly = kFeatDirectHeap | kFeatSlotStrides | kFeatPreciseDirectHeapClass;
    ok = !UsesDirectResourceHeap(tableOnly) && !UsesDirectResourceHeapUav(tableOnly) &&
         !UsesDirectResourceHeapBufferRead(tableOnly) && !UsesDirectResourceHeapTextureRead(tableOnly) &&
         !UsesDirectResourceHeapBufferUav(tableOnly) && !UsesDirectResourceHeapTextureUav(tableOnly) &&
         !UsesDirectSamplerHeap(tableOnly) && !NeedsBindlessHeapUmaRefresh(tableOnly) && ok;

    // Texture-only direct ResourceHeap read MUST NOT trigger bindless buffer UMA refresh.
    const uint32_t texReadOnly =
        tableOnly | kFeatDirectResourceHeapRead | kFeatDirectResourceHeapTextureRead;
    ok = UsesDirectResourceHeap(texReadOnly) &&
         !UsesDirectResourceHeapBufferRead(texReadOnly) &&
         UsesDirectResourceHeapTextureRead(texReadOnly) &&
         !NeedsBindlessHeapUmaRefresh(texReadOnly) && ok;

    // Buffer direct ResourceHeap read MUST trigger bindless buffer UMA refresh.
    const uint32_t bufReadOnly =
        tableOnly | kFeatDirectResourceHeapRead | kFeatDirectResourceHeapBufferRead;
    ok = UsesDirectResourceHeap(bufReadOnly) &&
         UsesDirectResourceHeapBufferRead(bufReadOnly) &&
         !UsesDirectResourceHeapTextureRead(bufReadOnly) &&
         NeedsBindlessHeapUmaRefresh(bufReadOnly) && ok;

    // Texture-only ResourceHeap UAV must NOT mark opaqueBufferUavAccess.
    const uint32_t texUavOnly =
        kFeatDirectHeap | kFeatPreciseDirectHeapClass |
        kFeatDirectResourceHeapUav | kFeatDirectResourceHeapTextureUav;
    ok = UsesDirectResourceHeapUav(texUavOnly) &&
         !UsesDirectResourceHeapBufferUav(texUavOnly) &&
         UsesDirectResourceHeapTextureUav(texUavOnly) &&
         !NeedsBindlessHeapUmaRefresh(texUavOnly) && ok;

    // Per-table access-flags helpers (static texture-only & dynamic buffer-only).
    TranslatedTableSpan texOnlySpan{1u, false, 8u,
        static_cast<uint8_t>(pc_compat::kPcshTableAccessClassified | pc_compat::kPcshTableAccessTextureSrv)};
    ok = texOnlySpan.HasExactAccessFlags() && !texOnlySpan.MayAccessBufferSrv() &&
         texOnlySpan.MayAccessTextureSrv() && !texOnlySpan.MayAccessAnyUav() &&
         !texOnlySpan.MayAccessCbv() && !texOnlySpan.IsDynamicSpan() && ok;
    TranslatedTableSpan dynBufSpan{2u, false, 0u,
        static_cast<uint8_t>(pc_compat::kPcshTableAccessClassified |
                             pc_compat::kPcshTableAccessBufferSrv |
                             pc_compat::kPcshTableAccessDynamicSpan)};
    ok = dynBufSpan.HasExactAccessFlags() && dynBufSpan.MayAccessBufferSrv() &&
         !dynBufSpan.MayAccessTextureSrv() && !dynBufSpan.MayAccessAnyUav() &&
         dynBufSpan.IsDynamicSpan() && ok;

    const uint32_t resReadOnly = tableOnly | kFeatDirectResourceHeapRead;
    ok = UsesDirectResourceHeap(resReadOnly) && !UsesDirectResourceHeapUav(resReadOnly) &&
         !UsesDirectSamplerHeap(resReadOnly) && NeedsBindlessHeapUmaRefresh(resReadOnly) && ok;

    const uint32_t resUav = kFeatDirectHeap | kFeatPreciseDirectHeapClass | kFeatDirectResourceHeapUav;
    ok = UsesDirectResourceHeap(resUav) && UsesDirectResourceHeapUav(resUav) &&
         !UsesDirectSamplerHeap(resUav) && NeedsBindlessHeapUmaRefresh(resUav) && ok;

    const uint32_t sampOnly = kFeatDirectHeap | kFeatPreciseDirectHeapClass | kFeatDirectSamplerHeap;
    ok = !UsesDirectResourceHeap(sampOnly) && !UsesDirectResourceHeapUav(sampOnly) &&
         UsesDirectSamplerHeap(sampOnly) && !NeedsBindlessHeapUmaRefresh(sampOnly) && ok;

    // Table-only translated shader writing a UAV through a bound root table (psv.uavCount == 0,
    // psv.hasDirectHeapOp == true from SM6.6 createHandleFromHeap): must NOT be opaque.
    pc_compat::ComputePsv0Counts tableUavPsv{};
    tableUavPsv.parsed = true;
    tableUavPsv.dxilOpsParsed = true;
    tableUavPsv.hasDirectHeapOp = true;
    tableUavPsv.hasBufferUavWriteOp = true;
    TranslatedComputePlan tableUavPlan{};
    tableUavPlan.featureMask = tableOnly;
    tableUavPlan.cs.featureMask = tableOnly;
    tableUavPlan.cs.userData.emplace_back().rootKind = kRootKindTable;
    const auto tableUavAccess = ClassifyComputeResourceAccess(tableUavPlan, tableUavPsv);
    ok = tableUavAccess.mayWriteBufferUav && !tableUavAccess.opaqueBufferUavAccess &&
         !tableUavAccess.opaqueUavOrdering &&
         !tableUavAccess.NeedsGlobalBarrier(false, false, false) &&
         tableUavAccess.NeedsGlobalBarrier(false, true, false) && ok;

    // SlotMemory page reads with an ordinary table UAV still require ordering,
    // while only the table descriptors can contribute title writes.
    auto readPagesPlan = tableUavPlan;
    readPagesPlan.cs.featureMask |= kFeatSlotMemory | kFeatSlotMemoryReadOnly;
    const auto readPages = ClassifyComputeResourceAccess(readPagesPlan, tableUavPsv);
    ok = readPages.mayWriteBufferUav && !readPages.HasUnknownBufferWrites(false, false) &&
         readPages.HasUnknownBufferWrites(true, false) && readPages.opaqueUavOrdering &&
         readPages.NeedsGlobalBarrier(false, false, false) && ok;
    readPagesPlan.cs.featureMask &= ~kFeatSlotMemoryReadOnly;
    ok = ClassifyComputeResourceAccess(readPagesPlan, tableUavPsv).HasUnknownBufferWrites(false, false) && ok;
    readPagesPlan.cs.featureMask |= kFeatSlotMemoryReadOnly | kFeatDirectResourceHeapUav |
        kFeatDirectResourceHeapBufferUav;
    ok = ClassifyComputeResourceAccess(readPagesPlan, tableUavPsv).HasUnknownBufferWrites(false, false) && ok;

    // Same shader WITHOUT a bound table or PSV UAV or root UAV must fail closed (opaque).
    tableUavPlan.cs.userData.clear();
    const auto unreflectedAccess = ClassifyComputeResourceAccess(tableUavPlan, tableUavPsv);
    ok = unreflectedAccess.opaqueBufferUavAccess && unreflectedAccess.opaqueUavOrdering && ok;

    // True ResourceHeap UAV shader must be opaque even with a bound table.
    tableUavPlan.cs.userData.emplace_back().rootKind = kRootKindTable;
    tableUavPlan.featureMask = resUav;
    tableUavPlan.cs.featureMask = resUav;
    const auto heapUavAccess = ClassifyComputeResourceAccess(tableUavPlan, tableUavPsv);
    ok = heapUavAccess.opaqueBufferUavAccess && heapUavAccess.opaqueUavOrdering &&
         heapUavAccess.NeedsGlobalBarrier(false, false, false) && ok;

    // Read-only ResourceHeap UAV (load-only, no DXIL write op) still requires UAV ordering.
    pc_compat::ComputePsv0Counts readOnlyHeapUavPsv{};
    readOnlyHeapUavPsv.parsed = true;
    readOnlyHeapUavPsv.dxilOpsParsed = true;
    readOnlyHeapUavPsv.hasDirectHeapOp = true;
    const auto readOnlyHeapUav = ClassifyComputeResourceAccess(tableUavPlan, readOnlyHeapUavPsv);
    ok = !readOnlyHeapUav.mayWriteUav && readOnlyHeapUav.mayAccessUav &&
         readOnlyHeapUav.opaqueUavOrdering &&
         readOnlyHeapUav.NeedsGlobalBarrier(false, false, false) && ok;

    // Graphics table-only pixel UAV write must NOT be opaque.
    TranslatedGraphicsPlan gfxPlan{};
    gfxPlan.featureMask = tableOnly;
    gfxPlan.vs.featureMask = tableOnly;
    gfxPlan.vs.psv0.parsed = true;
    gfxPlan.vs.psv0.dxilOpsParsed = true;
    gfxPlan.hasPs = true;
    gfxPlan.ps.featureMask = tableOnly;
    gfxPlan.ps.psv0 = tableUavPsv;
    gfxPlan.ps.userData.emplace_back().rootKind = kRootKindTable;
    const auto gfxAccess = ClassifyGraphicsUavAccess(gfxPlan);
    ok = gfxAccess.writes.buffer && !gfxAccess.opaque.buffer && !gfxAccess.writes.texture && ok;

    // Mixed precise + legacy stages strip precise sentinel on merge.
    ok = (MergeStageFeatureMasks(tableOnly, kFeatDirectHeap) & kFeatPreciseDirectHeapClass) == 0u &&
         (MergeStageFeatureMasks(tableOnly, sampOnly) & kFeatPreciseDirectHeapClass) != 0u && ok;

    } else {
        // Legacy semantics under startup env PC_COMPAT_D3D12_PRECISE_DIRECT_HEAP=0.
        const uint32_t tableOnly = kFeatDirectHeap | kFeatSlotStrides | kFeatPreciseDirectHeapClass;
        ok = UsesDirectResourceHeap(tableOnly) && UsesDirectResourceHeapUav(tableOnly) &&
             UsesDirectSamplerHeap(tableOnly) && NeedsBindlessHeapUmaRefresh(tableOnly) && ok;
        pc_compat::ComputePsv0Counts tableUavPsv{};
        tableUavPsv.parsed = true;
        tableUavPsv.dxilOpsParsed = true;
        tableUavPsv.hasDirectHeapOp = true;
        tableUavPsv.hasBufferUavWriteOp = true;
        TranslatedComputePlan tableUavPlan{};
        tableUavPlan.featureMask = tableOnly;
        tableUavPlan.cs.featureMask = tableOnly;
        tableUavPlan.cs.userData.emplace_back().rootKind = kRootKindTable;
        const auto legacyFallback = ClassifyComputeResourceAccess(tableUavPlan, tableUavPsv);
        ok = legacyFallback.opaqueBufferUavAccess && legacyFallback.opaqueUavOrdering && ok;
    }

    std::printf("%s precise direct heap classification and A/B fallback (startup=%d)\n",
        ok ? "PASS" : "FAIL", expectedEnabled);
    return ok;
}

static bool CheckSlotViewAddressesContractAndGpuOracle(const std::vector<uint8_t>& baseline)
{
    using Microsoft::WRL::ComPtr;
    bool ok = true;

    // 1. PCSH ABI constants & reject-mask contract for kFeatSlotViewAddresses (t251, space1).
    ok = (kFeatSlotViewAddresses == (1u << 19u)) &&
         (kSlotViewAddressesRegister == 251u) &&
         (kMinSyntheticRootSlot == 251u) &&
         (kViewAddressTableEntries == (1u << 21u)) &&
         (kViewAddressEntryBytes == 8u) &&
         (kViewAddressTableBytes == 16ull * 1024ull * 1024ull) &&
         ((kKnownPcshFeatures & kFeatSlotViewAddresses) != 0u) &&
         ((kDefaultRejectFeatureMask & kFeatSlotViewAddresses) != 0u) &&
         ((kRejectFeatureMaskWithStrides & kFeatSlotViewAddresses) == 0u) && ok;

    // 2. PCSH v2 pack record carrying kFeatSlotViewAddresses loads under
    //    kRejectFeatureMaskWithStrides and fails closed under kDefaultRejectFeatureMask.
    {
        auto viewAddrPack = baseline;
        std::vector<uint8_t> source(64u, 0u);
        std::memcpy(source.data(), "DXBC", 4u);
        source[4] = 0x51u;
        Put(source, 20u, 1u);
        Put(source, 24u, 32u);
        const auto sha = pc_compat::ComputeSha256Array(source.data(), 32u);
        std::memcpy(viewAddrPack.data() + kHeader, sha.data(), sha.size());
        std::memset(viewAddrPack.data() + kHeader + kIndex, 0xFF, 32u);
        std::memcpy(viewAddrPack.data() + kPayload + 56u, sha.data(), sha.size());
        Put(viewAddrPack, kHeader + 52u, kFeatSlotViewAddresses);
        Put(viewAddrPack, kPayload + 104u, kFeatSlotViewAddresses);

        TempFile file;
        PackCache pack;
        if (!file.path[0] || !file.Write(viewAddrPack) || !pack.Open(file.path)) {
            std::puts("FAIL kFeatSlotViewAddresses pack open");
            return false;
        }
        const D3D12_SHADER_BYTECODE shader{source.data(), source.size()};
        TranslatedShaderRecord rec{};
        const bool rejectedByDefault = !pack.TryLoad(Stage::Compute, shader, rec, kDefaultRejectFeatureMask);
        const bool loadedWithStrides = pack.TryLoad(Stage::Compute, shader, rec, kRejectFeatureMaskWithStrides) &&
            rec.featureMask == kFeatSlotViewAddresses;
        pack.Close();
        ok = rejectedByDefault && loadedWithStrides && ok;
    }

    // 3. Root signature synthesis for t251, space1 + real D3D12 GPU compute readback oracle.
    const HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const HMODULE d3dcomp = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto createFactory = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    const auto createDevice = d3d12 ? reinterpret_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
        LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    const auto compileFn = d3dcomp ? reinterpret_cast<D3DCompileFn>(
        GetProcAddress(d3dcomp, "D3DCompile")) : nullptr;

    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> warp;
    ComPtr<ID3D12Device> device;
    if (!createFactory || !createDevice || !compileFn ||
        FAILED(createFactory(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(createDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
        std::puts("FAIL kFeatSlotViewAddresses GPU oracle: cannot initialize D3D12/WARP/d3dcompiler");
        return false;
    }
    const ScopedDeviceTranslationCacheCleanup cleanup(device.Get());

    TranslatedShaderRecord record{};
    record.stage = Stage::Compute;
    record.featureMask = kFeatSlotViewAddresses | kFeatRootDescriptors;
    record.userDataDwords = 4u;
    record.rootSrvs = {kSlotViewAddressesRegister};
    record.rootUavs = {0u};
    const StageSynthesisInput stage[] = {{&record, D3D12_SHADER_VISIBILITY_ALL}};

    // Must fail closed when caller supplies strides == nullptr.
    {
        std::vector<DesktopRootDescriptorBind> noStrideRoots;
        ComPtr<ID3D12RootSignature> noStrideRs;
        const HRESULT failHr = SynthesizeTranslatedRootSignatureWithStrides(
            device.Get(), stage, false, noStrideRoots, noStrideRs.GetAddressOf(), nullptr, nullptr);
        ok = (failHr == DXGI_ERROR_UNSUPPORTED) && !noStrideRs && ok;
    }

    // With strides != nullptr: u0 -> desktop param 1, t251 -> desktop param 2 (not in rootDescriptors,
    // and strides.Required() stays false so no stride table is allocated for a t251-only shader).
    std::vector<DesktopRootDescriptorBind> roots;
    ComPtr<ID3D12RootSignature> rootSig;
    TranslatedStrideBindings strides{};
    std::array<uint8_t, 32> viewAddrIdentity{};
    if (FAILED(SynthesizeTranslatedRootSignatureWithStrides(
            device.Get(), stage, false, roots, rootSig.GetAddressOf(), &strides, nullptr, &viewAddrIdentity)) ||
        !rootSig) {
        std::puts("FAIL kFeatSlotViewAddresses root signature synthesis");
        return false;
    }
    ok = (roots.size() == 1u) &&
         (roots[0].titleSlot == 0u) &&
         (roots[0].desktopParamIndex == 1u) &&
         (roots[0].paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) &&
         (strides.slotViewAddressesParamIndex == 2u) &&
         strides.HasViewAddresses() &&
         !strides.Required() &&
         (strides.slotStridesParamIndex == UINT_MAX) &&
         (strides.slotTableStridesParamIndex == UINT_MAX) && ok;

    // Combined t251 + t252 + t255 ordering and distinct root identity.
    {
        TranslatedShaderRecord combined = record;
        combined.featureMask |= kFeatSlotStrides | kFeatSlotTableStrides;
        const StageSynthesisInput combinedStage[] = {{&combined, D3D12_SHADER_VISIBILITY_ALL}};
        std::vector<DesktopRootDescriptorBind> combinedRoots;
        ComPtr<ID3D12RootSignature> combinedRs;
        TranslatedStrideBindings combinedStrides{};
        std::array<uint8_t, 32> combinedIdentity{};
        const HRESULT combHr = SynthesizeTranslatedRootSignatureWithStrides(
            device.Get(), combinedStage, false, combinedRoots, combinedRs.GetAddressOf(),
            &combinedStrides, nullptr, &combinedIdentity);
        ok = SUCCEEDED(combHr) && combinedRs &&
             (combinedRoots.size() == 1u) &&
             (combinedStrides.slotViewAddressesParamIndex == 2u) &&
             (combinedStrides.slotTableStridesParamIndex == 3u) &&
             (combinedStrides.slotStridesParamIndex == 4u) &&
             (combinedIdentity != viewAddrIdentity) && ok;
    }

    // Real GPU compute readback oracle exercising the synthesized t251, space1 root signature.
    static constexpr char kOracleHlsl[] =
        "cbuffer UserData : register(b0, space0) { uint4 g_slots; };\n"
        "ByteAddressBuffer g_viewAddresses : register(t251, space1);\n"
        "RWByteAddressBuffer g_out : register(u0, space1);\n"
        "[numthreads(4, 1, 1)]\n"
        "void main(uint3 tid : SV_DispatchThreadID) {\n"
        "    uint slot = (tid.x == 0u) ? g_slots.x :\n"
        "                (tid.x == 1u) ? g_slots.y :\n"
        "                (tid.x == 2u) ? g_slots.z : g_slots.w;\n"
        "    uint clamped = min(slot, 2097151u);\n"
        "    uint2 va = g_viewAddresses.Load2(clamped << 3u);\n"
        "    g_out.Store2(tid.x * 8u, va);\n"
        "}\n";
    ComPtr<ID3DBlob> csBlob;
    ComPtr<ID3DBlob> errBlob;
    if (FAILED(compileFn(kOracleHlsl, sizeof(kOracleHlsl) - 1u, "slot_view_addresses_oracle.hlsl",
                         nullptr, nullptr, "main", "cs_5_1", 0u, 0u, &csBlob, &errBlob)) || !csBlob) {
        std::printf("FAIL kFeatSlotViewAddresses HLSL compile: %s\n",
                    errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "unknown");
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSig.Get();
    psoDesc.CS = {csBlob->GetBufferPointer(), csBlob->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) || !pso) {
        std::puts("FAIL kFeatSlotViewAddresses CreateComputePipelineState");
        return false;
    }

    const D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_HEAP_PROPERTIES readbackHeap{D3D12_HEAP_TYPE_READBACK,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC viewAddrDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kViewAddressTableBytes,
        1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    const D3D12_RESOURCE_DESC outDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull,
        1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const D3D12_RESOURCE_DESC rbDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull,
        1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};

    ComPtr<ID3D12Resource> viewAddrBuf;
    ComPtr<ID3D12Resource> outBuf;
    ComPtr<ID3D12Resource> rbBuf;
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &viewAddrDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&viewAddrBuf))) ||
        FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &outDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&outBuf))) ||
        FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf))) ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0u, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("FAIL kFeatSlotViewAddresses GPU resource/queue setup");
        return false;
    }

    void* mappedTable = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED(viewAddrBuf->Map(0u, &noRead, &mappedTable)) || !mappedTable) {
        std::puts("FAIL kFeatSlotViewAddresses Map");
        return false;
    }
    auto* const table = static_cast<uint64_t*>(mappedTable);
    std::memset(table, 0, static_cast<size_t>(kViewAddressTableBytes));
    constexpr uint64_t kSrvVa = 0x0000001234567890ull;
    constexpr uint64_t kUavVa = 0x0000009ABCDEF040ull;
    constexpr uint64_t kClampVa = 0x00000055AA112233ull;
    constexpr uint32_t kSlotSrv = 7u;
    constexpr uint32_t kSlotUav = 19u;
    constexpr uint32_t kSlotNull = 42u;
    constexpr uint32_t kSlotOob = 0x00300000u;
    table[kSlotSrv] = kSrvVa;
    table[kSlotUav] = kUavVa;
    table[kSlotNull] = 0ull;
    table[kViewAddressTableEntries - 1u] = kClampVa;

    auto runDispatchAndCheck = [&](UINT64 fenceVal, const uint32_t slots[4], const uint64_t want[4],
                                   bool needReset) -> bool {
        if (needReset) {
            if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) {
                return false;
            }
            D3D12_RESOURCE_BARRIER toUav{};
            toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toUav.Transition = {outBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            list->ResourceBarrier(1u, &toUav);
        }
        list->SetComputeRootSignature(rootSig.Get());
        list->SetPipelineState(pso.Get());
        list->SetComputeRoot32BitConstants(0u, 4u, slots, 0u);
        list->SetComputeRootUnorderedAccessView(roots[0].desktopParamIndex, outBuf->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(strides.slotViewAddressesParamIndex, viewAddrBuf->GetGPUVirtualAddress());
        list->Dispatch(1u, 1u, 1u);

        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition = {outBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &toCopy);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, outBuf.Get(), 0ull, 32ull);
        if (FAILED(list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1u, lists);
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, nullptr))) {
            return false;
        }
        void* rbMapped = nullptr;
        const D3D12_RANGE rdRange{0u, 32u};
        if (FAILED(rbBuf->Map(0u, &rdRange, &rbMapped)) || !rbMapped) {
            return false;
        }
        uint64_t got[4]{};
        std::memcpy(got, rbMapped, sizeof(got));
        rbBuf->Unmap(0u, &noRead);
        return got[0] == want[0] && got[1] == want[1] && got[2] == want[2] && got[3] == want[3];
    };

    const uint32_t querySlots[4]{kSlotSrv, kSlotUav, kSlotNull, kSlotOob};
    const uint64_t wantPass1[4]{kSrvVa, kUavVa, 0ull, kClampVa};
    const bool pass1Ok = runDispatchAndCheck(1ull, querySlots, wantPass1, false);

    // Mutate live mapped table (clear slot 7 to null, copy/update slot 19) and verify coherent readback.
    constexpr uint64_t kUpdatedVa = 0x0000004433221100ull;
    table[kSlotSrv] = 0ull;
    table[kSlotUav] = kUpdatedVa;
    const uint64_t wantPass2[4]{0ull, kUpdatedVa, 0ull, kClampVa};
    const bool pass2Ok = pass1Ok && runDispatchAndCheck(2ull, querySlots, wantPass2, true);
    viewAddrBuf->Unmap(0u, nullptr);

    ok = pass1Ok && pass2Ok && ok;
    std::printf("%s kFeatSlotViewAddresses (t251, space1) PCSH contract and GPU readback oracle\n",
                ok ? "PASS" : "FAIL");
    return ok;
}

bool CheckExactHostPsoIdentity()
{
    // Cache identity must survive allocations/processes, but change when
    // host code, root layout, shader stage, or fixed state changes.
    TranslatedShaderRecord a{}, b{};
    a.dxil = MakeOwnedTestDxil({1u, 2u, 3u});
    b.dxil = MakeOwnedTestDxil({1u, 2u, 3u});
    const uint8_t root[] = {4u, 5u, 6u};
    const uint8_t changedRoot[] = {4u, 5u, 7u};
    StageSynthesisInput sa[] = {{&a, D3D12_SHADER_VISIBILITY_ALL}};
    StageSynthesisInput sb[] = {{&b, D3D12_SHADER_VISIBILITY_ALL}};
    const auto identity = HostPipelineIdentity(root, sizeof(root), sa);
    bool stable = identity == HostPipelineIdentity(root, sizeof(root), sb) &&
        identity != HostPipelineIdentity(changedRoot, sizeof(changedRoot), sa);
    b.dxil = MakeOwnedTestDxil({0u, 2u, 3u});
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
    return stable;
}

bool CheckPackAndRecordValidation(const std::vector<uint8_t>& baseline)
{
    bool ok = true;
    auto mutate = [&](const char* name, size_t offset, uint32_t value, Expected expected) {
        auto bytes = baseline;
        Put(bytes, offset, value);
        ok = Check(name, bytes, expected) && ok;
    };
    mutate("unsupported target wave", 16u, 48u << 8u, Expected::RejectPack);
    mutate("unknown target flag", 16u, (32u << 8u) | (1u << 16u), Expected::RejectPack);
    mutate("rejected legacy record v1", kPayload + 4u, 1u, Expected::RejectRecord);
    auto rawTail = baseline;
    constexpr size_t rawSpan = kPayload + kRecord;
    rawTail.insert(rawTail.begin() + rawSpan, 8u, uint8_t{0u});
    Put(rawTail, kHeader + 64u, static_cast<uint32_t>(kRecord + 8u));
    Put(rawTail, kHeader + kIndex + 56u, uint64_t{rawSpan + 8u});
    constexpr uint32_t rawTailTarget = (32u << 8u) | kResourceKindClassTargetFlag | kRawTailProofTargetFlag;
    Put(rawTail, 16u, rawTailTarget);
    Put(rawTail, 24u, 1000u);
    Put(rawTail, kPayload + 12u, rawTailTarget);
    Put(rawTail, kPayload + 20u, 1000u);
    Put(rawTail, rawSpan + 8u + 12u, rawTailTarget);
    Put(rawTail, rawSpan + 8u + 20u, 1000u);
    constexpr uint8_t rawAccess = pc_compat::kPcshTableAccessClassified | pc_compat::kPcshTableAccessBufferUav;
    Put(rawTail, rawSpan, uint8_t{1u});
    Put(rawTail, rawSpan + 2u, rawAccess);
    Put(rawTail, rawSpan + 3u, uint8_t{3u});
    Put(rawTail, rawSpan + 4u, 14u);
    ok = Check("bounded compute raw tail proof", rawTail, Expected::Load, 3u) && ok;
    auto missingRawFlag = rawTail;
    Put(missingRawFlag, 16u, rawTailTarget & ~kRawTailProofTargetFlag);
    Put(missingRawFlag, kPayload + 12u, rawTailTarget & ~kRawTailProofTargetFlag);
    ok = Check("raw tail mask without target flag", missingRawFlag, Expected::RejectRecord) && ok;
    Put(rawTail, rawSpan + 2u, uint8_t{rawAccess | pc_compat::kPcshTableAccessDynamicSpan});
    ok = Check("raw tail mask on an unbounded table", rawTail, Expected::RejectRecord) && ok;
    auto hwRtTargetFlag = baseline;
    Put(hwRtTargetFlag, 16u, (32u << 8u) | kHwRtRayQueryTargetFlag);
    Put(hwRtTargetFlag, kPayload + 12u, (32u << 8u) | kHwRtRayQueryTargetFlag);
    ok = Check("hw-rt rayquery target flag accepted", hwRtTargetFlag, Expected::Load) && ok;
    auto dynamicTlas = hwRtTargetFlag;
    constexpr uint32_t dynamicFeatures = kFeatHwRtDynamicTlas | kFeatSlotViewAddresses | kFeatDirectHeap;
    constexpr size_t dynamicSrvList = kPayload + 108u + 16u;
    // Two SRV slots followed by their ordinary four-byte record padding.
    dynamicTlas.insert(dynamicTlas.begin() + dynamicSrvList,
                       {kSlotDynamicTlasRegister, kSlotViewAddressesRegister, uint8_t{0}, uint8_t{0}});
    Put(dynamicTlas, kPayload + 40u, 2u);
    Put(dynamicTlas, kPayload + 104u, dynamicFeatures);
    Put(dynamicTlas, kHeader + 52u, dynamicFeatures);
    Put(dynamicTlas, kHeader + 64u, static_cast<uint32_t>(kRecord + 4u));
    Put(dynamicTlas, kHeader + kIndex + 56u, uint64_t{kPayload + kRecord + 4u});
    ok = Check("dynamic TLAS with both SRVs", dynamicTlas, Expected::Load) && ok;
    auto dynamicTriangles = dynamicTlas;
    Put(dynamicTriangles, kPayload + 104u, dynamicFeatures | kFeatHwRtTrianglePositions);
    Put(dynamicTriangles, kHeader + 52u, dynamicFeatures | kFeatHwRtTrianglePositions);
    ok = Check("dynamic TLAS with triangle sidecar", dynamicTriangles, Expected::Load) && ok;
    Put(dynamicTlas, dynamicSrvList, uint8_t{216u});
    ok = Check("dynamic TLAS without native map SRV", dynamicTlas, Expected::RejectRecord) && ok;
    Put(dynamicTlas, dynamicSrvList, kSlotDynamicTlasRegister);
    Put(dynamicTlas, dynamicSrvList + 1u, uint8_t{250u});
    ok = Check("dynamic TLAS without guest VA SRV", dynamicTlas, Expected::RejectRecord) && ok;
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
    auto writes = baseline;
    Put(writes, kHeader + 52u, kFeatUavWriteKinds | kFeatBufferUavWrite);
    Put(writes, kPayload + 104u, kFeatUavWriteKinds | kFeatBufferUavWrite);
    ok = Check("PCSH typed UAV write proof", writes, Expected::Load) && ok;
    Put(writes, kHeader + 52u, kFeatBufferUavWrite);
    Put(writes, kPayload + 104u, kFeatBufferUavWrite);
    ok = Check("PCSH UAV write kind without proof", writes, Expected::RejectRecord) && ok;
    return ok;
}

bool CheckComputeResourceAccess()
{
    bool ok = true;
    using pc_compat::scarlett_compute::ClassifyComputeResourceAccess;
    pc_compat::ComputePsv0Counts psv{};
    TranslatedComputePlan plan{};
    ok = ClassifyComputeResourceAccess(plan, psv).NeedsGlobalBarrier(false, false, false) && ok;
    psv.parsed = true;
    plan.cs.featureMask = kFeatSlotStrides | kFeatSlotTableStrides | kFeatRootIndexedViews;
    plan.cs.userData.emplace_back().rootKind = kRootKindTable;
    ok = !ClassifyComputeResourceAccess(plan, psv).mayWriteUav && ok;
    ok = !ClassifyComputeResourceAccess(plan, psv).HasUnknownWrites(true, true) && ok;
    psv.uavCount = 1u;
    ok = ClassifyComputeResourceAccess(plan, psv).HasUnknownWrites(false, false) && ok;
    plan.cs.featureMask = 0u;
    ok = ClassifyComputeResourceAccess(plan, psv).mayWriteUav &&
        !ClassifyComputeResourceAccess(plan, psv).HasUnknownWrites(false, false) && ok;
    psv.uavCount = 0u;
    plan.featureMask = kFeatDirectHeap;
    ok = ClassifyComputeResourceAccess(plan, psv).NeedsGlobalBarrier(false, false, false) && ok;
    plan.featureMask = 0u;
    plan.memory.slotMemoryParamIndex = 0u;
    ok = ClassifyComputeResourceAccess(plan, psv).NeedsGlobalBarrier(false, false, false) && ok;
    return ok;
}

bool CheckRectListSignatureHash()
{
    using pc_compat::translated_gfx::ComputeRectListSignatureHash;
    using pc_compat::translated_gfx::RectListSignature;
    using pc_compat::translated_gfx::RectListSignatureElement;
    const RectListSignature empty{};
    if (ComputeRectListSignatureHash(empty) != 0x4d25767f9dce13f5ull) return false;
    RectListSignature sig{};
    sig.elements = {
        RectListSignatureElement{"SV_Position", 0u, 1u, 3u, 0u, 3u, 0u, 0u, false},
        RectListSignatureElement{"TEXCOORD", 1u, 0u, 3u, 1u, 3u, 0u, 0u, true},
    };
    return ComputeRectListSignatureHash(sig) == 0xa384fcd5ec0bef39ull;
}

bool CheckRectListPrimitiveIdSignature()
{
    const auto makeSignature = [](bool pixel) {
        constexpr size_t chunk = 36u;
        constexpr size_t payload = chunk + 8u;
        constexpr size_t first = payload + 8u;
        constexpr size_t stride = 32u;
        constexpr char names[] = "SV_Position\0TEXCOORD\0SV_PrimitiveID\0";
        const uint32_t count = pixel ? 4u : 3u;
        const auto strings = first + count * stride;
        std::vector<uint8_t> data(strings + sizeof(names));
        std::memcpy(data.data(), "DXBC", 4u);
        Put(data, 20u, 1u);
        Put(data, 24u, static_cast<uint32_t>(data.size()));
        Put(data, 28u, 1u);
        Put(data, 32u, static_cast<uint32_t>(chunk));
        std::memcpy(data.data() + chunk, pixel ? "ISG1" : "OSG1", 4u);
        Put(data, chunk + 4u, static_cast<uint32_t>(data.size() - payload));
        Put(data, payload, count);
        Put(data, payload + 4u, 8u);
        std::memcpy(data.data() + strings, names, sizeof(names));
        const auto putElement = [&](uint32_t i, uint32_t name, uint32_t semanticIndex,
                                    D3D_NAME semantic, D3D_REGISTER_COMPONENT_TYPE component,
                                    uint32_t reg, uint8_t mask) {
            const size_t element = first + i * stride;
            Put(data, element + 4u, static_cast<uint32_t>(strings - payload) + name);
            Put(data, element + 8u, semanticIndex);
            Put(data, element + 12u, static_cast<uint32_t>(semantic));
            Put(data, element + 16u, static_cast<uint32_t>(component));
            Put(data, element + 20u, reg);
            Put(data, element + 24u, mask);
        };
        putElement(0u, 0u, 0u, D3D_NAME_POSITION, D3D_REGISTER_COMPONENT_FLOAT32, 0u, 15u);
        putElement(1u, 12u, 0u, D3D_NAME_UNDEFINED, D3D_REGISTER_COMPONENT_FLOAT32, 1u, 1u);
        if (pixel) {
            // DXC packs PrimitiveID alongside the nointerpolation TEXCOORD0.
            putElement(2u, 21u, 0u, D3D_NAME_PRIMITIVE_ID, D3D_REGISTER_COMPONENT_UINT32, 1u, 2u);
        }
        putElement(count - 1u, 12u, 1u, D3D_NAME_UNDEFINED, D3D_REGISTER_COMPONENT_FLOAT32, 2u, 3u);
        return data;
    };
    const auto vs = makeSignature(false);
    const auto ps = makeSignature(true);
    pc_compat::translated_gfx::RectListGsCache cache;
    const auto plain = cache.GetOrSynthesize(vs);
    const auto pair = cache.GetOrSynthesize(vs, ps);
    if (!plain || !pair || pair->signatureHash == plain->signatureHash ||
        cache.GetOrSynthesize(vs, ps) != pair) return false;
    std::span<const uint8_t> isg, osg, psv;
    return detail::FindDxbcChunk(pair->dxil, "ISG1", isg) && detail::ReadU32(isg.data()) == 3u &&
        detail::FindDxbcChunk(pair->dxil, "OSG1", osg) && detail::ReadU32(osg.data()) == 4u &&
        detail::ReadU32(osg.data() + 8u + 2u * 32u + 12u) == D3D_NAME_PRIMITIVE_ID &&
        detail::FindDxbcChunk(pair->dxil, "PSV0", psv) && psv[4u + 26u] == 6u;
}

pc_compat::test_runner::CaseResult CheckRectListCoverage()
{
    namespace fixture = pc_compat::test_fixtures;
    using pc_compat::test_runner::CaseResult;
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::translated_gfx;

    ComPtr<ID3D12Device> device;
    if (!fixture::CreateWarpD3D12Device(device)) {
        return CaseResult::Blocked("cannot create WARP device for RECTLIST coverage");
    }
    RectListGsCache gsCache;
    const auto gs = gsCache.GetOrSynthesize(kRectListOracleVs, kRectListOraclePs);
    if (!gs) return CaseResult::Fail("RECTLIST fixture GS synthesis failed");

    RectListSignature vsSignature{};
    if (!ParseVsOutputSignatureFromDxil(kRectListOracleVs, vsSignature)) {
        return CaseResult::Fail("RECTLIST fixture VS signature parsing failed");
    }
    const auto tag = std::ranges::find_if(vsSignature.elements, [](const auto& element) {
        return element.semanticName == "TEXCOORD" && element.semanticIndex == 2u;
    });
    if (tag == vsSignature.elements.end() || tag->componentType != D3D_REGISTER_COMPONENT_FLOAT32 ||
        tag->mask != 0xFu || vsSignature.vsOutputModes[tag->registerIndex] != 2u) {
        return CaseResult::Fail("RECTLIST fixture lost an explicit constant float from VS PSV0");
    }
    std::span<const uint8_t> psv;
    if (!detail::FindDxbcChunk(gs->dxil, "PSV0", psv) || psv.size() < 56u) {
        return CaseResult::Fail("RECTLIST generated GS has no PSV0 signature");
    }
    // The generated GS has no resources. Skip the runtime info, strings and
    // semantic indices to check the interpolation encoded on both sides.
    const size_t resourceCount = 4u + detail::ReadU32(psv.data());
    if (resourceCount > psv.size() - 8u || detail::ReadU32(psv.data() + resourceCount) != 0u) {
        return CaseResult::Fail("RECTLIST generated GS changed its resource-free contract");
    }
    const size_t indices = resourceCount + 8u + detail::ReadU32(psv.data() + resourceCount + 4u);
    if (indices > psv.size() - 4u) return CaseResult::Fail("RECTLIST GS PSV0 indices are truncated");
    const size_t strideAt = indices + 4u + 4ull * detail::ReadU32(psv.data() + indices);
    if (strideAt > psv.size() - 4u) return CaseResult::Fail("RECTLIST GS PSV0 elements are truncated");
    const size_t stride = detail::ReadU32(psv.data() + strideAt);
    const size_t inputs = psv[4u + 28u], outputs = psv[4u + 29u];
    const size_t firstElem = strideAt + 4u;
    if (stride < 16u || inputs + outputs > (psv.size() - firstElem) / stride) {
        return CaseResult::Fail("RECTLIST GS PSV0 element bounds are invalid");
    }
    const auto hasConstantTag = [&](size_t first, size_t count) {
        for (size_t i = first; i < first + count; ++i) {
            const auto* record = psv.data() + firstElem + i * stride;
            if (record[9u] == tag->registerIndex && record[10u] == (0x40u | 4u)) return record[13u] == 1u;
        }
        return false;
    };
    if (!hasConstantTag(0u, inputs) || !hasConstantTag(inputs, outputs)) {
        return CaseResult::Fail("RECTLIST GS did not preserve the float interpolation through both signatures");
    }

    const auto serializeRoot = std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    if (!serializeRoot || FAILED(serializeRoot(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, nullptr)) ||
        FAILED(device->CreateRootSignature(0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                                           IID_PPV_ARGS(&root)))) {
        return CaseResult::Fail("RECTLIST fixture root signature creation failed");
    }

    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root.Get();
    pipeline.VS = {kRectListOracleVs, sizeof(kRectListOracleVs)};
    pipeline.PS = {kRectListOraclePs, sizeof(kRectListOraclePs)};
    ApplyRectListPsoFixedState(pipeline, gs->Bytecode());
    pipeline.SampleMask = UINT_MAX;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.BlendState.RenderTarget[0] = {
        FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP,
        D3D12_COLOR_WRITE_ENABLE_ALL};
    pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = format;
    pipeline.SampleDesc.Count = 1u;
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT psoHr = device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&pso));
    if (FAILED(psoHr)) {
        std::printf("RECTLIST WARP PSO creation HRESULT 0x%08lX\n", static_cast<unsigned long>(psoHr));
        return CaseResult::Fail("RECTLIST fixture PSO creation failed");
    }

    constexpr UINT width = 32u, height = 16u;
    const auto targetDesc = fixture::Texture2DDesc(width, height, format, 1u, 1u,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const auto targetHeap = fixture::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u};
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0u;
    device->GetCopyableFootprints(&targetDesc, 0u, 1u, 0u, &footprint, nullptr, nullptr, &bytes);
    if (FAILED(device->CreateCommittedResource(&targetHeap, D3D12_HEAP_FLAG_NONE,
            &targetDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target))) ||
        FAILED(fixture::CreateCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST, bytes, readback)) ||
        FAILED(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)))) {
        return CaseResult::Fail("RECTLIST fixture target or readback creation failed");
    }

    const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    fixture::CommandQueueFixture queue;
    if (FAILED(queue.Initialize(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, false))) {
        return CaseResult::Fail("RECTLIST fixture command list creation failed");
    }
    auto* list = queue.List();
    constexpr D3D12_VIEWPORT viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
    constexpr D3D12_RECT rect{0, 0, LONG(width), LONG(height)};
    constexpr float clear[4]{};
    list->SetGraphicsRootSignature(root.Get());
    list->SetPipelineState(pso.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1u, &viewport);
    list->RSSetScissorRects(1u, &rect);
    list->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
    list->ClearRenderTargetView(rtv, clear, 0u, nullptr);
    list->DrawInstanced(6u, 1u, 0u, 0u);
    const auto barrier = fixture::TransitionBarrier(target.Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &barrier);
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = footprint;
    list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
    if (FAILED(queue.SubmitAndWait())) return CaseResult::Fail("RECTLIST fixture draw failed");

    const D3D12_RANGE range{0u, static_cast<SIZE_T>(bytes)};
    void* mapped = nullptr;
    if (FAILED(readback->Map(0u, &range, &mapped)) || !mapped) {
        return CaseResult::Fail("RECTLIST fixture readback map failed");
    }
    const auto pixel = [&](UINT x, UINT y) {
        std::array<uint8_t, 4> rgba;
        const auto* base = static_cast<const uint8_t*>(mapped) + footprint.Offset;
        std::memcpy(rgba.data(), base + y * footprint.Footprint.RowPitch + x * 4u, rgba.size());
        return rgba;
    };

    // Both left-hand triangles must agree on front-face direction, provoking tag,
    // interpolated coordinate and primitive ID. The right-hand triangle has a
    // different primitive ID and must not fill the upper-right probe pixel.
    const auto winding = pixel(5u, 9u)[0];
    bool ok = winding == 255u || winding == 64u;
    for (UINT y = 4u; y < 12u; ++y) {
        const uint8_t t = static_cast<uint8_t>(((2u * (y - 4u) + 1u) * 255u + 8u) / 16u);
        const std::array<uint8_t, 4> expected{winding, 255u, t, 255u};
        for (UINT x = 4u; x < 12u; ++x) {
            const auto actual = pixel(x, y);
            if (actual != expected && ok) {
                std::printf("RECTLIST pixel (%u,%u) expected %d/%d/%d/%d, got %d/%d/%d/%d\n", x, y,
                    expected[0], expected[1], expected[2], expected[3], actual[0], actual[1], actual[2], actual[3]);
                ok = false;
            }
        }
    }
    constexpr std::array<uint8_t, 4> empty{};
    ok = ok && pixel(3u, 8u) == empty && pixel(12u, 8u) == empty && pixel(26u, 5u) == empty &&
        pixel(23u, 10u) == std::array<uint8_t, 4>{winding, 255u, 191u, 255u};
    constexpr D3D12_RANGE noWrites{};
    readback->Unmap(0u, &noWrites);
    return ok ? CaseResult::Pass() : CaseResult::Fail("RECTLIST coverage, winding or interpolation mismatch");
}

bool CheckGraphicsRootIndexGate(bool expectedEnabled)
{
    if (GraphicsRootIndexedViewsEnabled() != expectedEnabled) return false;
    auto bytes = MakePack();
    std::vector<uint8_t> source(32u);
    std::memcpy(source.data(), "DXBC", 4u);
    Put(source, 20u, 1u);
    Put(source, 24u, 32u);
    const auto sha = pc_compat::ComputeSha256Array(source.data(), source.size());
    std::memcpy(bytes.data() + kHeader, sha.data(), sha.size());
    std::memset(bytes.data() + kHeader + kIndex, 0xFF, 32u);
    std::memcpy(bytes.data() + kPayload + 56u, sha.data(), sha.size());
    Put(bytes, kHeader + 52u, kFeatRootIndexedViews);
    Put(bytes, kPayload + 104u, kFeatRootIndexedViews);
    TempFile file;
    PackCache pack;
    const D3D12_SHADER_BYTECODE shader{source.data(), source.size()};
    ShaderAuditEntry audit{};
    if (!file.Write(bytes) || !pack.Open(file.path) ||
        pack.FindMatchingEntry(Stage::Compute, shader, 0u, &audit) ||
        audit.rejectedFeatureBits != kFeatRootIndexedViews) return false;
    pack.Close();
    Put(bytes, kHeader + 48u, static_cast<uint32_t>(Stage::Vertex));
    Put(bytes, kPayload + 8u, static_cast<uint32_t>(Stage::Vertex));
    if (!file.Write(bytes) || !pack.Open(file.path)) return false;
    const uint32_t rejectMask = GraphicsRootIndexedViewsEnabled() ? 0u : kFeatRootIndexedViews;
    return (pack.FindMatchingEntry(Stage::Vertex, shader, rejectMask) != nullptr) == expectedEnabled;
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == kPreciseClassificationOnProbe) {
        return TestPreciseDirectHeapClassification(true) ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == kPreciseClassificationOffProbe) {
        return TestPreciseDirectHeapClassification(false) ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == kGraphicsRootIndexOnProbe) {
        return CheckGraphicsRootIndexGate(true) ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == kGraphicsRootIndexOffProbe) {
        return CheckGraphicsRootIndexGate(false) ? 0 : 1;
    }
    namespace tr = pc_compat::test_runner;

    std::vector<uint8_t> baseline;
    auto ensureBaseline = [&]() -> const std::vector<uint8_t>& {
        if (baseline.empty()) {
            baseline = MakePack();
        }
        return baseline;
    };
    auto wrap = [](bool ok, const char* failReason) -> tr::CaseResult {
        return ok ? tr::CaseResult::Pass() : tr::CaseResult::Fail(failReason);
    };

    const std::vector<tr::CaseSpec> cases = {
        {"valid_structural_pack", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Valid PCSH v2 structural pack loads cleanly",
         [&](const tr::CaseContext&) {
             return wrap(Check("valid structural pack", ensureBaseline(), Expected::Load),
                         "valid structural pack failed");
         }},
        {"canonical_lookup", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Canonical SHA and exact linked mesh lookup",
         [&](const tr::CaseContext&) {
             return wrap(CheckCanonicalLookup(), "canonical lookup failed");
         }},
        {"compute_view_bias_root_layout", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Compute view-bias root signature synthesis on WARP",
         [&](const tr::CaseContext&) {
             return wrap(CheckComputeViewBiasRootLayout(), "compute view bias root layout failed");
         }},
        {"exact_host_pso_identity", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Exact host PSO identity hash and cache key formatting",
         [&](const tr::CaseContext&) {
             return wrap(CheckExactHostPsoIdentity(), "exact host PSO identity failed");
         }},
        {"mapped_dxil_lifetime", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Two loads share one mapped DXIL range that survives PackCache close",
         [&](const tr::CaseContext&) { return wrap(CheckMappedDxilLifetime(), "mapped DXIL lifetime failed"); }},
        {"pso_cache_second_chance", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Capacity eviction retains recently used entries",
         [&](const tr::CaseContext&) { return wrap(CheckPsoCacheSecondChance(), "PSO second-chance eviction failed"); }},
        {"stable_pipeline_library_contract", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Stable pipeline library header validation and stale temp sweep",
         [&](const tr::CaseContext&) {
             return wrap(CheckStablePipelineLibraryContract(), "stable pipeline library contract failed");
         }},
        {"rectlist_signature_hash", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "RectList signature FNV-1a fixed vectors (empty and two-element)",
         [&](const tr::CaseContext&) {
             return wrap(CheckRectListSignatureHash(), "rectlist signature hash failed");
         }},
        {"rectlist_primitive_id", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "RECTLIST GS synthesis and packed PrimitiveID output signature",
         [&](const tr::CaseContext&) {
             return wrap(CheckRectListPrimitiveIdSignature(), "rectlist PrimitiveID synthesis failed");
         }},
        {"rectlist_coverage", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "RECTLIST one-ULP coverage, winding, vertex payload and triangle fallback on WARP",
         [](const tr::CaseContext&) { return CheckRectListCoverage(); }},
        {"graphics_root_index_gate", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Root-indexed graphics opt-in leaves the compute PCSH gate closed",
         [&](const tr::CaseContext&) {
             constexpr wchar_t env[] = L"PC_COMPAT_D3D12_GRAPHICS_ROOT_INDEXED_VIEWS";
             return wrap(pc_compat::test_fixtures::RunSelfWithEnvironment(
                             env, L"1", tr::Utf8ToWide(kGraphicsRootIndexOnProbe), 15000u) &&
                         pc_compat::test_fixtures::RunSelfWithEnvironment(
                             env, L"0", tr::Utf8ToWide(kGraphicsRootIndexOffProbe), 15000u),
                         "graphics/compute root-indexed view gates failed");
         }},
        {"pack_and_record_validation", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "PCSH pack header v1, record v1 rejection, and v2/v3/v4 trailer validation",
         [&](const tr::CaseContext&) {
             return wrap(CheckPackAndRecordValidation(ensureBaseline()), "pack and record validation failed");
         }},
        {"compute_resource_access", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Compute UAV and resource-access classification",
         [&](const tr::CaseContext&) {
             return wrap(CheckComputeResourceAccess(), "compute resource access failed");
         }},
        {"guest_compute_thread_group_dimensions", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Original compute PSV0 thread-group dimensions and DispatchX conversion",
         [&](const tr::CaseContext&) {
             return wrap(TestGuestComputeThreadGroupDimensions(), "guest compute thread group dimensions failed");
         }},
        {"psv0_resource_types", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "PSV0 resource type, extended binding, and large table parsing",
         [&](const tr::CaseContext&) {
             return wrap(TestPsv0ResourceTypes(), "PSV0 resource types failed");
         }},
        {"dxil_uav_writes", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "DXIL UAV write operation detection",
         [&](const tr::CaseContext&) {
             return wrap(TestDxilUavWrites(), "DXIL UAV writes failed");
         }},
        {"graphics_resource_access", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Graphics UAV access classification",
         [&](const tr::CaseContext&) {
             return wrap(TestGraphicsResourceAccess(), "graphics resource access failed");
         }},
        {"precise_direct_heap_classification", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Precise direct-heap feature flags and A/B fallback",
         [&](const tr::CaseContext&) {
             constexpr wchar_t env[] = L"PC_COMPAT_D3D12_PRECISE_DIRECT_HEAP";
             const bool records = CheckPreciseDirectHeapRecordValidation(ensureBaseline());
             const bool on = pc_compat::test_fixtures::RunSelfWithEnvironment(
                 env, L"1", tr::Utf8ToWide(kPreciseClassificationOnProbe), 15000u);
             const bool off = pc_compat::test_fixtures::RunSelfWithEnvironment(
                 env, L"0", tr::Utf8ToWide(kPreciseClassificationOffProbe), 15000u);
             return wrap(records && on && off, "precise direct heap classification failed");
         }},
        {"slot_view_addresses_gpu_oracle", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "kFeatSlotViewAddresses (t251, space1) PCSH contract and WARP GPU readback oracle",
         [&](const tr::CaseContext&) {
             return wrap(CheckSlotViewAddressesContractAndGpuOracle(ensureBaseline()),
                         "slot view addresses GPU oracle failed");
         }},
    };

    tr::RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_pcsh_contract_test";
    return tr::RunSuite(cfg, cases, argc, argv);
}
