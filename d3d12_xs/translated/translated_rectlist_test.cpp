#include "translated_rectlist.h"
#include "translated_graphics_bridge.h"
#include "../scarlett_compute_binding.h"

#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
namespace gfx = pc_compat::translated_gfx;
namespace cache = pc_compat::translated_shader_cache;

void Check(bool ok, const char* expr, int line)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        std::exit(1);
    }
}

void CheckHr(HRESULT hr, const char* expr, int line)
{
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL line %d: HRESULT 0x%08lx (%s)\n",
            line, static_cast<unsigned long>(hr), expr);
        std::exit(1);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define CHECK_HR(expr) CheckHr((expr), #expr, __LINE__)

// Minimal COM interface definitions for Windows SDK dxcompiler.dll / dxil.dll
// used strictly inside this offline test harness (zero runtime dependency).
struct IDxcBlob : IUnknown {
    virtual LPVOID STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};

struct IDxcBlobEncoding : IDxcBlob {
    virtual HRESULT STDMETHODCALLTYPE GetEncoding(BOOL* pKnown, UINT32* pCodePage) = 0;
};

struct IDxcOperationResult : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetStatus(HRESULT* pStatus) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetResult(IDxcBlob** ppResult) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetErrorBuffer(IDxcBlobEncoding** ppErrors) = 0;
};

struct IDxcLibrary : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetMalloc(IMalloc* pMalloc) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateBlobFromBlob(IDxcBlob* pBlob, UINT32 offset, UINT32 length, IDxcBlob** ppResult) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateBlobFromFile(LPCWSTR pFileName, UINT32* codePage, IDxcBlobEncoding** pBlobEncoding) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateBlobWithEncodingFromPinned(LPCVOID pText, UINT32 size, UINT32 codePage, IDxcBlobEncoding** pBlobEncoding) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateBlobWithEncodingOnHeapCopy(LPCVOID pText, UINT32 size, UINT32 codePage, IDxcBlobEncoding** pBlobEncoding) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateBlobWithEncodingOnMalloc(LPCVOID pText, IMalloc* pIMalloc, UINT32 size, UINT32 codePage, IDxcBlobEncoding** pBlobEncoding) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateIncludeHandler(IUnknown** ppResult) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateStreamFromBlobReadOnly(IDxcBlob* pBlob, IStream** ppStream) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetBlobAsUtf8(IDxcBlob* pBlob, IDxcBlobEncoding** pBlobEncoding) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetBlobAsUtf16(IDxcBlob* pBlob, IDxcBlobEncoding** pBlobEncoding) = 0;
};

struct IDxcCompiler : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Compile(
        IDxcBlob* pSource, LPCWSTR pSourceName, LPCWSTR pEntryPoint, LPCWSTR pTargetProfile,
        LPCWSTR* pArguments, UINT32 argCount, const void* pDefines, UINT32 defineCount,
        IUnknown* pIncludeHandler, IDxcOperationResult** ppResult) = 0;
    virtual HRESULT STDMETHODCALLTYPE Preprocess(
        IDxcBlob*, LPCWSTR, LPCWSTR*, UINT32, const void*, UINT32, IUnknown*, IDxcOperationResult**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Disassemble(IDxcBlob* pSource, IDxcBlobEncoding** ppDisassembly) = 0;
};

struct IDxcValidator : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Validate(
        IDxcBlob* pShader, UINT32 Flags, IDxcOperationResult** ppResult) = 0;
};

constexpr CLSID kClsidDxcLibrary   = {0x6245d6af, 0x66e0, 0x48fd, {0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c}};
constexpr IID   kIidDxcLibrary     = {0xe5204dc7, 0xd18c, 0x4c3c, {0xbd, 0xfb, 0x85, 0x16, 0x73, 0x98, 0x0f, 0xe7}};
constexpr CLSID kClsidDxcCompiler  = {0x73e22d93, 0xe6ce, 0x47f3, {0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0}};
constexpr IID   kIidDxcCompiler    = {0x8c210bf3, 0x011f, 0x4422, {0x8d, 0x70, 0x6f, 0x9a, 0xcb, 0x8d, 0xb6, 0x17}};
constexpr CLSID kClsidDxcValidator = {0x8ca3e215, 0xf728, 0x4cf3, {0x8c, 0xdd, 0x88, 0xaf, 0x91, 0x75, 0x87, 0xa1}};
constexpr IID   kIidDxcValidator   = {0xa6e82bd2, 0x1fd7, 0x4826, {0x98, 0x11, 0x28, 0x57, 0xe7, 0x97, 0xf4, 0x9a}};

using PfnDxcCreateInstance = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);

struct SdkDxcTools {
    HMODULE compilerMod = nullptr;
    HMODULE dxilMod = nullptr;
    ComPtr<IDxcLibrary> library;
    ComPtr<IDxcCompiler> compiler;
    ComPtr<IDxcValidator> validator;

