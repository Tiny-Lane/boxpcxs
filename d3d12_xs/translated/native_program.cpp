#include "native_program.h"
#include "compute_shader_compiler.h"
#include "../../third_party/libdeflate/include/libdeflate.h"

#include <functional>
#include <mutex>
#include <unordered_map>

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
    const size_t selected = stage == Stage::Compute ? 96 : stage == Stage::Vertex ? 40 : 48;
    for (size_t i : {8, 16, 24, 32, 40, 48, 72, 96}) {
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
        !ReadPod(p, r+76, lds) || (lds && stage!=Stage::Compute) || !size || size%4 || start < r+84 ||
        !ContainsRange(p.size(), start, size) ||
        (ranges && !ContainsRange(p.size(), layout, ranges*20ull)) ||
        (out.resources && !ContainsRange(p.size(), used, out.resources*20ull)))
        return DXGI_ERROR_UNSUPPORTED;
    if (stage==Stage::Compute) {
        // FSSM records the requested bytes. COMPUTE_PGM_RSRC2 records the
        // allocation rounded up to a 512-byte granule. Require agreement.
        UINT config=0;
        if (start<r+136 || !ReadPod(p,r+120,config) || lds>32768 ||
            ((config>>15)&511)!=(lds+511)/512) return DXGI_ERROR_UNSUPPORTED;
    }
    out.payload = p;
    out.io = p.subspan(r+84, start-r-84);
    out.code = p.subspan(start, size);
    return S_OK;
}

// Key by the full source and target. Each caller still validates its own
// root and bindings. Concurrent identical requests share one DXC invocation.
HRESULT Compile(std::string source, Stage stage, bool heapIndexed, HostCode& out)
{
    struct Shard {
        std::mutex mutex;
        std::unordered_map<std::string, HostCode> entries;
    };
    static std::array<Shard, 4> shards;
    const auto target = stage == Stage::Vertex ? L"vs_6_0" : stage == Stage::Pixel ? L"ps_6_0" :
                        heapIndexed ? L"cs_6_6" : L"cs_6_0";
    source.push_back(static_cast<char>(stage));
    source.push_back(static_cast<char>(heapIndexed));
    auto& shard = shards[std::hash<std::string>{}(source) % shards.size()];
    std::lock_guard lock(shard.mutex);
    auto& cache = shard.entries;
    if (const auto it = cache.find(source); it != cache.end()) {
        out = it->second;
        return S_OK;
    }
    auto code = std::make_shared<std::vector<uint8_t>>();
    const auto hr = translated_shader_cache::owned_cpp_compute::CompileNativeSource(
        std::string_view(source).substr(0, source.size()-2), target, *code);
    if (FAILED(hr)) return hr;
    if (cache.size() >= 32) cache.erase(cache.begin());
    cache.emplace(std::move(source), code);
    out = std::move(code);
    return S_OK;
}

} // namespace pc_compat::native_shader
