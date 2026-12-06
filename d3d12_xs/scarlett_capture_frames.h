#pragma once

#include <Windows.h>
#include <array>
#include <cwchar>
#include <iterator>

namespace pc_compat::capture_frames {

inline constexpr UINT kMaxTargets = 4u;

inline const std::array<UINT, kMaxTargets>& Targets() noexcept
{
    static const auto frames = []() noexcept -> std::array<UINT, kMaxTargets> {
        wchar_t value[64]{};
        const DWORD length = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_FRAME",
                                                       value, static_cast<DWORD>(std::size(value)));
        if (!length || length >= std::size(value)) return {};

        std::array<UINT, kMaxTargets> result{};
        const wchar_t* cursor = value;
        UINT prior = 0u;
        for (UINT index = 0u; index < result.size(); ++index) {
            wchar_t* end = nullptr;
            const unsigned long frame = std::wcstoul(cursor, &end, 10);
            if (end == cursor || frame <= prior || frame > 100000ul) return {};
            prior = static_cast<UINT>(frame);
            result[index] = prior;
            if (*end == L'\0') return result;
            if (*end != L',') return {};
            cursor = end + 1;
        }
        return {};
    }();
    return frames;
}

inline UINT First() noexcept
{
    return Targets().front();
}

inline UINT Index(UINT scene) noexcept
{
    if (scene != 0u) {
        const auto& frames = Targets();
        for (UINT index = 0u; index < frames.size() && frames[index] != 0u; ++index) {
            if (frames[index] == scene) return index;
        }
    }
    return kMaxTargets;
}

} // namespace pc_compat::capture_frames