    bool Init()
    {
        static constexpr const wchar_t* kSdkDirs[] = {
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.28000.0\\x64",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.22621.0\\x64",
        };
        for (const wchar_t* dir : kSdkDirs) {
            const std::wstring compPath = std::wstring(dir) + L"\\dxcompiler.dll";
            const std::wstring valPath = std::wstring(dir) + L"\\dxil.dll";
            compilerMod = LoadLibraryExW(compPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            dxilMod = LoadLibraryExW(valPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (compilerMod && dxilMod) {
                break;
            }
            if (compilerMod) { FreeLibrary(compilerMod); compilerMod = nullptr; }
            if (dxilMod) { FreeLibrary(dxilMod); dxilMod = nullptr; }
        }
        if (!compilerMod || !dxilMod) {
            return false;
        }
        const auto createComp = std::bit_cast<PfnDxcCreateInstance>(
            GetProcAddress(compilerMod, "DxcCreateInstance"));
        const auto createVal = std::bit_cast<PfnDxcCreateInstance>(
            GetProcAddress(dxilMod, "DxcCreateInstance"));
        if (!createComp || !createVal) {
            return false;
        }
        if (FAILED(createComp(kClsidDxcLibrary, kIidDxcLibrary, reinterpret_cast<void**>(library.GetAddressOf())))) {
            return false;
        }
        if (FAILED(createComp(kClsidDxcCompiler, kIidDxcCompiler, reinterpret_cast<void**>(compiler.GetAddressOf())))) {
            return false;
        }
        if (FAILED(createVal(kClsidDxcValidator, kIidDxcValidator, reinterpret_cast<void**>(validator.GetAddressOf())))) {
            return false;
        }
        return true;
    }

    std::vector<uint8_t> CompileHlsl(const char* src, const wchar_t* profile, const wchar_t* entry = L"main") const
    {
        ComPtr<IDxcBlobEncoding> srcBlob;
        CHECK_HR(library->CreateBlobWithEncodingOnHeapCopy(
            src, static_cast<UINT32>(std::strlen(src)), CP_UTF8, srcBlob.GetAddressOf()));
        const wchar_t* args[] = {L"-O3"};
        ComPtr<IDxcOperationResult> res;
        CHECK_HR(compiler->Compile(
            srcBlob.Get(), L"test.hlsl", entry, profile,
            args, static_cast<UINT32>(std::size(args)),
            nullptr, 0u, nullptr, res.GetAddressOf()));
        HRESULT status = E_FAIL;
        CHECK_HR(res->GetStatus(&status));
        if (FAILED(status)) {
            ComPtr<IDxcBlobEncoding> err;
            if (SUCCEEDED(res->GetErrorBuffer(err.GetAddressOf())) && err && err->GetBufferSize() > 0u) {
                std::fprintf(stderr, "DXC compile error: %.*s\n",
                    static_cast<int>(err->GetBufferSize()),
                    static_cast<const char*>(err->GetBufferPointer()));
            }
            CHECK_HR(status);
        }
        ComPtr<IDxcBlob> outBlob;
        CHECK_HR(res->GetResult(outBlob.GetAddressOf()));
        CHECK(outBlob && outBlob->GetBufferSize() >= 32u);
        const auto* bytes = static_cast<const uint8_t*>(outBlob->GetBufferPointer());
        return std::vector<uint8_t>(bytes, bytes + outBlob->GetBufferSize());
    }

    void ValidateDxil(std::span<const uint8_t> dxil, const char* label) const
    {
        ComPtr<IDxcBlobEncoding> blob;
        CHECK_HR(library->CreateBlobWithEncodingFromPinned(
            dxil.data(), static_cast<UINT32>(dxil.size()), 0u, blob.GetAddressOf()));
        ComPtr<IDxcOperationResult> res;
        // DxcValidatorFlags_InPlaceEdit = 1 (read-only validate = 0)
        CHECK_HR(validator->Validate(blob.Get(), 0u, res.GetAddressOf()));
        HRESULT status = E_FAIL;
        CHECK_HR(res->GetStatus(&status));
        if (FAILED(status)) {
            ComPtr<IDxcBlobEncoding> err;
            if (SUCCEEDED(res->GetErrorBuffer(err.GetAddressOf())) && err && err->GetBufferSize() > 0u) {
                std::fprintf(stderr, "DXIL validation failed [%s]: %.*s\n",
                    label, static_cast<int>(err->GetBufferSize()),
                    static_cast<const char*>(err->GetBufferPointer()));
            } else {
                std::fprintf(stderr, "DXIL validation failed [%s]: hr=0x%08lx\n",
                    label, static_cast<unsigned long>(status));
            }
            CHECK_HR(status);
        }
    }
};

float SignedArea2D(const gfx::RectListFloat4& a, const gfx::RectListFloat4& b, const gfx::RectListFloat4& c) noexcept
{
    const float ax = a.x / a.w;
    const float ay = a.y / a.w;
    const float bx = b.x / b.w;
    const float by = b.y / b.w;
    const float cx = c.x / c.w;
    const float cy = c.y / c.w;
    return 0.5f * ((bx - ax) * (cy - ay) - (by - ay) * (cx - ax));
}

bool Near(float a, float b, float eps = 1e-4f) noexcept
{
    return std::fabs(a - b) <= eps;
}

void TestProvableTopologyAndCoordinateSemantics()
{
    // 1. GDKX enum discrimination: IA RECTLIST=17, IA QUADLIST=19, PSO TYPE_RECT=19, PSO TYPE_QUAD=32.
    CHECK(gfx::IsXboxRectListTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(17)));
    CHECK(!gfx::IsXboxRectListTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(19)));
    CHECK(gfx::IsXboxQuadListTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(19)));
    CHECK(gfx::IsXboxRectListTopologyType(static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(19)));
    CHECK(!gfx::IsXboxRectListTopologyType(static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(17)));
    CHECK(gfx::IsXboxQuadListTopologyType(static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(32)));
    CHECK(gfx::ResolveDesktopTopologyForRectList(static_cast<D3D_PRIMITIVE_TOPOLOGY>(17), true) ==
          D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    CHECK(gfx::ResolveDesktopTopologyForRectList(static_cast<D3D_PRIMITIVE_TOPOLOGY>(17), false) ==
          static_cast<D3D_PRIMITIVE_TOPOLOGY>(17));

    // 2. All 24 permutations/omissions of an axis-aligned rectangle (both CW & CCW).
    const gfx::RectListFloat4 corners[4] = {
        {-0.5f,  0.75f, 0.25f, 1.0f}, // 0: TL
        { 0.5f,  0.75f, 0.35f, 1.0f}, // 1: TR
        {-0.5f, -0.25f, 0.45f, 1.0f}, // 2: BL
        { 0.5f, -0.25f, 0.55f, 1.0f}, // 3: BR (exact planar z = 0.35 + 0.45 - 0.25 = 0.55)
    };
    const int perms[6][3] = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}
    };
    for (int omit = 0; omit < 4; ++omit) {
        int present[3]{};
        int p = 0;
        for (int k = 0; k < 4; ++k) {
            if (k != omit) {
                present[p++] = k;
            }
        }
        for (const auto& perm : perms) {
            const gfx::RectListFloat4 in[3] = {
                corners[present[perm[0]]],
                corners[present[perm[1]]],
                corners[present[perm[2]]],
            };
            gfx::RectListFloat4 strip[4]{};
            gfx::ExpandRectListTriangleStripCpu(in, strip);
            const gfx::RectListFloat4& expected = corners[omit];
            CHECK(Near(strip[3].x, expected.x));
            CHECK(Near(strip[3].y, expected.y));
            CHECK(Near(strip[3].z, expected.z));
            CHECK(Near(strip[3].w, expected.w));
            // Exact winding & signed-area preservation across both strip triangles:
            // Tri 0 = (strip[0], strip[1], strip[2])
            // Tri 1 = (strip[1], strip[3], strip[2]) (D3D strip odd-triangle flip)
            const float areaIn = SignedArea2D(in[0], in[1], in[2]);
            const float areaT0 = SignedArea2D(strip[0], strip[1], strip[2]);
            const float areaT1 = SignedArea2D(strip[1], strip[3], strip[2]);
            CHECK(Near(areaT0, areaIn, 1e-5f));
            CHECK(Near(areaT1, areaIn, 1e-5f));
        }
    }

    // 3. Extreme aspect ratio (20,000:1 thin horizontal & vertical rects): zero float32 cancellation.
    {
        const gfx::RectListFloat4 thinH[3] = {
            {-1.0f, 0.0f, 0.0f, 1.0f},
            { 1.0f, 0.0f, 0.0f, 1.0f},
            { 1.0f, 1e-4f, 0.0f, 1.0f},
        };
        gfx::RectListFloat4 strip[4]{};
        gfx::RectListCornerSelection sel{};
        gfx::ExpandRectListTriangleStripCpu(thinH, strip, &sel);
        CHECK(sel.corner == 1u);
        CHECK(Near(strip[3].x, -1.0f, 1e-6f));
        CHECK(Near(strip[3].y, 1e-4f, 1e-6f));
    }
    {
        const gfx::RectListFloat4 thinV[3] = {
            {0.0f, -1.0f, 0.0f, 1.0f},
            {1e-4f, 1.0f, 0.0f, 1.0f},
            {0.0f,  1.0f, 0.0f, 1.0f},
        };
        gfx::RectListFloat4 strip[4]{};
        gfx::RectListCornerSelection sel{};
        gfx::ExpandRectListTriangleStripCpu(thinV, strip, &sel);
        CHECK(sel.corner == 2u);
        CHECK(Near(strip[3].x, 1e-4f, 1e-6f));
        CHECK(Near(strip[3].y, -1.0f, 1e-6f));
    }

    // 4. Rotated 2D rectangle (37 degrees).
    {
        const float cs = std::cos(0.64577f);
        const float sn = std::sin(0.64577f);
        const auto rot = [&](float x, float y) -> gfx::RectListFloat4 {
            return {x * cs - y * sn, x * sn + y * cs, 0.5f, 1.0f};
        };
        const gfx::RectListFloat4 in[3] = {rot(0.4f, 0.2f), rot(0.4f, -0.3f), rot(-0.2f, 0.2f)};
        gfx::RectListFloat4 strip[4]{};
        gfx::ExpandRectListTriangleStripCpu(in, strip);
        const gfx::RectListFloat4 exp = rot(-0.2f, -0.3f);
        CHECK(Near(strip[3].x, exp.x));
        CHECK(Near(strip[3].y, exp.y));
    }

    // 5. Perspective-projected 3D parallelogram with non-constant w.
    {
        const auto proj = [](float x, float y, float z) -> gfx::RectListFloat4 {
            // Simple perspective matrix: clip = (x, y, z, z)
            return {x, y, z * 0.5f, z};
        };
        const gfx::RectListFloat4 in[3] = {
            proj(-1.0f,  1.0f, 2.0f), // P0 (corner)
            proj( 1.0f,  1.0f, 3.0f), // P1 = P0 + (2, 0, 1)
            proj(-1.0f, -1.0f, 2.5f), // P2 = P0 + (0, -2, 0.5)
        };
        // Exact 3D 4th corner P3 = P1 + P2 - P0 = (1, -1, 3.5)
        const gfx::RectListFloat4 exp = proj(1.0f, -1.0f, 3.5f);
        gfx::RectListFloat4 strip[4]{};
        gfx::ExpandRectListTriangleStripCpu(in, strip);
        CHECK(Near(strip[3].x, exp.x));
        CHECK(Near(strip[3].y, exp.y));
        CHECK(Near(strip[3].z, exp.z));
        CHECK(Near(strip[3].w, exp.w));
    }

    // 6. Degenerate w == 0 and NaN safety (must fall back deterministically to c=0).
    {
        const gfx::RectListFloat4 zeroW[3] = {
            {0.0f, 0.0f, 0.0f, 0.0f},
            {1.0f, 0.0f, 0.0f, 0.0f},
            {0.0f, 1.0f, 0.0f, 0.0f},
        };
        const auto sel = gfx::SelectRectListCornerClipSpace(zeroW[0], zeroW[1], zeroW[2]);
        CHECK(sel.corner == 0u && sel.diagA == 1u && sel.diagB == 2u);

        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const gfx::RectListFloat4 nanV[3] = {
            {qnan, 0.0f, 0.0f, 1.0f},
            {1.0f, 0.0f, 0.0f, 1.0f},
            {0.0f, 1.0f, 0.0f, 1.0f},
        };
        const auto selNan = gfx::SelectRectListCornerClipSpace(nanV[0], nanV[1], nanV[2]);
        CHECK(selNan.corner == 0u && selNan.diagA == 1u && selNan.diagB == 2u);
    }

    std::printf("[PASS] TestProvableTopologyAndCoordinateSemantics (all 24 perms + aspect + rot + persp + deg)\n");
}

