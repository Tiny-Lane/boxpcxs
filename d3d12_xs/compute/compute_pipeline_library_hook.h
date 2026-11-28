#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../scarlett_compute_translation.h"

namespace pc_compat {

// Optional external PSO cache / ID3D12PipelineLibrary1 hook for CreateTranslatedComputePipelineState.
// Kept in compute/ so callers that do not need PSO library persistence require zero header changes.
struct ComputePipelineLibraryCallbacks {
    void* userContext = nullptr;

    // Return S_OK and populate *outPipelineState on cache hit.
    HRESULT (*tryLoadCompute)(
        void* userContext,
        ID3D12Device* device,
        const wchar_t* cacheKey,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
        REFIID iid,
        void** outPipelineState) noexcept = nullptr;

    // Invoked after a fresh Desktop compute PSO is created so the library can persist it.
    void (*storeCompute)(
        void* userContext,
        ID3D12Device* device,
        const wchar_t* cacheKey,
        ID3D12PipelineState* pipelineState) noexcept = nullptr;
};

// Registers or updates a per-device ComputePipelineLibraryCallbacks hook consulted automatically
// by CreateTranslatedComputePipelineState whenever a deterministic cross-run PSO key is available.
void RegisterDeviceComputePipelineLibraryHook(
    ID3D12Device* device,
    const ComputePipelineLibraryCallbacks& callbacks) noexcept;

void UnregisterDeviceComputePipelineLibraryHook(ID3D12Device* device) noexcept;

// Explicit per-call overload accepting an optional ComputePipelineLibraryCallbacks pointer.
HRESULT CreateTranslatedComputePipelineStateWithLibrary(
    ID3D12Device* device,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& original,
    const ComputeTranslationOptions& options,
    const ComputePipelineLibraryCallbacks* libraryHook,
    REFIID iid,
    void** outPipelineState,
    ComputeTranslationResult* outResult = nullptr);

// Convenience overload using an ID3D12PipelineLibrary1 instance directly via COM vtables
// (LoadComputePipeline on lookup, StorePipeline on miss; suppresses benign D3D12 #971 miss warnings).
HRESULT CreateTranslatedComputePipelineStateWithD3d12Library(
    ID3D12Device* device,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& original,
    const ComputeTranslationOptions& options,
    ID3D12PipelineLibrary1* pipelineLibrary,
    REFIID iid,
    void** outPipelineState,
    ComputeTranslationResult* outResult = nullptr);

} // namespace pc_compat
