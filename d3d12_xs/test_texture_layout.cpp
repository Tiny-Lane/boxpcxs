#include "uma_upload/uma_upload_layout.h"
#include <cstdio>
#include <cstdlib>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

int main() {
    using namespace pc_compat;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 257;
    desc.Height = 129;
    desc.DepthOrArraySize = 4;
    desc.MipLevels = 3;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = {1, 0};
    for (UINT mode : {0u, 1u, 2u, 5u, 6u, 9u, 10u}) {
        desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
        ScarlettTextureLayout full{}, single{}, clamped{};
        CHECK(ComputeScarlettTextureLayout(desc, full) == S_OK);
        auto one = desc;
        one.DepthOrArraySize = 1;
        CHECK(ComputeScarlettTextureLayout(one, single) == S_OK);
        CHECK(full.slices == 4u && full.totalSizeBytes == 4u * single.totalSizeBytes);
        CHECK(full.arrayStrideBytes == single.arrayStrideBytes);
        CHECK(full.Mip0Bytes() == single.Mip0Bytes());
        CHECK(full.MinResidentBytes() == single.MinResidentBytes());
        for (UINT m = 0; m < full.mipLevels; ++m) {
            const auto& a = full.mips[m];
            const auto& b = single.mips[m];
            CHECK(a.sizeBytes == 4u * b.sizeBytes);
            CHECK(full.SubresourceBytes(a) == b.sizeBytes);
            CHECK(a.offsetBytes == b.offsetBytes);
            const size_t base = a.inMipTail ? 0u : a.offsetBytes;
            CHECK(base + full.SubresourceBytes(a) <= full.arrayStrideBytes);
        }
        CHECK(MakeMipClampedScarlettLayout(full, 1, clamped));
        CHECK(clamped.totalSizeBytes == full.totalSizeBytes);
        CHECK(clamped.arrayStrideBytes == full.arrayStrideBytes);
        CHECK(clamped.mips[0].offsetBytes == full.mips[1].offsetBytes);
        CHECK(clamped.Mip0Bytes() == full.SubresourceBytes(full.mips[1]));
    }
    // Odd-sized linear mip chains use the same padded extents and reverse offsets as XG.
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ScarlettTextureLayout linear{};
    CHECK(ComputeScarlettTextureLayout(desc, linear) == S_OK);
    CHECK(linear.mips[2].offsetBytes == 0u);
    CHECK(linear.mips[2].pitchElements == 128u && linear.mips[2].paddedHeightElements == 33u);
    CHECK(linear.mips[1].offsetBytes == linear.mips[2].slice2DSizeBytes);
    CHECK(linear.mips[0].offsetBytes == linear.mips[1].offsetBytes + linear.mips[1].slice2DSizeBytes);
    CHECK(linear.arrayStrideBytes == linear.mips[0].offsetBytes + linear.mips[0].slice2DSizeBytes);
    CHECK(linear.MinResidentBytes() == linear.mips[2].slice2DSizeBytes);
    for (UINT mode : {3u, 4u, 7u, 8u, 11u}) {
        desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
        CHECK(ComputeScarlettTextureLayout(desc, linear) == DXGI_ERROR_UNSUPPORTED);
    }
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.DepthOrArraySize = 17;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x109u);
    ScarlettTextureLayout volume{};
    CHECK(ComputeScarlettTextureLayout(desc, volume) == S_OK);
    CHECK(volume.volume && volume.slices == 1u);
    CHECK(volume.SubresourceBytes(volume.mips[0]) == volume.mips[0].sizeBytes);
    for (UINT mode : {2u,6u,10u,17u,18u,21u,22u,24u,25u,26u,27u,31u}) {
        desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
        CHECK(ComputeScarlettTextureLayout(desc, volume) == DXGI_ERROR_UNSUPPORTED);
    }
    CHECK(volume.totalSizeBytes == 0u);
    std::puts("PASS: UMA/SRV array and clamped offsets, linear mip order, and unsupported swizzle rejection.");
}