void TestDxilValidationSyntheticAndPcshp(const SdkDxcTools& dxc)
{
    // 1. Synthetic corner-case signatures:
    //    (a) SV_Position only
    //    (b) Shared register packed masks (xy + zw) + non-zero SV_Position reg + uint + sint + clip + cull
    //    (c) SV_RenderTargetArrayIndex + SV_ViewportArrayIndex + PS nointerpolation float
    {
        gfx::RectListSignature s1{};
        s1.elements.push_back({"SV_Position", 0u, 1u, 3u, 0u, 0x0Fu, 0u, 0u, false});
        s1.positionElementIndex = 0;
        s1.vectorCount = 1u;
        s1.canonicalHash = gfx::ComputeRectListSignatureHash(s1);
        std::vector<uint8_t> gs;
        CHECK(gfx::SynthesizeRectListGsDxil(s1, gs));
        dxc.ValidateDxil(gs, "pos-only");
    }
    {
        gfx::RectListSignature s2{};
        s2.elements.push_back({"COLOR",           0u, 0u, 3u, 0u, 0x0Fu, 0u, 0u, false});
        s2.elements.push_back({"TEXCOORD",        0u, 0u, 3u, 1u, 0x03u, 0u, 0u, false});
        s2.elements.push_back({"TEXCOORD",       11u, 0u, 3u, 1u, 0x0Cu, 0u, 0u, false});
        s2.elements.push_back({"SV_Position",     0u, 1u, 3u, 2u, 0x0Fu, 0u, 0u, false});
        s2.elements.push_back({"NORMAL",          2u, 0u, 1u, 3u, 0x03u, 0u, 0u, true});
        s2.elements.push_back({"InstanceID",      0u, 0u, 2u, 3u, 0x04u, 0u, 0u, true});
        s2.elements.push_back({"SV_ClipDistance", 0u, 2u, 3u, 4u, 0x03u, 0u, 0u, false});
        s2.elements.push_back({"SV_CullDistance", 0u, 3u, 3u, 5u, 0x0Fu, 0u, 0u, false});
        s2.elements.push_back({"TEXCOORD",       15u, 0u, 3u, 6u, 0x0Fu, 0u, 0u, true}); // flat float
        s2.positionElementIndex = 3;
        s2.vectorCount = 7u;
        s2.canonicalHash = gfx::ComputeRectListSignatureHash(s2);
        std::vector<uint8_t> gs;
        CHECK(gfx::SynthesizeRectListGsDxil(s2, gs));
        dxc.ValidateDxil(gs, "complex-packed-mixed");
    }
    {
        gfx::RectListSignature s3{};
        s3.elements.push_back({"SV_Position",               0u, 1u, 3u, 0u, 0x0Fu, 0u, 0u, false});
        s3.elements.push_back({"SV_RenderTargetArrayIndex", 0u, 4u, 1u, 1u, 0x01u, 0u, 0u, true});
        s3.elements.push_back({"SV_ViewportArrayIndex",     0u, 5u, 1u, 2u, 0x01u, 0u, 0u, true});
        s3.positionElementIndex = 0;
        s3.vectorCount = 3u;
        s3.canonicalHash = gfx::ComputeRectListSignatureHash(s3);
        std::vector<uint8_t> gs;
        CHECK(gfx::SynthesizeRectListGsDxil(s3, gs));
        dxc.ValidateDxil(gs, "rt-vp-array-index");
    }
    // High register count (> 8 registers = > 32 scalars, multi-dword ViewId dependency mask)
    {
        gfx::RectListSignature s4{};
        s4.elements.push_back({"SV_Position", 0u, 1u, 3u, 0u, 0x0Fu, 0u, 0u, false});
        for (uint32_t r = 1u; r < 22u; ++r) {
            s4.elements.push_back({"TEXCOORD", r - 1u, 0u, 3u, r, 0x0Fu, 0u, 0u, false});
        }
        s4.positionElementIndex = 0;
        s4.vectorCount = 22u;
        s4.canonicalHash = gfx::ComputeRectListSignatureHash(s4);
        std::vector<uint8_t> gs;
        CHECK(gfx::SynthesizeRectListGsDxil(s4, gs));
        dxc.ValidateDxil(gs, "22-registers-multiword-viewid");
    }

    std::printf("[PASS] TestDxilValidationSynthetic (4 complex signatures passed dxil.dll IDxcValidator)\n");

    // 2. Real game pack test: validate ALL distinct VS signatures in shaders_rtx4070.pcshp!
    const wchar_t* packPath =
        L"F:\\GTAVI\\GTA6.Xbox.v1.0.2.1-CYBERLEEK\\project\\vicebox\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
    cache::PackCache pack;
    if (pack.Open(packPath)) {
        gfx::RectListGsCache gsCache;
        uint32_t vsTested = 0u;
        uint32_t validatedUnique = 0u;
        std::vector<uint64_t> validatedHashes;
        for (size_t i = 0u; i < pack.EntryCount(); ++i) {
            const auto& entry = pack.EntryAt(i);
            if (entry.stage != static_cast<uint32_t>(cache::Stage::Vertex)) {
                continue;
            }
            cache::TranslatedShaderRecord rec;
            CHECK(pack.LoadRecordFromEntry(entry, rec));
            auto blob = gsCache.GetOrSynthesize(rec.dxil);
            CHECK(blob && blob->Valid());
            ++vsTested;
            if (std::find(validatedHashes.begin(), validatedHashes.end(), blob->signatureHash) ==
                validatedHashes.end()) {
                dxc.ValidateDxil(blob->dxil, "pcshp-vs");
                validatedHashes.push_back(blob->signatureHash);
                ++validatedUnique;
            }
        }
        const auto stats = gsCache.Stats();
        CHECK(vsTested > 0u);
        CHECK(stats.synthesisFailures == 0ull);
        CHECK(stats.cachedShaders == validatedUnique);
        CHECK(stats.cacheMisses == validatedUnique);
        CHECK(stats.cacheHits + stats.cacheMisses == vsTested);
        std::printf("[PASS] TestDxilValidationPcshp (%u VS records, %u unique OSG1 signatures 100%% dxil.dll validated, %llu cache hits)\n",
            vsTested, validatedUnique, static_cast<unsigned long long>(stats.cacheHits));
    } else {
        std::printf("[SKIP] shaders_rtx4070.pcshp not present at default path\n");
    }
}

template <class T>
T LoadSystemProc(const wchar_t* dll, const char* proc)
{
    const HMODULE mod = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(mod != nullptr);
    const FARPROC addr = GetProcAddress(mod, proc);
    CHECK(addr != nullptr);
    return std::bit_cast<T>(addr);
}

struct WarpFixture {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> info;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    ComPtr<ID3D12DescriptorHeap> samplerHeap;
    ComPtr<ID3D12Resource> rt;
    ComPtr<ID3D12Resource> readback;
    UINT64 fenceVal = 0ull;

    static constexpr UINT kSize = 16u;
    static constexpr UINT kRowPitch = 256u; // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT

