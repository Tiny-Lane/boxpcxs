#pragma once

#include "audio_mixer.h"
#include "audio_types.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace pc_compat::audio {

using XDspStreamId = uint32_t;
inline constexpr XDspStreamId kInvalidXDspStreamId = 0u;

struct ChadXdspStats {
    uint32_t maxStreams            = 0u;
    uint32_t activeStreams         = 0u;
    uint32_t peakActiveStreams     = 0u;
    uint64_t commandsSubmitted     = 0u;
    uint64_t framesProcessed       = 0u;
    uint64_t convolutionCommands   = 0u;
    uint64_t passthroughCommands   = 0u;
    uint64_t streamLimitRejections = 0u;
};

struct SharedRealFftPlan {
    uint32_t              realN = 0u;
    std::vector<uint32_t> bitRev;
    std::vector<float>    fwdRe;
    std::vector<float>    fwdIm;
    std::vector<float>    invRe;
    std::vector<float>    invIm;
    std::vector<float>    rfftRe; // cos(-2*pi*k/N), k=0..M/2
    std::vector<float>    rfftIm; // sin(-2*pi*k/N), k=0..M/2
};

class ChadXdspBackend {
public:
    ChadXdspBackend() = default;
    ~ChadXdspBackend();

    ChadXdspBackend(const ChadXdspBackend&) = delete;
    ChadXdspBackend& operator=(const ChadXdspBackend&) = delete;

    void AttachMixBus(AudioMixBus* mixBus, bool tapOutputToBus = false) noexcept;

    AudioStatus Connect(
        void*    memoryBuffer,
        uint32_t memoryBufferBytes,
        uint32_t maxStreams = kXDspDefaultMaxStreams,
        uint32_t queueDepth = kXDspCommandRingCapacity,
        uint32_t flags = 0u);

    AudioStatus Disconnect();
    bool        IsConnected() const noexcept;

    AudioStatus Activate(
        const XDspActivateConfig* config,
        XDspStreamStatus**        outStatusBlock,
        XDspStreamId&             outStreamId,
        const VoiceParams&        busVoiceParams = VoiceParams{1.0f, 0.0f, 1.0f, false, MixBusId::Xdsp, ResampleQuality::Hermite4},
        bool enableEnvelope = false);

    AudioStatus SubmitCommand(
        XDspStreamId                 streamId,
        const XDspSubmitCommandDesc& commandDesc,
        uint32_t*                    outCommandId = nullptr);

    // Lock-free single-stream fast path for dedicated per-stream callers (e.g. chad.dll SoftwareDsp)
    // where the caller already owns exclusive access to this backend instance and valid input/output buffers.
    // When planarLayout is true, multi-channel buffers are laid out as ch0[0..frames-1], ch1[0..frames-1], ...
    // matching Scarlett planar CHAD stream layout.
    AudioStatus SubmitSingleStreamFast(
        XDspStreamId streamId,
        float        param0,
        float        param1,
        const float* inputBuffer,
        float*       outputBuffer,
        uint32_t     frames,
        bool*        outHasNonZero = nullptr,
        bool*        outFastSkipped = nullptr,
        bool         planarLayout = false,
        const float* envelope = nullptr) noexcept;

    AudioStatus Deactivate(XDspStreamId streamId);

    ChadXdspStats GetStats() const;

private:
    struct CommandRecord {
        uint32_t    commandId     = 0u;
        uint32_t    framesWritten = 0u;
        float       param0        = 0.0f;
        float       param1        = 0.0f;
        const void* inputBuffer   = nullptr;
        void*       outputBuffer  = nullptr;
    };

    struct StreamSlot {
        XDspStreamId       id                = kInvalidXDspStreamId;
        bool               active            = false;
        uint32_t           blockSamples      = kXDspDefaultBlockSamples;
        uint32_t           channels          = 1u;
        uint32_t           processType       = 1u;
        bool               polarFormat       = false;
        uint32_t           nextCommandId     = 1u;
        uint64_t           commandsSubmitted = 0u;
        XDspStreamStatus   status{1u, 0u, 0u, 0u};

        std::vector<float> irCoeffs;
        std::vector<float> overlapTail;
        std::vector<uint32_t> tailActiveSamples;
        std::vector<float> nextTailScratch;
        std::vector<float> scratchOut;
        // Precomputed Real-Packed N/2 Radix-2 FFT overlap-add state for long IRs (>= 64 taps, zero per-block allocs).
        // fftSize = N (real convolution size); halfFftSize = M = N/2 (complex FFT size).
        uint32_t           fftSize = 0u;
        uint32_t           halfFftSize = 0u;
        std::shared_ptr<const SharedRealFftPlan> fftPlan;
        std::vector<float> irFftRe;
        std::vector<float> irFftIm;
        std::vector<float> fftBufRe;
        std::vector<float> fftBufIm;
        std::vector<float> convOutScratch;
        // Long-IR uniform partitioned convolution. Spectra are 2*blockSamples
        // complex bins; all per-submit scratch and delay-line storage is preallocated.
        size_t partitionCount = 0u;
        size_t partitionHead = 0u;
        size_t partitionHistoryCount = 0u;
        std::vector<float> partitionGains;
        std::vector<float> partitionIrRe, partitionIrIm;
        std::vector<float> partitionHistoryRe, partitionHistoryIm;
        std::vector<uint8_t> partitionHistoryActive;
        std::vector<size_t> nonzeroPartitions;

        PcmStreamHandle busStream = kInvalidPcmStreamHandle;
        std::array<CommandRecord, kXDspCommandRingCapacity> ring{};
    };

    static void ProcessStreamAudio(
        StreamSlot&  slot,
        const float* inF,
        float*       outF,
        uint32_t     frames,
        float        p0,
        float        p1,
        bool         planarLayout,
        bool&        outUsedConvolution,
        bool&        outHasNonZero,
        bool&        outFastSkipped,
        const float* envelope = nullptr) noexcept;

    mutable std::mutex mutex_;
    std::shared_ptr<StreamSlot> singleStreamFast_;
    bool               connected_         = false;
    void*              memoryBuffer_      = nullptr;
    uint32_t           memoryBufferBytes_ = 0u;
    uint32_t           maxStreams_        = 0u;
    XDspStreamId       nextStreamId_      = 1u;

    uint32_t activeStreamCount_      = 0u;
    uint32_t peakActiveStreamCount_  = 0u;
    uint64_t totalCommandsSubmitted_ = 0u;
    uint64_t totalFramesProcessed_   = 0u;
    uint64_t convolutionCommands_    = 0u;
    uint64_t passthroughCommands_    = 0u;
    uint64_t streamLimitRejections_  = 0u;

    std::vector<std::shared_ptr<StreamSlot>> ownedStreams_;
    std::unordered_map<XDspStreamId, std::shared_ptr<StreamSlot>> activeStreams_;

    AudioMixBus* mixBus_         = nullptr;
    bool         tapOutputToBus_ = false;
};

} // namespace pc_compat::audio
