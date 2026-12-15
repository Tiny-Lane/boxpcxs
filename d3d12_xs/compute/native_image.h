#pragma once

#include "../translated/native_program.h"
#include "../descriptors/stride_layout.h"

#include <bitset>

namespace pc_compat::compute_detail {

// PSV resource kind and GFX10 MIMG.DIM use different numbers. Keep the
// coordinate count and the read/write handle types attached to both keys.
// Three coordinates alone cannot distinguish a volume from an array.
struct ImageShape {
    using Kind = translated_shader_cache::NativeView::Kind;
    UINT psv, dim, coords;
    Kind srv, uav;
    const char* texture;
    UINT heapTag;
};
inline constexpr std::array<ImageShape,5> imageShapes{{
    {1,0,1,ImageShape::Kind::Texture1D,      ImageShape::Kind::Line,         "Texture1D",      stride_layout::texture1D},
    {2,1,2,ImageShape::Kind::Texture2D,      ImageShape::Kind::Surface,      "Texture2D",      stride_layout::texture2D},
    {4,2,3,ImageShape::Kind::Texture3D,      ImageShape::Kind::Volume,       "Texture3D",      stride_layout::texture3D},
    {5,3,3,ImageShape::Kind::TextureCube,    ImageShape::Kind::None,         "TextureCube",    stride_layout::textureCube},
    {7,5,3,ImageShape::Kind::Texture2DArray, ImageShape::Kind::SurfaceArray, "Texture2DArray", stride_layout::texture2DArray},
}};

// The compact views name physical FSSM offsets. Root arguments and table
// spans retain title slots, so offsets from two different heaps never alias.
struct ImageProgram {
    // A single guest table pointer can address many more descriptors
    // than the number of SGPRs in the user-data window.
    static constexpr UINT maxViews = 128;
    NativeRejection rejection;
    std::string source;
    std::array<UINT, 3> group{};
    // Preserve the guest dimensions for DispatchThreads and indirect
    // arguments. Only DXIL reflection uses the physical launch shape.
    std::array<UINT, 3> hostGroup{};
    UINT flags = 0;
    bool directBufferRead = false, directTextureRead = false;
    // Only instantiate typed loads for dimensions used by the shader.
    UINT directTextureLoadMask = 0;
    bool directTypedRead = false, directTypedStore = false;
    // An output-only creation root cannot name multiple physical writes.
    // Require an independent typed FORMAT consumer at every physical slot.
    bool requireTypedStores = false;
    bool directTextureStore = false;
    bool directBufferCount = false, directBufferAddress = false;
    bool dynamicSampler = false;
    bool registerFaults = false;
    bool guestMemory = false;
    UINT directRegister = UINT_MAX;
    std::vector<translated_shader_cache::NativeView> views;
    // A fetched descriptor is live even when no later memory instruction
    // consumed it. Only a complete first pass may nominate unused entries.
    std::bitset<maxViews> tableLoads, unusedViews;
    std::vector<translated_shader_cache::UserDataEntry> inputs;
    std::vector<translated_shader_cache::TranslatedTableSpan> spans;
    std::array<UINT,32> userRegisters{};
    // The implicit resource and sampler heap pointers are not table slots.
    // Preserve their identity through register copies without publishing a VA.
    std::array<UINT,2> heapRegisters{UINT_MAX,UINT_MAX};
    std::vector<translated_shader_cache::StaticSamplerSpec> samplers;
    // Root declarations can be reordered or aliased. Host sampler slots
    // follow first use of a four-word inline descriptor in the program.
    std::vector<NativeStaticSampler> samplerBindings;
    std::vector<std::array<UINT,4>> samplerWords;
    std::vector<translated_shader_cache::NativeSamplerUse> directSamplerSlots;
};

namespace rdna {
void AppendCubeHelper(const ImageProgram& program, std::string& source);
}

// Both compute and graphics consume a root SRV as an address pair.
bool RawRootSrvLayout(native_shader::Bytes layout, UINT slot, UINT first, UINT reg) noexcept;

// FSSM ordinals select the compact records. PSV supplies the distinct
// logical keys and each consuming MIMG must still match a decoded state.
bool ReadCompactSampler(const uint8_t* record, translated_shader_cache::StaticSamplerSpec& spec) noexcept;
bool ResolveCompactSamplers(native_shader::Bytes container, UINT params, native_shader::Bytes declarations,
                            std::span<const UINT> slots, std::span<NativeStaticSampler> bindings,
                            native_shader::Stage stage);
NativeRootLayout CompleteRootLayout(native_shader::Bytes declarations, native_shader::Bytes container,
                                    UINT userLimit, const std::array<UINT,2>& heaps) noexcept;
// Physical names only. Graphics checks the original static samplers at
// PSO creation. Compute must additionally prove its registered root.
bool HasEmbeddedImageDictionary(const NativeRootLayout& layout, std::span<const NativeTableRange> ranges) noexcept;
bool ReadGraphicsDictionary(const NativeRootLayout& layout, std::span<const NativeTableRange> ranges,
                            GraphicsRootDictionary& dictionary);
bool HasCompleteImageDictionary(native_shader::Bytes root, const NativeRootLayout& layout,
                                std::span<const NativeTableRange> ranges,
                                std::span<const NativeStaticSampler> measured,
                                std::span<const NativeStaticSampler> compact) noexcept;
bool SameImageSamplers(const ImageProgram& measured, const ImageProgram& live) noexcept;
bool ReadImageBindings(const native_shader::Program& program, native_shader::Bytes psv,
                       native_shader::Bytes root, ImageProgram& out, native_shader::Bytes container={},
                       const ImageProgram* measured=nullptr);
bool LowerImageProgram(const native_shader::Program& program, native_shader::Bytes psv,
                       native_shader::Bytes root, ImageProgram& out, native_shader::Bytes container={});

} // namespace pc_compat::compute_detail