    void Init()
    {
        const auto getDebug = LoadSystemProc<PFN_D3D12_GET_DEBUG_INTERFACE>(L"d3d12.dll", "D3D12GetDebugInterface");
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(getDebug(IID_PPV_ARGS(debug.GetAddressOf()))) && debug) {
            debug->EnableDebugLayer();
        }
        const auto createFactory = LoadSystemProc<decltype(&CreateDXGIFactory2)>(L"dxgi.dll", "CreateDXGIFactory2");
        ComPtr<IDXGIFactory4> factory;
        CHECK_HR(createFactory(0u, IID_PPV_ARGS(factory.GetAddressOf())));
        ComPtr<IDXGIAdapter> warp;
        CHECK_HR(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf())));
        const auto createDevice = LoadSystemProc<PFN_D3D12_CREATE_DEVICE>(L"d3d12.dll", "D3D12CreateDevice");
        CHECK_HR(createDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())));
        if (SUCCEEDED(device.As(&info)) && info) {
            info->ClearStoredMessages();
        }

        D3D12_COMMAND_QUEUE_DESC qd{};
        CHECK_HR(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf())));
        CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())));
        CHECK_HR(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())));
        CHECK_HR(list->Close());
        CHECK_HR(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));

        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        CHECK_HR(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(rtvHeap.GetAddressOf())));
        D3D12_DESCRIPTOR_HEAP_DESC vhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        CHECK_HR(device->CreateDescriptorHeap(&vhd, IID_PPV_ARGS(viewHeap.GetAddressOf())));
        D3D12_DESCRIPTOR_HEAP_DESC shd{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        CHECK_HR(device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(samplerHeap.GetAddressOf())));

        D3D12_HEAP_PROPERTIES defHeap{};
        defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        defHeap.CreationNodeMask = defHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rtd{};
        rtd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtd.Width = kSize;
        rtd.Height = kSize;
        rtd.DepthOrArraySize = 1u;
        rtd.MipLevels = 1u;
        rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtd.SampleDesc = {1u, 0u};
        rtd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        CHECK_HR(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtd,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(rt.GetAddressOf())));
        device->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        rbHeap.CreationNodeMask = rbHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rbd{};
        rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbd.Width = UINT64{kRowPitch} * kSize;
        rbd.Height = 1u;
        rbd.DepthOrArraySize = 1u;
        rbd.MipLevels = 1u;
        rbd.SampleDesc = {1u, 0u};
        rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        CHECK_HR(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf())));
    }

    ComPtr<ID3D12Resource> MakeUploadBuffer(const void* data, size_t bytes)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        hp.CreationNodeMask = hp.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (std::max)(bytes, size_t{16u});
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc = {1u, 0u};
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> buf;
        CHECK_HR(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(buf.GetAddressOf())));
        const D3D12_RANGE noRead{0u, 0u};
        void* mapped = nullptr;
        CHECK_HR(buf->Map(0u, &noRead, &mapped));
        std::memcpy(mapped, data, bytes);
        buf->Unmap(0u, nullptr);
        return buf;
    }

    void BeginFrame()
    {
        CHECK_HR(alloc->Reset());
        CHECK_HR(list->Reset(alloc.Get(), nullptr));
        ID3D12DescriptorHeap* heaps[2] = {viewHeap.Get(), samplerHeap.Get()};
        list->SetDescriptorHeaps(2u, heaps);
        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        list->ClearRenderTargetView(rtv, clear, 0u, nullptr);
        list->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
        list->RSSetViewports(1u, &vp);
        list->RSSetScissorRects(1u, &sc);
    }

    std::array<uint8_t, kSize * kSize * 4u> EndFrameAndReadback()
    {
        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = {rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &toSrc);

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = rt.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0u;
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = readback.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1u, kRowPitch};
        list->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);

        D3D12_RESOURCE_BARRIER toRt = toSrc;
        toRt.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toRt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list->ResourceBarrier(1u, &toRt);

        CHECK_HR(list->Close());
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1u, lists);
        ++fenceVal;
        CHECK_HR(queue->Signal(fence.Get(), fenceVal));
        const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CHECK(ev != nullptr);
        CHECK_HR(fence->SetEventOnCompletion(fenceVal, ev));
        CHECK(WaitForSingleObject(ev, 10000u) == WAIT_OBJECT_0);
        CloseHandle(ev);

        void* mapped = nullptr;
        const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(kRowPitch) * kSize};
        CHECK_HR(readback->Map(0u, &readRange, &mapped));
        std::array<uint8_t, kSize * kSize * 4u> pixels{};
        const auto* srcBytes = static_cast<const uint8_t*>(mapped);
        for (UINT y = 0u; y < kSize; ++y) {
            std::memcpy(pixels.data() + static_cast<size_t>(y) * kSize * 4u,
                        srcBytes + static_cast<size_t>(y) * kRowPitch,
                        kSize * 4u);
        }
        const D3D12_RANGE noWrite{0u, 0u};
        readback->Unmap(0u, &noWrite);
        AssertNoDebugErrors();
        return pixels;
    }

    void AssertNoDebugErrors() const
    {
        if (!info) {
            return;
        }
        const UINT64 n = info->GetNumStoredMessagesAllowedByRetrievalFilter();
        bool failed = false;
        for (UINT64 i = 0u; i < n; ++i) {
            SIZE_T len = 0u;
            if (SUCCEEDED(info->GetMessage(i, nullptr, &len)) && len > 0u) {
                std::vector<uint8_t> buf(len);
                auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                if (SUCCEEDED(info->GetMessage(i, msg, &len))) {
                    if (msg->ID == D3D12_MESSAGE_ID_DEPRECATED_API &&
                        msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING &&
                        msg->pDescription &&
                        std::strstr(msg->pDescription, "ID3D12Device::CheckFeatureSupport is superseded")) {
                        continue;
                    }
                    if (msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                        std::fprintf(stderr, "D3D12 Debug [sev=%d id=%d]: %s\n",
                            static_cast<int>(msg->Severity), static_cast<int>(msg->ID),
                            msg->pDescription ? msg->pDescription : "");
                        failed = true;
                    }
                }
            }
        }
        info->ClearStoredMessages();
        CHECK(!failed);
    }
};

ComPtr<ID3D12RootSignature> CreateEmptySm66RootSig(ID3D12Device* device, D3D12_ROOT_SIGNATURE_FLAGS flags)
{
    const auto serialize = LoadSystemProc<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        L"d3d12.dll", "D3D12SerializeRootSignature");
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.Flags = flags;
    ComPtr<ID3DBlob> blob, err;
    CHECK_HR(serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, blob.GetAddressOf(), err.GetAddressOf()));
    ComPtr<ID3D12RootSignature> rs;
    CHECK_HR(device->CreateRootSignature(
        0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(rs.GetAddressOf())));
    return rs;
}

void TestWarpGpuRectListExecution(const SdkDxcTools& dxc)
{
    WarpFixture f;
    f.Init();

    const auto rootSig = CreateEmptySm66RootSig(
        f.device.Get(),
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);

    // -----------------------------------------------------------------------
    // Test A + C + D: Per-vertex VB + Direct, Indexed, ExecuteIndirect (Direct & Indexed)
    // Includes flat UINT32 tag + PS nointerpolation float + interpolated float2 UV!
    // -----------------------------------------------------------------------
    const char* vbVsSrc = R"hlsl(
struct VsIn {
    float4 pos : POSITION;
    float2 uv  : TEXCOORD0;
    uint   tag : BLENDINDICES0;
    float  fl  : TEXCOORD1;
};
struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    nointerpolation uint  tag : TEXCOORD1;
    nointerpolation float fl  : TEXCOORD2;
};
VsOut main(VsIn i) {
    VsOut o;
    o.pos = i.pos;
    o.uv  = i.uv;
    o.tag = i.tag;
    o.fl  = i.fl;
    return o;
}
)hlsl";
    const char* vbPsSrc = R"hlsl(
