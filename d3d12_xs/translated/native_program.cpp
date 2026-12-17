#include "native_program.h"
#include "native_compile_cache.h"
#include "compute_shader_compiler.h"
#include "../../common/sha256.h"
#include "../../third_party/libdeflate/include/libdeflate.h"

namespace pc_compat::native_shader {

HRESULT Unpack(Bytes part, Stage stage, Program& out)
{
    using namespace compute_detail;
    NativePayload blob{};
    UINT program = 0, magic = 0, directoryStart = 0;
    if (!ReadPod(part, 0, program) || (program >> 16) != static_cast<UINT>(stage) ||
        !ReadPod(part, 8, magic) || magic != 0x4c495844 ||
        !ReadPod(part, 32, directoryStart) || directoryStart != 36 ||
        InspectNativeDirectory(part, &blob) != ComputeBytecodeFormat::ScarlettNativeProgram)
        return DXGI_ERROR_UNSUPPORTED;
    std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>
        decoder(libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
    if (!decoder) return E_OUTOFMEMORY;
    out.storage.resize(blob.unpacked);
    size_t consumed = 0;
    if (libdeflate_zlib_decompress_ex(decoder.get(), part.data() + blob.offset, blob.packed,
        out.storage.data(), out.storage.size(), &consumed, nullptr) != LIBDEFLATE_SUCCESS ||
        consumed != blob.packed) return DXGI_ERROR_UNSUPPORTED;

    const Bytes stream = out.storage;
    uint32_t version = 0;
    uint64_t length = 0, slots = 0;
    if (stream.size() < 16 || std::memcmp(stream.data(), "FSSM", 4) ||
        !ReadPod(stream, 4, version) || version != 0x101 ||
        !ReadPod(stream, 8, length) || length != stream.size() - 16)
        return DXGI_ERROR_UNSUPPORTED;
    const auto p = stream.subspan(16);
    if (!ReadPod(p, 0, slots) || slots != 6) return DXGI_ERROR_UNSUPPORTED;

    // A program with additional hardware stages needs explicit linkage.
    // Never select a convenient subset of its records.
    size_t selected = 0;
    switch (stage) {
    case Stage::Vertex: selected = 40; break;
    case Stage::Pixel: selected = 48; break;
    // The hardware TS record is a compute launch followed by the
    // task-specific payload size and indirect dispatch stride.
    case Stage::Amplification: selected = 56; break;
    case Stage::Mesh: selected = 72; break;
    case Stage::Compute: selected = 96; break;
    default: return DXGI_ERROR_UNSUPPORTED;
    }
    for (size_t i : {8, 16, 24, 32, 40, 48, 56, 72, 96}) {
        uint64_t offset = 0;
        if (!ReadPod(p, i, offset)) return DXGI_ERROR_UNSUPPORTED;
        if (i == selected) out.record = offset;
        else if (offset != 0xdeadbeefdeadbeefull) return DXGI_ERROR_UNSUPPORTED;
    }
    const auto r = out.record;
    UINT lds = 0, ranges = 0;
    uint64_t start = 0, size = 0, layout = 0, used = 0;
    if (r < 104 || !ContainsRange(p.size(), r, 84) ||
        !ReadPod(p, r, start) || !ReadPod(p, r+8, size) ||
        !ReadPod(p, r+40, layout) || !ReadPod(p, r+48, used) ||
        !ReadPod(p, r+56, ranges) || !ReadPod(p, r+60, out.resources) ||
        !ReadPod(p, r+76, lds) || (lds && stage!=Stage::Compute && stage!=Stage::Mesh) ||
        !size || size%4 || start < r+84 ||
        !ContainsRange(p.size(), start, size) ||
        (ranges && !ContainsRange(p.size(), layout, ranges*20ull)) ||
        (out.resources && !ContainsRange(p.size(), used, out.resources*20ull)))
        return DXGI_ERROR_UNSUPPORTED;
    if (stage==Stage::Amplification) {
        if (start<r+156) return DXGI_ERROR_UNSUPPORTED;
    } else if (stage==Stage::Mesh) {
        // The mesh record extends the vertex table with launch and
        // output limits. These are maxima, never the emitted counts.
        if (start<r+84+0x45c || lds>28672) return DXGI_ERROR_UNSUPPORTED;
    } else if (stage==Stage::Compute) {
        // FSSM records the requested bytes. COMPUTE_PGM_RSRC2 records the
        // allocation rounded up to a 512-byte granule. Require agreement.
        UINT config=0;
        if (start<r+136 || !ReadPod(p,r+120,config) || lds>32768 ||
            ((config>>15)&511)!=(lds+511)/512) return DXGI_ERROR_UNSUPPORTED;
    }
    // Tables may lie in io; only the four named spans must be disjoint.
    // An empty table occupies no span.
    const uint64_t layoutBytes = ranges*20ull, usedBytes = out.resources*20ull;
    if ((r < start+size && start < r+84) ||
        (ranges && r < layout+layoutBytes && layout < r+84) ||
        (out.resources && r < used+usedBytes && used < r+84) ||
        (ranges && start < layout+layoutBytes && layout < start+size) ||
        (out.resources && start < used+usedBytes && used < start+size) ||
        (ranges && out.resources && layout < used+usedBytes && used < layout+layoutBytes))
        return DXGI_ERROR_UNSUPPORTED;
    out.payload = p;
    out.io = p.subspan(r+84, start-r-84);
    out.code = p.subspan(start, size);
    return S_OK;
}

namespace {

NativeFailureCache nativeFailures;

} // namespace

uint64_t NativeFailureCacheHits() noexcept { return nativeFailures.Hits(); }
uint64_t NativeFailureCacheStored() noexcept { return nativeFailures.Stored(); }

HRESULT Compile(std::string source, Stage stage, bool heapIndexed, HostCode& out, PixelProfile pixelProfile)
try {
    static NativeCompileCache<> cache;
    auto& failures = nativeFailures;
    using namespace translated_shader_cache::owned_cpp_compute;
    const auto target = NativeCompileCache<>::TargetOf(stage, heapIndexed, pixelProfile);
    const uint64_t epoch = target.empty() ? 0 : translated_shader_cache::QuerySelfModuleContentHash();
    const NativeFailureCache::Key key{epoch, ComputeSha256Array(source.data(), source.size()),
                                      source.size(), target};
    // Only background prewarm may reuse a remembered deterministic failure.
    // Demand compiles have no such context (or a demand priority) and always
    // execute, preserving NativeCompileCache's delete-on-failure contract.
    const auto* outcome = translated_shader_cache::pso_internal::g_activeCompileOutcome;
    const bool background = outcome && outcome->priority &&
        outcome->priority->load(std::memory_order_relaxed) ==
            translated_shader_cache::PsoCompilePriority::BackgroundPrewarm;
    HRESULT recorded = E_FAIL;
    if (epoch && background && failures.Lookup(key, recorded)) {
        out.reset();
        return recorded;
    }
    NativeCompileFailureClass failureClass = NativeCompileFailureClass::None;
    auto compile = [&failureClass](std::string_view text, const wchar_t* profile,
                                   std::vector<uint8_t>& bytes) noexcept {
        return CompileNativeSource(text, profile, bytes, &failureClass);
    };
    const HRESULT hr = cache.Compile(std::move(source), stage, heapIndexed, out, compile, pixelProfile);
    if (epoch) {
        if (hr == S_OK) {
            failures.Erase(key);
        } else if (!translated_shader_cache::IsRetryablePsoCompileFailure(hr) &&
                   (failureClass == NativeCompileFailureClass::DxcCompile ||
                    failureClass == NativeCompileFailureClass::DxcOutput)) {
            failures.Record(key, hr);
        }
    }
    return hr;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

} // namespace pc_compat::native_shader
