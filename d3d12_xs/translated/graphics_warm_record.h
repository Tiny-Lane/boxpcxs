#pragma once
#include "translated_graphics_bridge.h"
#include "../scarlett_sha256.h"
#include <span>
#include <type_traits>
#include <cstring>

namespace pc_compat::translated_gfx::warm {

// Pointer-free, versioned replay of the final native fixed state. Shader
// bytes and root signatures are reconstructed from the current PCSH pack.
// Never persist a COM address, guest pointer, or a native cached PSO blob.
using Sha = std::array<uint8_t, 32>;
inline constexpr uint32_t kSharedMasksVersion = 1;
inline constexpr uint32_t kIndependentMasksVersion = 2;
inline constexpr size_t kMaxRecordBytes = 16384;
struct Record {
    Sha primary{}, pixel{}, hostIdentity{};
    bool mesh = false, hasPixel = false, depth1 = false, rect = false;
    uint64_t gsIdentity = 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    D3D12_DEPTH_STENCIL_DESC1 ds1{};
    std::optional<StencilFaceMasks> backFaceMasks;

    [[nodiscard]] GraphicsDepthStencilState DepthStencil() const noexcept {
        return {depth1 && ds1.DepthBoundsTestEnable != FALSE, backFaceMasks};
    }
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::vector<std::string> names;
    void Fixup() noexcept {
        for (size_t i = 0; i < elements.size(); ++i)
            elements[i].SemanticName = names[i].empty() ? nullptr : names[i].c_str();
        desc.InputLayout = {elements.data(), static_cast<UINT>(elements.size())};
    }
};

inline std::string Hex(const Sha& digest)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string key(64, '0');
    for (size_t i = 0; i < digest.size(); ++i) {
        key[2*i] = digits[digest[i] >> 4];
        key[2*i+1] = digits[digest[i] & 15];
    }
    return key;
}

template<class F, class D, class S>
bool VisitFixed(F&& field, D& d, S& s)
{
    // Only fixed value fields. Keep this list identical in writer/reader.
    return field(d.BlendState) && field(d.SampleMask) &&
        field(d.RasterizerState) && field(d.DepthStencilState) &&
        field(d.IBStripCutValue) && field(d.PrimitiveTopologyType) &&
        field(d.NumRenderTargets) && field(d.RTVFormats) && field(d.DSVFormat) &&
        field(d.SampleDesc) && field(d.NodeMask) && field(d.Flags) && field(s);
}
template<class F, class E>
bool VisitElement(F&& field, E& e)
{
    return field(e.SemanticIndex) && field(e.Format) && field(e.InputSlot) &&
        field(e.AlignedByteOffset) && field(e.InputSlotClass) && field(e.InstanceDataStepRate);
}

inline bool Encode(const Record& record, std::vector<uint8_t>& bytes)
{
    bytes.clear();
    const auto& d = record.desc;
    if (record.elements.size() != record.names.size() || record.elements.size() > 32 ||
        (record.mesh && (!record.elements.empty() || record.rect)) ||
        d.NumRenderTargets > 8 || !d.SampleDesc.Count) return false;
    const auto field = [&](const auto& v) {
        static_assert(std::is_trivially_copyable_v<std::remove_cvref_t<decltype(v)>>);
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        bytes.insert(bytes.end(), p, p + sizeof(v));
        return true;
    };
    const uint32_t flags = uint32_t(record.mesh) | (uint32_t(record.hasPixel) << 1) |
        (uint32_t(record.depth1) << 2) | (uint32_t(record.rect) << 3);
    const uint32_t version = record.backFaceMasks ? kIndependentMasksVersion : kSharedMasksVersion;
    field(version); field(flags); field(record.primary); field(record.pixel);
    field(record.hostIdentity); field(record.gsIdentity);
    VisitFixed(field, d, record.ds1);
    if (record.backFaceMasks) {
        field(record.backFaceMasks->read);
        field(record.backFaceMasks->write);
    }
    field(static_cast<uint32_t>(record.elements.size()));
    for (size_t i = 0; i < record.elements.size(); ++i) {
        const auto& name = record.names[i];
        if (name.size() > 63 || name.find('\0') != std::string::npos) return false;
        VisitElement(field, record.elements[i]);
        field(static_cast<uint32_t>(name.size()));
        bytes.insert(bytes.end(), name.begin(), name.end());
    }
    return bytes.size() <= kMaxRecordBytes;
}

inline bool Decode(std::span<const uint8_t> bytes, Record& record)
{
    record = {};
    if (bytes.empty() || bytes.size() > kMaxRecordBytes) return false;
    size_t offset = 0;
    const auto field = [&](auto& v) {
        if (sizeof(v) > bytes.size() - offset) return false;
        std::memcpy(&v, bytes.data() + offset, sizeof(v));
        offset += sizeof(v);
        return true;
    };
    uint32_t version{}, flags{}, count{};
    if (!field(version) || (version != kSharedMasksVersion && version != kIndependentMasksVersion) ||
        !field(flags) || flags > 15 || !field(record.primary) || !field(record.pixel) ||
        !field(record.hostIdentity) || !field(record.gsIdentity) ||
        !VisitFixed(field, record.desc, record.ds1)) return false;
    if (version == kIndependentMasksVersion) {
        auto& masks = record.backFaceMasks.emplace();
        if (!field(masks.read) || !field(masks.write)) return false;
        const auto& stencil = record.desc.DepthStencilState;
        if (record.desc.DSVFormat == DXGI_FORMAT_UNKNOWN || !stencil.StencilEnable ||
            (masks.read == stencil.StencilReadMask && masks.write == stencil.StencilWriteMask)) {
            return false;
        }
    }
    if (!field(count) || count > 32) return false;
    record.mesh = (flags & 1) != 0; record.hasPixel = (flags & 2) != 0;
    record.depth1 = (flags & 4) != 0; record.rect = (flags & 8) != 0;
    if ((record.mesh && (count || record.rect)) || record.desc.NumRenderTargets > 8 ||
        !record.desc.SampleDesc.Count) return false;
    record.elements.resize(count);
    record.names.resize(count);
    for (size_t i = 0; i < count; ++i) {
        uint32_t length{};
        if (!VisitElement(field, record.elements[i]) || !field(length) ||
            length > 63 || length > bytes.size() - offset) return false;
        const auto* name = reinterpret_cast<const char*>(bytes.data() + offset);
        if (std::memchr(name, 0, length)) return false;
        record.names[i].assign(name, length);
        offset += length;
    }
    if (offset != bytes.size()) return false;
    record.Fixup();
    return true;
}

} // namespace pc_compat::translated_gfx::warm