struct PsIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    nointerpolation uint  tag : TEXCOORD1;
    nointerpolation float fl  : TEXCOORD2;
};
float4 main(PsIn i) : SV_Target0 {
    return float4(i.uv.x, i.uv.y, float(i.tag) / 255.0f, i.fl);
}
)hlsl";

    const auto vbVs = dxc.CompileHlsl(vbVsSrc, L"vs_6_6");
    const auto vbPs = dxc.CompileHlsl(vbPsSrc, L"ps_6_6");

    std::vector<uint8_t> vbGs;
    uint64_t gsHash = 0ull;
    CHECK(gfx::SynthesizeRectListGsForShaders(vbVs, vbPs, vbGs, &gsHash));
    CHECK(gsHash != 0ull);
    dxc.ValidateDxil(vbGs, "warp-vb-gs");

    const D3D12_INPUT_ELEMENT_DESC elems[4] = {
        {"POSITION",     0u, DXGI_FORMAT_R32G32B32A32_FLOAT, 0u,  0u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",     0u, DXGI_FORMAT_R32G32_FLOAT,       0u, 16u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"BLENDINDICES", 0u, DXGI_FORMAT_R32_UINT,           0u, 24u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",     1u, DXGI_FORMAT_R32_FLOAT,          0u, 28u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSig.Get();
    psoDesc.VS = {vbVs.data(), vbVs.size()};
    psoDesc.PS = {vbPs.data(), vbPs.size()};
    psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // Deliberately set CULL_BACK before ApplyRectListPsoFixedState to verify CullMode=NONE override!
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    psoDesc.InputLayout = {elems, 4u};
    psoDesc.PrimitiveTopologyType = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(gfx::kXboxPrimitiveTopologyTypeRect);
    psoDesc.NumRenderTargets = 1u;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.SampleDesc = {1u, 0u};

    gfx::ApplyRectListPsoFixedState(psoDesc, {vbGs.data(), vbGs.size()});
    CHECK(psoDesc.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    CHECK(psoDesc.RasterizerState.CullMode == D3D12_CULL_MODE_NONE);

    ComPtr<ID3D12PipelineState> vbPso;
    CHECK_HR(f.device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(vbPso.GetAddressOf())));
    f.AssertNoDebugErrors();

    // Also verify BuildRectListGraphicsPipelineStream with ID3D12Device2::CreatePipelineState + DepthStencil1!
    {
        ComPtr<ID3D12Device2> dev2;
        CHECK_HR(f.device.As(&dev2));
        alignas(void*) std::array<std::byte, 1024u> storage{};
        D3D12_DEPTH_STENCIL_DESC1 ds1{};
        D3D12_PIPELINE_STATE_STREAM_DESC stream{};
        CHECK(gfx::BuildRectListGraphicsPipelineStream(psoDesc, true, ds1, storage, stream));
        ComPtr<ID3D12PipelineState> streamPso;
        CHECK_HR(dev2->CreatePipelineState(&stream, IID_PPV_ARGS(streamPso.GetAddressOf())));
        CHECK(streamPso != nullptr);
        f.AssertNoDebugErrors();
    }

    struct TestVert {
        float x, y, z, w;
        float u, v;
        uint32_t tag;
        float flatVal;
    };
    // 3 rectangles in 1 draw using DIFFERENT right-angle corner indices AND mixed CW/CCW winding!
    // Rect 0 (pixels x=[0..7], y=[0..7] -> NDC x=[-1, 0], y=[0, 1]): corner=0 (TL), CW, tag=100, flat=0.5
    // Rect 1 (pixels x=[8..15], y=[0..7] -> NDC x=[0, 1], y=[0, 1]): corner=1 (TR), CW, tag=150, flat=0.75
    // Rect 2 (pixels x=[0..7], y=[8..15] -> NDC x=[-1, 0], y=[-1, 0]): corner=2 (BL), CCW (tests CullMode=NONE!), tag=200, flat=1.0
    // Rect 3 (pixels x=[8..15], y=[8..15]) left untouched -> must stay (0,0,0,0)!
    // NOTE: v[1] and v[2] carry deliberately different tag/flatVal to prove v[0] provoking broadcast!
    const TestVert verts[9] = {
        // Rect 0: c=0 (TL)
        {-1.0f,  1.0f, 0.5f, 1.0f,  0.0f, 0.0f, 100u, 0.50f},
        { 0.0f,  1.0f, 0.5f, 1.0f,  1.0f, 0.0f,  11u, 0.10f},
        {-1.0f,  0.0f, 0.5f, 1.0f,  0.0f, 1.0f,  22u, 0.20f},
        // Rect 1: c=1 (TR)
        { 0.0f,  1.0f, 0.5f, 1.0f,  0.0f, 0.0f, 150u, 0.75f},
        { 1.0f,  1.0f, 0.5f, 1.0f,  1.0f, 0.0f,  33u, 0.10f},
        { 1.0f,  0.0f, 0.5f, 1.0f,  1.0f, 1.0f,  44u, 0.20f},
        // Rect 2: c=2 (BL), CCW order (v0=TL, v1=BR, v2=BL)
        {-1.0f,  0.0f, 0.5f, 1.0f,  0.0f, 0.0f, 200u, 1.00f},
        { 0.0f, -1.0f, 0.5f, 1.0f,  1.0f, 1.0f,  55u, 0.10f},
        {-1.0f, -1.0f, 0.5f, 1.0f,  0.0f, 1.0f,  66u, 0.20f},
    };
    const auto vb = f.MakeUploadBuffer(verts, sizeof(verts));
    const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(TestVert)};

    const auto verifyQuadrants = [](const std::array<uint8_t, 16u * 16u * 4u>& px, const char* tag) {
        const auto checkPx = [&](UINT x, UINT y, uint8_t er, uint8_t eg, uint8_t eb, uint8_t ea) {
            const size_t off = (static_cast<size_t>(y) * 16u + x) * 4u;
            const auto diff = [](uint8_t a, uint8_t b) { return a > b ? a - b : b - a; };
            if (diff(px[off + 0], er) > 2 || diff(px[off + 1], eg) > 2 ||
                diff(px[off + 2], eb) > 1 || diff(px[off + 3], ea) > 2) {
                std::fprintf(stderr, "Pixel mismatch [%s] (%u,%u): got (%u,%u,%u,%u) exp (%u,%u,%u,%u)\n",
                    tag, x, y, px[off], px[off + 1], px[off + 2], px[off + 3], er, eg, eb, ea);
                CHECK(false);
            }
        };
        for (UINT y = 0u; y < 16u; ++y) {
            for (UINT x = 0u; x < 16u; ++x) {
                if (x < 8u && y < 8u) {
                    const uint8_t u = static_cast<uint8_t>(std::lround(((x + 0.5f) / 8.0f) * 255.0f));
                    const uint8_t v = static_cast<uint8_t>(std::lround(((y + 0.5f) / 8.0f) * 255.0f));
                    checkPx(x, y, u, v, 100u, 128u);
                } else if (x >= 8u && y < 8u) {
                    const uint8_t u = static_cast<uint8_t>(std::lround(((x - 8u + 0.5f) / 8.0f) * 255.0f));
                    const uint8_t v = static_cast<uint8_t>(std::lround(((y + 0.5f) / 8.0f) * 255.0f));
                    checkPx(x, y, u, v, 150u, 191u);
                } else if (x < 8u && y >= 8u) {
                    const uint8_t u = static_cast<uint8_t>(std::lround(((x + 0.5f) / 8.0f) * 255.0f));
                    const uint8_t v = static_cast<uint8_t>(std::lround(((y - 8u + 0.5f) / 8.0f) * 255.0f));
                    checkPx(x, y, u, v, 200u, 255u);
                } else {
                    checkPx(x, y, 0u, 0u, 0u, 0u);
                }
            }
        }
    };

    const D3D_PRIMITIVE_TOPOLOGY desktopTopo = gfx::ResolveDesktopTopologyForRectList(
        static_cast<D3D_PRIMITIVE_TOPOLOGY>(gfx::kXboxPrimitiveTopologyRectList), true);
    CHECK(desktopTopo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // A: Direct DrawInstanced(9, 1, 0, 0) -> 3 full rects (including synthetic 2nd triangle of each!)
    f.BeginFrame();
    f.list->SetGraphicsRootSignature(rootSig.Get());
    f.list->SetPipelineState(vbPso.Get());
    f.list->IASetPrimitiveTopology(desktopTopo);
    f.list->IASetVertexBuffers(0u, 1u, &vbv);
    f.list->DrawInstanced(9u, 1u, 0u, 0u);
    verifyQuadrants(f.EndFrameAndReadback(), "Direct-DrawInstanced");
    std::printf("[PASS] WARP GPU Direct DrawInstanced RECTLIST (3 rects, corners c=0/1/2, CW+CCW, flat uint+float)\n");

    // C: Indexed DrawIndexedInstanced(9, 1, 0, 0, 0)
    const uint32_t indices[9] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    const auto ib = f.MakeUploadBuffer(indices, sizeof(indices));
    const D3D12_INDEX_BUFFER_VIEW ibv{ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R32_UINT};
    f.BeginFrame();
    f.list->SetGraphicsRootSignature(rootSig.Get());
    f.list->SetPipelineState(vbPso.Get());
    f.list->IASetPrimitiveTopology(desktopTopo);
    f.list->IASetVertexBuffers(0u, 1u, &vbv);
    f.list->IASetIndexBuffer(&ibv);
    f.list->DrawIndexedInstanced(9u, 1u, 0u, 0, 0u);
    verifyQuadrants(f.EndFrameAndReadback(), "Indexed-DrawIndexedInstanced");
    std::printf("[PASS] WARP GPU Indexed DrawIndexedInstanced RECTLIST\n");

    // D1: ExecuteIndirect DrawInstanced (per-vertex VB -- previously skipped as gSt=51!)
    {
        D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
        argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        D3D12_COMMAND_SIGNATURE_DESC sigDesc{sizeof(D3D12_DRAW_ARGUMENTS), 1u, &argDesc, 0u};
        ComPtr<ID3D12CommandSignature> cmdSig;
        CHECK_HR(f.device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(cmdSig.GetAddressOf())));
        const D3D12_DRAW_ARGUMENTS drawArgs{9u, 1u, 0u, 0u};
        const auto argBuf = f.MakeUploadBuffer(&drawArgs, sizeof(drawArgs));
        f.BeginFrame();
        f.list->SetGraphicsRootSignature(rootSig.Get());
        f.list->SetPipelineState(vbPso.Get());
        f.list->IASetPrimitiveTopology(desktopTopo);
        f.list->IASetVertexBuffers(0u, 1u, &vbv);
        f.list->ExecuteIndirect(cmdSig.Get(), 1u, argBuf.Get(), 0ull, nullptr, 0ull);
        verifyQuadrants(f.EndFrameAndReadback(), "ExecuteIndirect-Draw");
        std::printf("[PASS] WARP GPU ExecuteIndirect(DRAW) RECTLIST with per-vertex VB\n");
    }

    // D2: ExecuteIndirect DrawIndexedInstanced (per-vertex VB -- previously skipped as gSt=51!)
    {
        D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
        argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        D3D12_COMMAND_SIGNATURE_DESC sigDesc{sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1u, &argDesc, 0u};
        ComPtr<ID3D12CommandSignature> cmdSig;
        CHECK_HR(f.device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(cmdSig.GetAddressOf())));
        const D3D12_DRAW_INDEXED_ARGUMENTS drawArgs{9u, 1u, 0u, 0, 0u};
        const auto argBuf = f.MakeUploadBuffer(&drawArgs, sizeof(drawArgs));
        f.BeginFrame();
        f.list->SetGraphicsRootSignature(rootSig.Get());
        f.list->SetPipelineState(vbPso.Get());
        f.list->IASetPrimitiveTopology(desktopTopo);
        f.list->IASetVertexBuffers(0u, 1u, &vbv);
        f.list->IASetIndexBuffer(&ibv);
        f.list->ExecuteIndirect(cmdSig.Get(), 1u, argBuf.Get(), 0ull, nullptr, 0ull);
        verifyQuadrants(f.EndFrameAndReadback(), "ExecuteIndirect-DrawIndexed");
        std::printf("[PASS] WARP GPU ExecuteIndirect(DRAW_INDEXED) RECTLIST with per-vertex VB\n");
    }

    // -----------------------------------------------------------------------
    // Test B: Multi-rect SV_VertexID-only (ZERO vertex buffers, 6 verts -> 2 full rects!)
    // Previously fell back to TRIANGLELIST and dropped the 2nd triangle of both rects.
    // -----------------------------------------------------------------------
    {
        const char* svidVsSrc = R"hlsl(
struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VsOut main(uint vid : SV_VertexID) {
    uint rectIdx = vid / 3u;
    uint corner  = vid % 3u;
    float x0 = (rectIdx == 0u) ? -1.0f : 0.0f;
    float x1 = (rectIdx == 0u) ?  0.0f : 1.0f;
    float y0 =  0.0f;
    float y1 =  1.0f;
    float2 p = (corner == 0u) ? float2(x0, y1) : ((corner == 1u) ? float2(x1, y1) : float2(x0, y0));
    float2 uv = (corner == 0u) ? float2(0.0f, 0.0f) : ((corner == 1u) ? float2(1.0f, 0.0f) : float2(0.0f, 1.0f));
    VsOut o;
    o.pos = float4(p, 0.5f, 1.0f);
    o.uv  = uv;
    return o;
}
)hlsl";
        const char* svidPsSrc = R"hlsl(
struct PsIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
float4 main(PsIn i) : SV_Target0 {
    return float4(i.uv.x, i.uv.y, 1.0f, 1.0f);
}
)hlsl";
        const auto svidVs = dxc.CompileHlsl(svidVsSrc, L"vs_6_6");
        const auto svidPs = dxc.CompileHlsl(svidPsSrc, L"ps_6_6");
        std::vector<uint8_t> svidGs;
        CHECK(gfx::SynthesizeRectListGsForShaders(svidVs, svidPs, svidGs));
        dxc.ValidateDxil(svidGs, "warp-svid-gs");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSig.Get();
        desc.VS = {svidVs.data(), svidVs.size()};
        desc.PS = {svidPs.data(), svidPs.size()};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.NumRenderTargets = 1u;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc = {1u, 0u};
        gfx::ApplyRectListPsoFixedState(desc, {svidGs.data(), svidGs.size()});

        ComPtr<ID3D12PipelineState> svidPso;
        CHECK_HR(f.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(svidPso.GetAddressOf())));
        f.BeginFrame();
        f.list->SetGraphicsRootSignature(rootSig.Get());
        f.list->SetPipelineState(svidPso.Get());
        f.list->IASetPrimitiveTopology(desktopTopo);
        f.list->DrawInstanced(6u, 1u, 0u, 0u);
        const auto px = f.EndFrameAndReadback();
        for (UINT y = 0u; y < 16u; ++y) {
            for (UINT x = 0u; x < 16u; ++x) {
                const size_t off = (static_cast<size_t>(y) * 16u + x) * 4u;
                if (y < 8u) {
                    const uint8_t eu = static_cast<uint8_t>(std::lround((((x % 8u) + 0.5f) / 8.0f) * 255.0f));
                    const uint8_t ev = static_cast<uint8_t>(std::lround(((y + 0.5f) / 8.0f) * 255.0f));
                    CHECK(std::abs(static_cast<int>(px[off + 0]) - eu) <= 2);
                    CHECK(std::abs(static_cast<int>(px[off + 1]) - ev) <= 2);
                    CHECK(px[off + 2] == 255u && px[off + 3] == 255u);
                } else {
                    CHECK(px[off + 0] == 0u && px[off + 1] == 0u && px[off + 2] == 0u && px[off + 3] == 0u);
                }
            }
        }
        std::printf("[PASS] WARP GPU Multi-Rect SV_VertexID RECTLIST (6 verts -> 2 full rects, zero VBs)\n");
    }

    // -----------------------------------------------------------------------
    // Test F: Real translated VS+PS from shaders_rtx4070.pcshp + synthesized GS
    // -----------------------------------------------------------------------
    const wchar_t* packPath =
        L"F:\\GTAVI\\GTA6.Xbox.v1.0.2.1-CYBERLEEK\\project\\vicebox\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
    cache::PackCache pack;
    if (pack.Open(packPath)) {
        // Pick the first VS record from the real game pack and pair with a depth-only PSO
        // (VS + synthesized RECTLIST GS, no PS) using its exact synthesized translated root signature!
        for (size_t i = 0u; i < pack.EntryCount(); ++i) {
            const auto& entry = pack.EntryAt(i);
            if (entry.stage != static_cast<uint32_t>(cache::Stage::Vertex) ||
                (entry.featureMask & cache::kDefaultRejectFeatureMask) != 0u) {
                continue;
            }
            cache::TranslatedShaderRecord vsRec;
            CHECK(pack.LoadRecordFromEntry(entry, vsRec));
            std::vector<uint8_t> gs;
            uint64_t sigHash = 0ull;
            CHECK(gfx::SynthesizeRectListGsForShaders(vsRec.dxil, {}, gs, &sigHash));
            dxc.ValidateDxil(gs, "real-pcshp-vs-gs");

            // Create matching SM 6.6 root signature with 1 root-constants param + dynamic heaps.
            D3D12_ROOT_PARAMETER rp{};
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            rp.Constants = {0u, 0u, (std::max)(vsRec.userDataDwords, 1u)};
            rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 1u;
            rsd.pParameters = &rp;
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
            const auto serialize = LoadSystemProc<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
                L"d3d12.dll", "D3D12SerializeRootSignature");
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, blob.GetAddressOf(), err.GetAddressOf()))) {
                continue;
            }
            ComPtr<ID3D12RootSignature> rs;
            CHECK_HR(f.device->CreateRootSignature(
                0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(rs.GetAddressOf())));

            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = rs.Get();
            desc.VS = {vsRec.dxil.data(), vsRec.dxil.size()};
            desc.SampleMask = UINT_MAX;
            desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
            desc.DepthStencilState.DepthEnable = TRUE;
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
            desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            desc.SampleDesc = {1u, 0u};
            gfx::ApplyRectListPsoFixedState(desc, {gs.data(), gs.size()});

            ComPtr<ID3D12PipelineState> realPso;
            CHECK_HR(f.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(realPso.GetAddressOf())));
            CHECK(realPso != nullptr);
            f.AssertNoDebugErrors();
            std::printf("[PASS] WARP GPU Real .pcshp SM 6.6 VS + Synthesized RECTLIST GS PSO created with 0 Debug errors\n");
            break;
        }
    }
}

void TestBridgeMaterializerAndDrawIntegration(const SdkDxcTools& dxc)
{
    WarpFixture f;
    f.Init();

    // 1. Verify TryRecordTranslatedDrawInstanced / DrawIndexed / ExecuteIndirect
    //    RECTLIST topology handling (fail-closed without GS, TRIANGLELIST with GS).
    {
        const auto rootSig = CreateEmptySm66RootSig(
            f.device.Get(),
            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
            D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
            D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);

        const char* svidVsSrc = R"hlsl(
struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VsOut main(uint vid : SV_VertexID) {
    float2 p = (vid == 0u) ? float2(-1.0f, 1.0f) : ((vid == 1u) ? float2(1.0f, 1.0f) : float2(-1.0f, -1.0f));
    float2 uv = (vid == 0u) ? float2(0.0f, 0.0f) : ((vid == 1u) ? float2(1.0f, 0.0f) : float2(0.0f, 1.0f));
    VsOut o;
    o.pos = float4(p, 0.5f, 1.0f);
    o.uv  = uv;
    return o;
}
)hlsl";
        const char* svidPsSrc = R"hlsl(
struct PsIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
float4 main(PsIn i) : SV_Target0 {
    return float4(i.uv.x, i.uv.y, 0.5f, 1.0f);
}
)hlsl";
        const auto vs = dxc.CompileHlsl(svidVsSrc, L"vs_6_6");
        const auto ps = dxc.CompileHlsl(svidPsSrc, L"ps_6_6");
        std::vector<uint8_t> gs;
        CHECK(gfx::SynthesizeRectListGsForShaders(vs, ps, gs));

        // Root signature with 1 dummy root constant param for VS userData (matches minimal plan).
        const auto serialize = LoadSystemProc<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            L"d3d12.dll", "D3D12SerializeRootSignature");
        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp.Constants = {0u, 0u, 1u};
        rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 1u;
        rsd.pParameters = &rp;
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                    D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                    D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
        ComPtr<ID3DBlob> blob, err;
        CHECK_HR(serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, blob.GetAddressOf(), err.GetAddressOf()));
        ComPtr<ID3D12RootSignature> bridgeRoot;
        CHECK_HR(f.device->CreateRootSignature(
            0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(bridgeRoot.GetAddressOf())));

        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = bridgeRoot.Get();
        psoDesc.VS = {vs.data(), vs.size()};
        psoDesc.PS = {ps.data(), ps.size()};
        psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        psoDesc.NumRenderTargets = 1u;
        psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        psoDesc.SampleDesc = {1u, 0u};
        gfx::ApplyRectListPsoFixedState(psoDesc, {gs.data(), gs.size()});
        ComPtr<ID3D12PipelineState> pso;
        CHECK_HR(f.device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(pso.GetAddressOf())));

        cache::TranslatedGraphicsPlan plan{};
        plan.hasPs = false;
        plan.vs.stage = cache::Stage::Vertex;
        plan.vs.desktopUserDataParamIndex = 0u;
        plan.vs.userDataDwords = 1u;
        plan.numRenderTargets = 1u;
        plan.rtvFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;

        const auto fallbackSamplers = gfx::AcquireFallbackSamplerHeap(f.device.Get());
        CHECK(fallbackSamplers && *fallbackSamplers);

        pc_compat::scarlett_compute::StagedRootConstants consts{};
        gfx::TranslatedDrawContext ctx{};
        ctx.cmdList = f.list.Get();
        ctx.desktopPso = pso.Get();
        ctx.translatedRoot = bridgeRoot.Get();
        ctx.plan = &plan;
        ctx.constants = &consts;
        ctx.viewHeap = f.viewHeap.Get();
        ctx.fallbackSamplerHeap = fallbackSamplers->Get();
        ctx.heapContentsReady = true;
        ctx.topology = static_cast<D3D_PRIMITIVE_TOPOLOGY>(gfx::kXboxPrimitiveTopologyRectList);
        ctx.allowZeroDefaultConstants = true;

        D3D_PRIMITIVE_TOPOLOGY lastTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ctx.lastTopology = &lastTopo;

        gfx::TranslatedDrawCounters counters{};
        const char* skipReason = nullptr;

        // Fail closed when rectListExpandedByGs == false.
        f.BeginFrame();
        ctx.rectListExpandedByGs = false;
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &skipReason));
        CHECK(counters.skipInvalidDraw.load() == 1u);
        CHECK(lastTopo == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED);

        // Succeed and translate IA topology 17 -> TRIANGLELIST when rectListExpandedByGs == true.
        ctx.rectListExpandedByGs = true;
        CHECK(gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &skipReason));
        CHECK(counters.execDrawInstanced.load() == 1u);
        CHECK(lastTopo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto px = f.EndFrameAndReadback();
        // Bottom-right corner pixel (15,15) is only covered by the GS-synthesized 2nd triangle!
        const size_t brOff = (15u * 16u + 15u) * 4u;
        CHECK(px[brOff + 0] > 230u && px[brOff + 1] > 230u && px[brOff + 3] == 255u);

        // Indexed and ExecuteIndirect also accept topology 17 when rectListExpandedByGs == true.
        const uint32_t indices[3] = {0u, 1u, 2u};
        const auto ib = f.MakeUploadBuffer(indices, sizeof(indices));
        ctx.indexBuffer = {ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R32_UINT};
        lastTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        f.BeginFrame();
        CHECK(gfx::TryRecordTranslatedDrawIndexed(ctx, 3u, 1u, 0u, 0, 0u, counters, &skipReason));
        CHECK(counters.execDrawIndexed.load() == 1u);
        CHECK(lastTopo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto pxIdx = f.EndFrameAndReadback();
        CHECK(pxIdx[brOff + 0] > 230u && pxIdx[brOff + 1] > 230u && pxIdx[brOff + 3] == 255u);

        D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
        argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        D3D12_COMMAND_SIGNATURE_DESC sigDesc{sizeof(D3D12_DRAW_ARGUMENTS), 1u, &argDesc, 0u};
        ComPtr<ID3D12CommandSignature> cmdSig;
        CHECK_HR(f.device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(cmdSig.GetAddressOf())));
        const D3D12_DRAW_ARGUMENTS drawArgs{3u, 1u, 0u, 0u};
        const auto argBuf = f.MakeUploadBuffer(&drawArgs, sizeof(drawArgs));
        lastTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        f.BeginFrame();
        CHECK(gfx::TryRecordTranslatedExecuteIndirect(
            ctx, cmdSig.Get(), 1u, argBuf.Get(), 0ull, nullptr, 0ull, false, false, counters, &skipReason));
        CHECK(counters.execExecuteIndirect.load() == 1u);
        CHECK(lastTopo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto pxInd = f.EndFrameAndReadback();
        CHECK(pxInd[brOff + 0] > 230u && pxInd[brOff + 1] > 230u && pxInd[brOff + 3] == 255u);

        std::printf("[PASS] TestBridgeDrawRectListTopology (DrawInstanced + DrawIndexed + ExecuteIndirect + fail-closed)\n");
    }

    // 2. Verify LazyGraphicsPsoMaterializer RECTLIST PSO creation, target variant preservation,
    //    explicit MaterializeRectListVariant, DepthStencil1 stream path, and PipelineLibrary non-collision.
    const wchar_t* packPath =
        L"F:\\GTAVI\\GTA6.Xbox.v1.0.2.1-CYBERLEEK\\project\\vicebox\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
    cache::PackCache pack;
    if (!pack.Open(packPath)) {
        std::printf("[SKIP] LazyGraphicsPsoMaterializer .pcshp test (pack not present)\n");
        return;
    }
    const cache::PackIndexEntry* vsEntry = nullptr;
    for (size_t i = 0u; i < pack.EntryCount(); ++i) {
        const auto& e = pack.EntryAt(i);
        if (e.stage == static_cast<uint32_t>(cache::Stage::Vertex) &&
            (e.featureMask & cache::kDefaultRejectFeatureMask) == 0u) {
            vsEntry = &e;
            break;
        }
    }
    CHECK(vsEntry != nullptr);

    const std::filesystem::path tmpLibDir =
        std::filesystem::temp_directory_path() / L"boxpcxs_rectlist_psolib_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpLibDir, ec);
    std::filesystem::create_directories(tmpLibDir, ec);

    auto library = std::make_shared<cache::TranslatedPipelineLibrary>(f.device.Get(), tmpLibDir);
    CHECK(SUCCEEDED(library->Status()));

    gfx::LazyGraphicsPsoMaterializer materializer;

    // Base non-RECTLIST spec (TRIANGLELIST, depth-only).
    auto triSpec = std::make_shared<gfx::LazyGraphicsPsoSpec>();
    triSpec->primaryEntry = vsEntry;
    triSpec->psEntry = nullptr;
    triSpec->isMesh = false;
    triSpec->isRectList = false;
    triSpec->useDepthStencil1 = false;
    triSpec->desc.SampleMask = UINT_MAX;
    triSpec->desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    triSpec->desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    triSpec->desc.DepthStencilState.DepthEnable = TRUE;
    triSpec->desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    triSpec->desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    triSpec->desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    triSpec->desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    triSpec->desc.SampleDesc = {1u, 0u};

    gfx::MaterializedGraphicsPso triMat{};
    HRESULT pubHr = E_FAIL;
    CHECK_HR(materializer.MaterializeOnFirstBind(
        f.device.Get(), pack, library, nullptr, triSpec,
        [&](HRESULT hr, gfx::MaterializedGraphicsPso m) {
            pubHr = hr;
            triMat = std::move(m);
        },
        /*syncOnMiss=*/true));
    CHECK_HR(pubHr);
    CHECK(triMat.pipeline && triMat.rootSignature && triMat.plan);
    CHECK(!triMat.isRectListVariant);
    CHECK(triMat.rectListGsSignatureHash == 0ull);
    f.AssertNoDebugErrors();

    // RECTLIST spec (spec->isRectList = true, same VS + fixed state) must NOT collide with triMat!
    auto rectSpec = std::make_shared<gfx::LazyGraphicsPsoSpec>(*triSpec);
    rectSpec->isRectList = true;
    gfx::MaterializedGraphicsPso rectMat{};
    pubHr = E_FAIL;
    CHECK_HR(materializer.MaterializeOnFirstBind(
        f.device.Get(), pack, library, nullptr, rectSpec,
        [&](HRESULT hr, gfx::MaterializedGraphicsPso m) {
            pubHr = hr;
            rectMat = std::move(m);
        },
        /*syncOnMiss=*/true));
    CHECK_HR(pubHr);
    CHECK(rectMat.pipeline && rectMat.rootSignature && rectMat.plan);
    CHECK(rectMat.isRectListVariant);
    CHECK(rectMat.rectListGsSignatureHash != 0ull);
    CHECK(!rectMat.loadedFromCache);
    CHECK(rectMat.pipeline.Get() != triMat.pipeline.Get());
    f.AssertNoDebugErrors();

    // Second MaterializeOnFirstBind with raw Xbox TYPE_RECT (19) must hit the cache/dedup!
    auto rawRectSpec = std::make_shared<gfx::LazyGraphicsPsoSpec>(*triSpec);
    rawRectSpec->isRectList = false;
    rawRectSpec->desc.PrimitiveTopologyType =
        static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(gfx::kXboxPrimitiveTopologyTypeRect);
    gfx::MaterializedGraphicsPso rawRectMat{};
    pubHr = E_FAIL;
    CHECK_HR(materializer.MaterializeOnFirstBind(
        f.device.Get(), pack, library, nullptr, rawRectSpec,
        [&](HRESULT hr, gfx::MaterializedGraphicsPso m) {
            pubHr = hr;
            rawRectMat = std::move(m);
        },
        /*syncOnMiss=*/true));
    CHECK_HR(pubHr);
    CHECK(rawRectMat.isRectListVariant);
    CHECK(rawRectMat.rectListGsSignatureHash == rectMat.rectListGsSignatureHash);
    CHECK(rawRectMat.loadedFromCache);
    f.AssertNoDebugErrors();

    // Explicit MaterializeRectListVariant from triSpec (targetSignature == nullptr) hits the same key!
    gfx::MaterializedGraphicsPso varNullSig{};
    CHECK_HR(materializer.MaterializeRectListVariant(
        f.device.Get(), pack, library, triSpec, triMat.rootSignature.Get(), *triMat.plan,
        nullptr, varNullSig));
    CHECK(varNullSig.pipeline && varNullSig.isRectListVariant);
    CHECK(varNullSig.rectListGsSignatureHash == rectMat.rectListGsSignatureHash);
    CHECK(varNullSig.loadedFromCache);
    f.AssertNoDebugErrors();

    // Explicit MaterializeRectListVariant with alternate DSV target signature.
    gfx::GraphicsTargetSignature altSig{};
    altSig.numRtvs = 0u;
    altSig.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    altSig.sampleCount = 1u;
    gfx::MaterializedGraphicsPso varAltSig{};
    CHECK_HR(materializer.MaterializeRectListVariant(
        f.device.Get(), pack, library, triSpec, triMat.rootSignature.Get(), *triMat.plan,
        &altSig, varAltSig));
    CHECK(varAltSig.pipeline && varAltSig.isRectListVariant);
    CHECK(varAltSig.rectListGsSignatureHash == rectMat.rectListGsSignatureHash);
    CHECK(varAltSig.plan && varAltSig.plan->dsvFormat == DXGI_FORMAT_D24_UNORM_S8_UINT);
    f.AssertNoDebugErrors();

    // MaterializeTargetVariant on a spec->isRectList==true PSO must preserve RECTLIST GS!
    gfx::MaterializedGraphicsPso preservedTargetVar{};
    CHECK_HR(materializer.MaterializeTargetVariant(
        f.device.Get(), pack, library, rectSpec, rectMat.rootSignature.Get(), *rectMat.plan,
        altSig, preservedTargetVar));
    CHECK(preservedTargetVar.pipeline && preservedTargetVar.isRectListVariant);
    CHECK(preservedTargetVar.rectListGsSignatureHash == rectMat.rectListGsSignatureHash);
    CHECK(preservedTargetVar.loadedFromCache);
    f.AssertNoDebugErrors();

    // DepthStencil1 stream path with RECTLIST GS (BuildRectListGraphicsPipelineStream).
    auto ds1RectSpec = std::make_shared<gfx::LazyGraphicsPsoSpec>(*rectSpec);
    ds1RectSpec->useDepthStencil1 = true;
    std::memcpy(&ds1RectSpec->depthStencil1, &ds1RectSpec->desc.DepthStencilState, sizeof(D3D12_DEPTH_STENCIL_DESC));
    ds1RectSpec->depthStencil1.DepthBoundsTestEnable = TRUE;
    gfx::MaterializedGraphicsPso ds1RectMat{};
    pubHr = E_FAIL;
    CHECK_HR(materializer.MaterializeOnFirstBind(
        f.device.Get(), pack, library, nullptr, ds1RectSpec,
        [&](HRESULT hr, gfx::MaterializedGraphicsPso m) {
            pubHr = hr;
            ds1RectMat = std::move(m);
        },
        /*syncOnMiss=*/true));
    CHECK_HR(pubHr);
    CHECK(ds1RectMat.pipeline && ds1RectMat.isRectListVariant);
    CHECK(ds1RectMat.rectListGsSignatureHash == rectMat.rectListGsSignatureHash);
    f.AssertNoDebugErrors();

    // Mesh PSO must reject MaterializeRectListVariant with DXGI_ERROR_UNSUPPORTED.
    auto meshSpec = std::make_shared<gfx::LazyGraphicsPsoSpec>(*triSpec);
    meshSpec->isMesh = true;
    gfx::MaterializedGraphicsPso meshVar{};
    CHECK(materializer.MaterializeRectListVariant(
        f.device.Get(), pack, library, meshSpec, triMat.rootSignature.Get(), *triMat.plan,
        nullptr, meshVar) == DXGI_ERROR_UNSUPPORTED);

    library.reset();
    std::filesystem::remove_all(tmpLibDir, ec);
    std::printf("[PASS] TestBridgeMaterializerAndDrawIntegration (OnFirstBind + RectListVariant + TargetVariant + DS1 + PipelineLibrary)\n");
}

} // namespace

int main()
{
    TestProvableTopologyAndCoordinateSemantics();

    SdkDxcTools dxc;
    CHECK(dxc.Init());
    TestDxilValidationSyntheticAndPcshp(dxc);
    TestWarpGpuRectListExecution(dxc);
    TestBridgeMaterializerAndDrawIntegration(dxc);

    std::printf("ALL RECTLIST TESTS PASSED\n");
    return 0;
}

