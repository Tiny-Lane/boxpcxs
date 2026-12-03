#include "chad_abi.h"
#include "../acphal/audio_trace.h"
#include "pc_compat_audio/audio_shared_host.h"
#include "pc_compat_audio/chad_xdsp_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace {

namespace audio = pc_compat::audio;

constexpr std::uintptr_t kHandleTagMask     = static_cast<std::uintptr_t>(0xFFFFFFFF00000000ULL);
constexpr std::uintptr_t kSessionHandleTag  = static_cast<std::uintptr_t>(0x4348414400000000ULL); // 'CHAD'
constexpr std::uintptr_t kStreamHandleTag   = static_cast<std::uintptr_t>(0x4348535400000000ULL); // 'CHST'
constexpr UINT32 kMaxBlockSamples = 8192u;
constexpr UINT32 kFftIrPartitionFloats = 2048u;

// Real CPU DSP is enabled by default unless PC_COMPAT_AUDIO_REAL_DSP is explicitly "0".
bool SoftwareDspEnabled() noexcept
{
    return !pc_compat::audio_rt::EnvVarEqualsZero(L"PC_COMPAT_AUDIO_REAL_DSP");
}

bool SafeCopyBytes(void* destination, const void* source, std::size_t bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!destination || !source) {
        return false;
    }
    __try {
        std::memcpy(destination, source, bytes);
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool SafeZeroBytes(void* destination, std::size_t bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!destination) {
        return false;
    }
    __try {
        std::memset(destination, 0, bytes);
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

HRESULT BackendResult(audio::AudioStatus status) noexcept
{
    switch (status) {
    case audio::AudioStatus::Ok:           return S_OK;
    case audio::AudioStatus::InvalidArg:   return E_INVALIDARG;
    case audio::AudioStatus::OutOfMemory:  return E_OUTOFMEMORY;
    case audio::AudioStatus::LimitReached: return XDSP_E_STREAM_LIMIT_REACHED;
    case audio::AudioStatus::NotReady:     return XDSP_E_NOT_ACTIVE;
    case audio::AudioStatus::NotFound:     return E_HANDLE;
    default:                              return E_UNEXPECTED;
    }
}

// Keep the backend away from caller-owned audio buffers and the public status block.
struct SoftwareDsp {
    std::vector<float> input;
    std::vector<float> output;
    std::vector<float> tapInterleaved;
    audio::ChadXdspBackend backend;
    audio::XDspStreamId streamId = audio::kInvalidXDspStreamId;
    std::unique_ptr<audio::ChadXdspBackend> rightBackend;
    audio::XDspStreamId rightStreamId = audio::kInvalidXDspStreamId;
    std::vector<float> multiplier;
    std::vector<float> planarScratch;
    std::vector<float> envelopeGains;
    size_t envelopeStride = 0u;
    UINT32 blockSamples = 0u;
    UINT32 channels = 1u;
    UINT32 processType = 1u;
    bool planar = false;

    HRESULT Submit(const XDspSubmitCommandDesc& desc, std::size_t bytes, bool& outHasNonZero, bool& outFastSkipped, const float* envelope) noexcept
    {
        outHasNonZero = false;
        outFastSkipped = false;
        if (!pc_compat::audio_rt::ProbeWritablePages(desc.outputBuffer, bytes) ||
            !SafeCopyBytes(input.data(), desc.inputBuffer, bytes)) {
            return E_INVALIDARG;
        }
        if (desc.blockBufferMultiplier) {
            if (processType != 2u || !SafeCopyBytes(multiplier.data(), desc.blockBufferMultiplier, bytes)) return E_INVALIDARG;
            for (UINT32 i = 0; i < blockSamples; ++i) input[i] *= multiplier[i];
        }
        if (envelope && !envelopeGains.empty()) {
            if (!SafeCopyBytes(envelopeGains.data(), envelope, envelopeGains.size() * sizeof(float)) ||
                !std::all_of(envelopeGains.begin(), envelopeGains.end(), [](float gain) { return std::isfinite(gain); }))
                return E_INVALIDARG;
        }
        const float* gains = envelope && !envelopeGains.empty() ? envelopeGains.data() : nullptr;
        const float begin = std::isfinite(desc.beginScale) ? desc.beginScale : 0.0f;
        const float end = std::isfinite(desc.endScale) ? desc.endScale : 0.0f;
        const bool ramp = processType == 1u && begin != end;
        const float backendScale = processType == 1u && !ramp ? begin : 1.0f;
        const float* in = input.data();
        if (rightBackend && !planar) {
            for (UINT32 i = 0; i < blockSamples; ++i) {
                planarScratch[i] = input[2u*i];
                planarScratch[blockSamples+i] = input[2u*i+1u];
            }
            in = planarScratch.data();
        }
        HRESULT hr = BackendResult(backend.SubmitSingleStreamFast(
            streamId, backendScale, backendScale, in, output.data(), blockSamples,
            &outHasNonZero, &outFastSkipped, planar, gains));
        if (FAILED(hr)) return hr;
        if (rightBackend) {
            bool nz = false, skipped = false;
            hr = BackendResult(rightBackend->SubmitSingleStreamFast(
                rightStreamId, backendScale, backendScale, in + blockSamples, output.data() + blockSamples,
                blockSamples, &nz, &skipped, false, gains ? gains + envelopeStride : nullptr));
            if (FAILED(hr)) return hr;
            outFastSkipped &= skipped;
            outHasNonZero |= nz;
            if (!planar) {
                for (UINT32 i = 0; i < blockSamples; ++i) {
                    planarScratch[2u*i] = output[i];
                    planarScratch[2u*i+1u] = output[blockSamples+i];
                }
                std::copy(planarScratch.begin(), planarScratch.end(), output.begin());
            }
        }
        if (ramp) {
            const float step = (end - begin) / static_cast<float>(blockSamples);
            outHasNonZero = false;
            for (UINT32 i = 0; i < blockSamples; ++i) {
                const float gain = begin + static_cast<float>(i) * step;
                for (UINT32 c = 0; c < channels; ++c) {
                    float& sample = output[planar ? size_t{c} * blockSamples + i : size_t{i} * channels + c];
                    sample *= gain;
                    outHasNonZero |= std::fabs(sample) > 1e-6f;
                }
            }
        }
        return SafeCopyBytes(desc.outputBuffer, output.data(), bytes) ? S_OK : E_INVALIDARG;
    }
};

struct XDspSession;

struct XDspStream {
    std::weak_ptr<XDspSession>    session;
    std::uintptr_t               handleKey = 0u;
    std::mutex                   mutex;
    bool                         active    = true;
    std::unique_ptr<SoftwareDsp>  dsp;
    UINT32                       tapStream = audio::kInvalidPcmStreamHandle;
    UINT32                       blockSamples = XDSP_DEFAULT_BLOCK_SAMPLES;
    UINT32                       channels     = 1u;
    UINT32                       processType = 1u;
    UINT32                       nextCommandId = 1u;
    uint64_t                     irBudgetFrames = 0u;
    XDspStreamStatus             status{0u, 0u, 0u, S_OK};
};

struct XDspSession {
    XDspSession(void* mem, UINT32 memBytes, UINT32 maxStr, UINT32 maxChannels, UINT32 aggregateIrSeconds,
                bool enableDsp, bool tapOffload, const audio::PcCompatAudioSharedHostV1* host) noexcept
        : memoryBuffer(mem),
          memoryBufferBytes(memBytes),
          maximumStreamCount(maxStr),
          maximumChannelCount(maxChannels),
          aggregateImpulseResponseInSeconds(aggregateIrSeconds),
          softwareDsp(enableDsp),
          tapOffloadToMixBus(tapOffload),
          sharedHost(host)
    {}

    std::mutex mutex;
    void* const memoryBuffer;
    const UINT32 memoryBufferBytes;
    const UINT32 maximumStreamCount;
    const UINT32 maximumChannelCount;
    const UINT32 aggregateImpulseResponseInSeconds;
    const bool softwareDsp;
    const bool tapOffloadToMixBus;
    std::atomic<const audio::PcCompatAudioSharedHostV1*> sharedHost{nullptr};
    std::atomic<bool> connected{true};
    UINT32 activeStreamCount = 0u;
    uint64_t activeIrFrames = 0u;
    std::atomic<UINT32> activeStreamCountAtomic{0u};
    // Keep deactivated streams alive until session disconnect so status pointers remain readable.
    std::vector<std::shared_ptr<XDspStream>> ownedStreams;

    std::size_t ClampToMemory(const void* buffer, std::size_t bytes) const noexcept
    {
        const auto base = reinterpret_cast<std::uintptr_t>(memoryBuffer);
        const auto address = reinterpret_cast<std::uintptr_t>(buffer);
        if (memoryBuffer && address >= base && address - base < memoryBufferBytes) {
            return std::min(bytes, memoryBufferBytes - (address - base));
        }
        return bytes;
    }
};

HRESULT InitializeSoftwareDsp(XDspStream& stream, const XDspSession& session, const XDspActivateConfig& cfg)
{
    const std::size_t samples = static_cast<std::size_t>(cfg.blockSize) * cfg.channels;
    if (cfg.blockSize == 0u || cfg.blockSize > kMaxBlockSamples ||
        (cfg.blockSize & (cfg.blockSize - 1u)) != 0u ||
        cfg.channels == 0u || cfg.channels > 2u || samples > XDSP_MAX_OUTPUT_ZERO_BYTES / sizeof(float)) {
        return E_INVALIDARG;
    }
    const bool transform = cfg.streamType == 2u || cfg.streamType == 3u;
    if (transform) {
        if (cfg.channels != 1u || cfg.irSamples != 0u || cfg.irDataPtr ||
            (cfg.mode & ~4u) != 0u ||
            (cfg.blockSize != 512u && cfg.blockSize != 1024u && cfg.blockSize != 2048u)) return E_INVALIDARG;
    } else if (cfg.streamType != 1u) {
        return E_INVALIDARG;
    }
    if ((cfg.irDataPtr == nullptr) != (cfg.irSamples == 0u)) return E_INVALIDARG;
    if (!session.softwareDsp) return S_OK; // Explicit diagnostic opt-out only.

    const bool validDirect = (cfg.mode == 0u) || (cfg.mode == 2u && cfg.channels == 2u);
    const bool validLegacyFftIr = (cfg.mode == 2u && cfg.channels == 1u && cfg.irDataPtr && cfg.irSamples == kFftIrPartitionFloats);
    const bool validScarlettFftIr = ((cfg.mode == 8u || cfg.mode == 10u) && cfg.irDataPtr &&
                                     cfg.irSamples >= kFftIrPartitionFloats &&
                                     (cfg.irSamples % kFftIrPartitionFloats) == 0u);
    if (!transform && !validDirect && !validLegacyFftIr && !validScarlettFftIr) {
        return XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH;
    }

    auto dsp = std::make_unique<SoftwareDsp>();
    std::vector<float> ir;
    const bool stereoIr = cfg.streamType == 1u && (cfg.mode & 8u) && cfg.channels == 2u;
    if (cfg.irSamples > 0u) {
        ir.resize(size_t{cfg.irSamples} * (stereoIr ? 2u : 1u));
        const std::size_t irBytes = ir.size() * sizeof(float);
        if (session.ClampToMemory(cfg.irDataPtr, irBytes) != irBytes ||
            !SafeCopyBytes(ir.data(), cfg.irDataPtr, irBytes) ||
            !std::all_of(ir.begin(), ir.end(), [](float v) { return std::isfinite(v); })) {
            return E_INVALIDARG;
        }
    }
    dsp->input.resize(samples);
    dsp->output.resize(samples);
    dsp->blockSamples = cfg.blockSize;
    dsp->channels = cfg.channels;
    dsp->processType = cfg.streamType;
    dsp->planar = cfg.channels == 2u && (cfg.mode & 2u) != 0u;
    if (cfg.streamType == 2u) dsp->multiplier.resize(samples);
    if (cfg.streamType == 1u && cfg.irSamples) {
        const size_t taps = validLegacyFftIr || validScarlettFftIr ? cfg.irSamples / 2u : cfg.irSamples;
        const size_t partitions = (taps + cfg.blockSize - 1u) / cfg.blockSize;
        dsp->envelopeStride = (partitions + 3u) & ~size_t{3u};
        dsp->envelopeGains.resize(dsp->envelopeStride * (stereoIr ? 2u : 1u));
    }
    if (stereoIr && !dsp->planar) dsp->planarScratch.resize(samples);
    // The adapter enforces the session's public stream limit and memory bounds.
    const HRESULT connect = BackendResult(dsp->backend.Connect(nullptr, 0u, 1u, XDSP_COMMAND_RING_CAPACITY, 0u));
    if (FAILED(connect)) {
        return connect;
    }
    const audio::XDspActivateConfig config{
        cfg.streamType, stereoIr ? 8u : cfg.mode, cfg.blockSize, stereoIr ? 1u : cfg.channels, cfg.irSamples, ir.empty() ? nullptr : ir.data()
    };
    const HRESULT activate = BackendResult(dsp->backend.Activate(&config, nullptr, dsp->streamId, audio::VoiceParams{}, true));
    if (FAILED(activate)) return activate;
    if (stereoIr) {
        dsp->rightBackend = std::make_unique<audio::ChadXdspBackend>();
        HRESULT hr = BackendResult(dsp->rightBackend->Connect(nullptr, 0u, 1u, XDSP_COMMAND_RING_CAPACITY, 0u));
        if (FAILED(hr)) return hr;
        auto right = config;
        right.irDataPtr = ir.data() + cfg.irSamples;
        hr = BackendResult(dsp->rightBackend->Activate(&right, nullptr, dsp->rightStreamId, audio::VoiceParams{}, true));
        if (FAILED(hr)) return hr;
    }
    stream.dsp = std::move(dsp);
    return S_OK;
}

class ChadRegistry {
public:
    HRESULT CreateSession(
        void*   baseBuffer,
        UINT32  baseBufferLength,
        UINT32  aggregateImpulseResponseInSeconds,
        UINT32  maximumStreamCount,
        UINT32  maximumChannelCount,
        HANDLE* outSessionHandle)
    {
        if (!outSessionHandle) {
            return E_POINTER;
        }
        const HANDLE nullHandle = nullptr;
        if (!SafeCopyBytes(outSessionHandle, &nullHandle, sizeof(nullHandle))) {
            return E_POINTER;
        }
        if (maximumStreamCount == 0u || maximumStreamCount > XDSP_MAX_STREAM_LIMIT) {
            return E_INVALIDARG;
        }
        if (maximumChannelCount != 1u && maximumChannelCount != 2u) {
            return E_INVALIDARG;
        }
        if (baseBufferLength > 0u && !baseBuffer) {
            return E_INVALIDARG;
        }

        auto session = std::make_shared<XDspSession>(
            baseBuffer, baseBufferLength, maximumStreamCount, maximumChannelCount,
            aggregateImpulseResponseInSeconds,
            SoftwareDspEnabled(), audio::OffloadTapToMixBusEnabledFromEnv(),
            audio::ResolveProcessSharedAudioHost());

        std::uintptr_t key = 0u;
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            do {
                const std::uint32_t seq = nextSessionSeq_++;
                if (seq == 0u) {
                    continue;
                }
                key = kSessionHandleTag | static_cast<std::uintptr_t>(seq);
            } while (key == 0u || sessions_.find(key) != sessions_.end());
            sessions_.emplace(key, std::move(session));
        }

        const HANDLE handle = reinterpret_cast<HANDLE>(key);
        if (!SafeCopyBytes(outSessionHandle, &handle, sizeof(handle))) {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            sessions_.erase(key);
            return E_POINTER;
        }

        PC_COMPAT_AUDIO_TRACE("chad.dll", "XDspConnectWithMaximumStreamLimit ordinal=2 phase=created",
                              "outHandle=%p handle=%p mem=%p memBytes=%u aggIrSec=%u maxStreams=%u maxCh=%u",
                              outSessionHandle, handle, baseBuffer, baseBufferLength,
                              aggregateImpulseResponseInSeconds, maximumStreamCount, maximumChannelCount);
        return S_OK;
    }

    HRESULT DisconnectSession(HANDLE sessionHandle)
    {
        const std::uintptr_t key = ValidateKey(sessionHandle, kSessionHandleTag);
        if (key == 0u) {
            return E_HANDLE;
        }

        std::shared_ptr<XDspSession> session;
        {
            std::shared_lock<std::shared_mutex> lock(mutex_);
            const auto it = sessions_.find(key);
            if (it == sessions_.end()) {
                return E_HANDLE;
            }
            session = it->second;
        }

        // Match Activate's session -> registry lock order. A rejected disconnect
        // must leave all handles and resources intact for the caller to deactivate.
        std::lock_guard<std::mutex> slock(session->mutex);
        if (!session->connected) {
            return E_HANDLE;
        }
        if (session->activeStreamCount != 0u) {
            return XDSP_E_NOT_ALL_HANDLES_DEACTIVATED;
        }
        session->connected = false;
        std::unique_lock<std::shared_mutex> lock(mutex_);
        sessions_.erase(key);
        return S_OK;
    }

    HRESULT ActivateStream(
        HANDLE                    sessionHandle,
        const XDspActivateConfig* config,
        XDspStreamStatus**        outStatusBlock,
        HANDLE*                   outStreamHandle)
    {
        if (!outStatusBlock || !outStreamHandle) {
            return E_POINTER;
        }
        XDspStreamStatus* nullStatus = nullptr;
        HANDLE nullHandle = nullptr;
        if (!SafeCopyBytes(outStatusBlock, &nullStatus, sizeof(nullStatus)) ||
            !SafeCopyBytes(outStreamHandle, &nullHandle, sizeof(nullHandle))) {
            return E_POINTER;
        }

        XDspActivateConfig cfg{};
        if (!config || !SafeCopyBytes(&cfg, config, sizeof(cfg))) return E_INVALIDARG;

        const std::uintptr_t skey = ValidateKey(sessionHandle, kSessionHandleTag);
        if (skey == 0u) {
            return E_HANDLE;
        }

        std::shared_ptr<XDspSession> session;
        {
            std::shared_lock<std::shared_mutex> lock(mutex_);
            const auto it = sessions_.find(skey);
            if (it == sessions_.end()) {
                return E_HANDLE;
            }
            session = it->second;
        }

        auto stream = std::make_shared<XDspStream>();
        stream->session = session;
        stream->blockSamples = (cfg.blockSize > 0u && cfg.blockSize <= kMaxBlockSamples)
            ? cfg.blockSize
            : XDSP_DEFAULT_BLOCK_SAMPLES;
        stream->channels = cfg.channels;
        stream->processType = cfg.streamType;

        // Publish the handle and status together with session ownership before disconnect can run.
        std::lock_guard<std::mutex> slock(session->mutex);
        if (!session->connected) {
            return E_HANDLE;
        }
        if (cfg.channels == 0u || cfg.channels > session->maximumChannelCount) {
            return E_INVALIDARG;
        }
        if (cfg.streamType == 1u && session->aggregateImpulseResponseInSeconds == 0u) {
            return E_INVALIDARG;
        }
        // Refresh the cached host if AcpHal.dll was loaded after Connect.
        if (const auto* host = audio::ResolveProcessSharedAudioHost()) {
            session->sharedHost.store(host, std::memory_order_release);
        }
        if (session->activeStreamCount >= session->maximumStreamCount) {
            return XDSP_E_STREAM_LIMIT_REACHED;
        }
        // GDKX specifies IR lengths in floats (complex pairs), per channel.
        // Charge the declared length, not the truncated software IR cache.
        if (cfg.streamType == 1u) {
            const uint64_t irChannels = ((cfg.mode & 8u) && cfg.channels == 2u) ? 2u : 1u;
            stream->irBudgetFrames = ((uint64_t{cfg.irSamples} + 1u) / 2u) * irChannels;
            const uint64_t budget = uint64_t{session->aggregateImpulseResponseInSeconds} * audio::kDefaultSampleRate;
            if (stream->irBudgetFrames > budget - session->activeIrFrames) {
                return XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED;
            }
        }
        const HRESULT dspResult = InitializeSoftwareDsp(*stream, *session, cfg);
        if (FAILED(dspResult)) {
            return dspResult;
        }

        XDspStreamStatus* statusPtr = &stream->status;
        HANDLE streamHandle = nullptr;
        session->ownedStreams.push_back(stream);
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            std::uintptr_t streamKey = 0u;
            do {
                const std::uint32_t seq = nextStreamSeq_++;
                if (seq == 0u) {
                    continue;
                }
                streamKey = kStreamHandleTag | static_cast<std::uintptr_t>(seq);
            } while (streamKey == 0u || streams_.find(streamKey) != streams_.end());
            stream->handleKey = streamKey;
            try {
                streams_.emplace(streamKey, stream);
            } catch (...) {
                session->ownedStreams.pop_back();
                throw;
            }

            streamHandle = reinterpret_cast<HANDLE>(streamKey);
            if (!SafeCopyBytes(outStatusBlock, &statusPtr, sizeof(statusPtr)) ||
                !SafeCopyBytes(outStreamHandle, &streamHandle, sizeof(streamHandle))) {
                streams_.erase(streamKey);
                stream->active = false;
                stream->dsp.reset();
                return E_POINTER;
            }
            session->activeIrFrames += stream->irBudgetFrames;
            ++session->activeStreamCount;
            session->activeStreamCountAtomic.store(session->activeStreamCount, std::memory_order_relaxed);
        }

        PC_COMPAT_AUDIO_TRACE("chad.dll", "XDspActivate ordinal=1 phase=activated",
                              "session=%p stream=%p status=%p type=%u mode=%u block=%u ch=%u irSamples=%u",
                              sessionHandle, streamHandle, statusPtr,
                              cfg.streamType, cfg.mode, cfg.blockSize, cfg.channels, cfg.irSamples);
        return S_OK;
    }

    HRESULT DeactivateStream(HANDLE streamHandle)
    {
        const std::uintptr_t key = ValidateKey(streamHandle, kStreamHandleTag);
        if (key == 0u) {
            return E_HANDLE;
        }

        std::shared_ptr<XDspStream> stream;
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            const auto it = streams_.find(key);
            if (it == streams_.end()) {
                return E_HANDLE;
            }
            stream = std::move(it->second);
            streams_.erase(it);
        }

        bool wasActive = false;
        const auto session = stream->session.lock();
        const auto* sharedHost = session ? session->sharedHost.load(std::memory_order_acquire) : nullptr;
        if (!sharedHost) {
            sharedHost = audio::ResolveProcessSharedAudioHost();
        }
        {
            std::lock_guard<std::mutex> stlock(stream->mutex);
            wasActive = stream->active;
            stream->active = false;
            if (stream->tapStream != audio::kInvalidPcmStreamHandle) {
                if (sharedHost && sharedHost->DestroyPcmStream) {
                    (void)sharedHost->DestroyPcmStream(stream->tapStream);
                }
                stream->tapStream = audio::kInvalidPcmStreamHandle;
            }
            stream->dsp.reset();
        }

        UINT32 remainingActive = 0u;
        if (wasActive) {
            if (session) {
                std::lock_guard<std::mutex> slock(session->mutex);
                if (session->activeStreamCount > 0u) {
                    --session->activeStreamCount;
                    session->activeIrFrames -= stream->irBudgetFrames;
                }
                session->activeStreamCountAtomic.store(session->activeStreamCount, std::memory_order_relaxed);
                remainingActive = session->activeStreamCount;
            }
            if (sharedHost && sharedHost->ReportSubsystemActivity) {
                sharedHost->ReportSubsystemActivity(audio::PcCompatAudioSubsysChad, 0u, 0u, remainingActive);
            }
        }
        return S_OK;
    }

    std::shared_ptr<XDspStream> FindStream(HANDLE streamHandle)
    {
        const std::uintptr_t key = ValidateKey(streamHandle, kStreamHandleTag);
        if (key == 0u) {
            return {};
        }
        std::shared_lock<std::shared_mutex> lock(mutex_);
        const auto it = streams_.find(key);
        if (it == streams_.end()) {
            return {};
        }
        return it->second;
    }

private:
    static std::uintptr_t ValidateKey(HANDLE handle, std::uintptr_t expectedTag) noexcept
    {
        if (!handle || handle == INVALID_HANDLE_VALUE) {
            return 0u;
        }
        const auto key = reinterpret_cast<std::uintptr_t>(handle);
        if ((key & kHandleTagMask) != expectedTag) {
            return 0u;
        }
        return key;
    }

    mutable std::shared_mutex mutex_;
    std::uint32_t nextSessionSeq_ = 1u;
    std::uint32_t nextStreamSeq_ = 1u;
    std::unordered_map<std::uintptr_t, std::shared_ptr<XDspSession>> sessions_;
    std::unordered_map<std::uintptr_t, std::shared_ptr<XDspStream>>  streams_;
};

ChadRegistry& Registry()
{
    static ChadRegistry registry;
    return registry;
}

struct XDspSubmitTelemetry {
    std::atomic<uint64_t> calls{0u};
    std::atomic<uint64_t> dspOk{0u};
    std::atomic<uint64_t> zeroFallback{0u};
    std::atomic<uint64_t> multiplierNonNull{0u};
    std::atomic<uint64_t> bytesTruncated{0u};

    static bool ShouldLog(uint64_t count) noexcept
    {
        return count == 1u || count == 2u || count == 4u || count == 8u ||
               count == 64u || count == 512u || count == 4096u ||
               (count > 4096u && (count & (count - 1u)) == 0u);
    }

    void Record(bool usedDsp, bool zeroed, bool hasMultiplier, bool truncated,
                UINT32 blockSamples, UINT32 channels, HRESULT hr) noexcept
    {
        const uint64_t count = calls.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (usedDsp) {
            dspOk.fetch_add(1u, std::memory_order_relaxed);
        }
        if (zeroed) {
            zeroFallback.fetch_add(1u, std::memory_order_relaxed);
        }
        if (hasMultiplier) {
            multiplierNonNull.fetch_add(1u, std::memory_order_relaxed);
        }
        if (truncated) {
            bytesTruncated.fetch_add(1u, std::memory_order_relaxed);
        }
        if (ShouldLog(count) && pc_compat::audio_rt::AudioTraceEnabled()) {
            pc_compat::Trace(
                "[pc_compat] AUDIO chad.dll XDspSubmitTelemetry count=%llu dspOk=%llu zeroFallback=%llu "
                "multiplierNonNull=%llu bytesTruncated=%llu lastBlock=%u lastCh=%u lastHr=0x%08lX\n",
                static_cast<unsigned long long>(count),
                static_cast<unsigned long long>(dspOk.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(zeroFallback.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(multiplierNonNull.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(bytesTruncated.load(std::memory_order_relaxed)),
                blockSamples,
                channels,
                static_cast<unsigned long>(hr));
        }
    }
};

XDspSubmitTelemetry& SubmitTelemetry() noexcept
{
    static XDspSubmitTelemetry telemetry;
    return telemetry;
}

pc_compat::audio_rt::AudioHotPerfTracker& SubmitPerfTracker() noexcept
{
    static pc_compat::audio_rt::AudioHotPerfTracker tracker("chad.dll", "XDspSubmit");
    return tracker;
}

} // namespace

extern "C" {

HRESULT WINAPI XDspConnectWithMaximumStreamLimit(
    void*   baseBuffer,
    UINT32  baseBufferLength,
    UINT32  aggregateImpulseResponseInSeconds,
    UINT32  maximumStreamCount,
    UINT32  maximumChannelCount,
    HANDLE* outSessionHandle)
{
    PC_COMPAT_AUDIO_TRACE("chad.dll", "XDspConnectWithMaximumStreamLimit ordinal=2",
                          "mem=%p memBytes=%u aggIrSec=%u maxStreams=%u maxCh=%u outHandle=%p",
                          baseBuffer, baseBufferLength, aggregateImpulseResponseInSeconds,
                          maximumStreamCount, maximumChannelCount, outSessionHandle);
    try {
        return Registry().CreateSession(
            baseBuffer, baseBufferLength, aggregateImpulseResponseInSeconds,
            maximumStreamCount, maximumChannelCount, outSessionHandle);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

HRESULT WINAPI XDspDisconnect(HANDLE sessionHandle)
{
    PC_COMPAT_AUDIO_TRACE("chad.dll", "XDspDisconnect ordinal=4", "session=%p", sessionHandle);
    try {
        return Registry().DisconnectSession(sessionHandle);
    } catch (...) {
        return E_UNEXPECTED;
    }
}

HRESULT WINAPI XDspActivate(
    HANDLE                    sessionHandle,
    const XDspActivateConfig* config,
    XDspStreamStatus**        outStatusBlock,
    HANDLE*                   outStreamHandle)
{
    PC_COMPAT_AUDIO_TRACE("chad.dll", "XDspActivate ordinal=1",
                          "session=%p config=%p outStatus=%p outStream=%p",
                          sessionHandle, config, outStatusBlock, outStreamHandle);
    try {
        return Registry().ActivateStream(sessionHandle, config, outStatusBlock, outStreamHandle);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

HRESULT WINAPI XDspDeactivate(HANDLE streamHandle)
{
    PC_COMPAT_AUDIO_TRACE("chad.dll", "XDspDeactivate ordinal=3", "stream=%p", streamHandle);
    try {
        return Registry().DeactivateStream(streamHandle);
    } catch (...) {
        return E_UNEXPECTED;
    }
}

HRESULT WINAPI XDspSubmitCommandWithEnvelope(
    HANDLE                       streamHandle,
    const XDspSubmitCommandDesc* commandDesc,
    const float*                 envelope,
    UINT32*                      outCommandId)
{
    pc_compat::audio_rt::BoostAudioThreadPriorityOnce();
    const int64_t tStart = pc_compat::audio_rt::QueryQpcTicks();
    PC_COMPAT_AUDIO_TRACE("chad.dll", "XDspSubmitCommand ordinal=5",
                          "stream=%p commandDesc=%p outCommandId=%p",
                          streamHandle, commandDesc, outCommandId);
    try {
        if (!outCommandId) return E_POINTER;
        if (outCommandId) {
            const UINT32 zero = 0u;
            if (!SafeCopyBytes(outCommandId, &zero, sizeof(zero))) {
                return E_POINTER;
            }
        }

        auto stream = Registry().FindStream(streamHandle);
        if (!stream) {
            return E_HANDLE;
        }

        XDspSubmitCommandDesc desc{};
        if (!commandDesc || !SafeCopyBytes(&desc, commandDesc, sizeof(desc))) {
            return E_INVALIDARG;
        }

        std::lock_guard<std::mutex> lock(stream->mutex);
        if (!stream->active) {
            return XDSP_E_NOT_ACTIVE;
        }

        const auto session = stream->session.lock();
        if (!session || !session->connected) {
            return E_HANDLE;
        }

        bool usedDsp = false;
        bool usedZeroFallback = false;
        bool truncated = false;
        bool fastSkipped = false;
        const bool hasMultiplier = (desc.blockBufferMultiplier != nullptr);
        if (!desc.inputBuffer || !desc.outputBuffer || (hasMultiplier && stream->processType != 2u)) return E_INVALIDARG;
        const UINT32 blkSamples = stream->blockSamples;
        const UINT32 blkChannels = stream->channels;
        if (desc.outputBuffer) {
            const std::size_t blockBytes = static_cast<std::size_t>(stream->blockSamples) * stream->channels * sizeof(float);
            const std::size_t targetBytes = session->ClampToMemory(
                desc.outputBuffer, std::min<std::size_t>(blockBytes, XDSP_MAX_OUTPUT_ZERO_BYTES));
            truncated = (targetBytes != blockBytes);
            if (targetBytes != blockBytes) return E_INVALIDARG;
            if (stream->dsp) {
                if (session->ClampToMemory(desc.inputBuffer, blockBytes) != blockBytes ||
                    (hasMultiplier && session->ClampToMemory(desc.blockBufferMultiplier, blockBytes) != blockBytes)) {
                    return E_INVALIDARG;
                }
                bool hasNonZero = false;
                if (envelope && stream->processType == 1u && !stream->dsp->envelopeGains.empty()) {
                    const size_t bytes = stream->dsp->envelopeGains.size() * sizeof(float);
                    const auto base = reinterpret_cast<uintptr_t>(session->memoryBuffer);
                    const auto ptr = reinterpret_cast<uintptr_t>(envelope);
                    if (!base || (ptr & 15u) || ptr < base || ptr - base > session->memoryBufferBytes ||
                        bytes > session->memoryBufferBytes - (ptr - base)) return E_INVALIDARG;
                }
                const HRESULT result = stream->dsp->Submit(desc, blockBytes, hasNonZero, fastSkipped,
                    stream->processType == 1u ? envelope : nullptr);
                if (FAILED(result)) {
                    return result;
                }
                usedDsp = true;
                if (const auto* sharedHost = session->sharedHost.load(std::memory_order_acquire)) {
                    if (sharedHost->ReportSubsystemActivity) {
                        sharedHost->ReportSubsystemActivity(
                            audio::PcCompatAudioSubsysChad,
                            stream->blockSamples,
                            hasNonZero ? stream->blockSamples : 0u,
                            session->activeStreamCountAtomic.load(std::memory_order_relaxed));
                    }
                    if (stream->processType == 1u && session->tapOffloadToMixBus && sharedHost->CreatePcmStream && sharedHost->PushPcmStreamFloat) {
                        if (stream->tapStream == audio::kInvalidPcmStreamHandle) {
                            stream->tapStream = sharedHost->CreatePcmStream(
                                audio::kDefaultSampleRate,
                                stream->channels,
                                static_cast<uint32_t>(audio::MixBusId::Xdsp),
                                48000u,
                                1.0f);
                        }
                        if (stream->tapStream != audio::kInvalidPcmStreamHandle) {
                            if (!stream->dsp->planar) {
                                (void)sharedHost->PushPcmStreamFloat(
                                    stream->tapStream, stream->dsp->output.data(), stream->blockSamples);
                            } else {
                                const std::size_t total = static_cast<std::size_t>(stream->blockSamples) * stream->channels;
                                stream->dsp->tapInterleaved.resize(total);
                                for (UINT32 n = 0u; n < stream->blockSamples; ++n) {
                                    for (UINT32 c = 0u; c < stream->channels; ++c) {
                                        stream->dsp->tapInterleaved[static_cast<std::size_t>(n) * stream->channels + c] =
                                            stream->dsp->output[static_cast<std::size_t>(c) * stream->blockSamples + n];
                                    }
                                }
                                (void)sharedHost->PushPcmStreamFloat(
                                    stream->tapStream, stream->dsp->tapInterleaved.data(), stream->blockSamples);
                            }
                        }
                    }
                }
            } else {
                if (!SafeZeroBytes(desc.outputBuffer, targetBytes)) {
                    return E_INVALIDARG;
                }
                usedZeroFallback = true;
            }
        }
        SubmitTelemetry().Record(usedDsp, usedZeroFallback, hasMultiplier, truncated, blkSamples, blkChannels, S_OK);

        UINT32 cmdId = stream->nextCommandId++;
        if (cmdId == 0u) {
            cmdId = stream->nextCommandId++;
        }

        stream->status.lastSubmittedCommandSequence = cmdId;
        stream->status.result = S_OK;
        std::atomic_thread_fence(std::memory_order_release);
        stream->status.lastProcessedCommandSequence = cmdId;

        if (outCommandId) {
            if (!SafeCopyBytes(outCommandId, &cmdId, sizeof(cmdId))) {
                return E_POINTER;
            }
        }
        SubmitPerfTracker().Record(pc_compat::audio_rt::QueryQpcTicks() - tStart, fastSkipped);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

HRESULT WINAPI XDspSubmitCommand(HANDLE streamHandle, const XDspSubmitCommandDesc* commandDesc,
                                UINT32* outCommandId)
{
    return XDspSubmitCommandWithEnvelope(streamHandle, commandDesc, nullptr, outCommandId);
}

HRESULT WINAPI XDspConnect(float* baseBuffer, UINT32 baseBufferLength,
                          UINT32 aggregateImpulseResponseInSeconds, HANDLE* outSessionHandle)
{
    // The no-limit SDK entry point uses the software backend's supported maximum.
    return XDspConnectWithMaximumStreamLimit(baseBuffer, baseBufferLength,
        aggregateImpulseResponseInSeconds, XDSP_MAX_STREAM_LIMIT, 2u, outSessionHandle);
}

} // extern "C"

static_assert(std::is_same_v<decltype(&XDspConnectWithMaximumStreamLimit),
                             PFN_XDspConnectWithMaximumStreamLimit>);
static_assert(std::is_same_v<decltype(&XDspDisconnect), PFN_XDspDisconnect>);
static_assert(std::is_same_v<decltype(&XDspActivate), PFN_XDspActivate>);
static_assert(std::is_same_v<decltype(&XDspDeactivate), PFN_XDspDeactivate>);
static_assert(std::is_same_v<decltype(&XDspSubmitCommand), PFN_XDspSubmitCommand>);
static_assert(sizeof(XDspActivateConfig) == 28u);
static_assert(offsetof(XDspActivateConfig, irDataPtr) == 0x14u);
static_assert(sizeof(XDspStreamStatus) == 16u);
static_assert(offsetof(XDspStreamStatus, lastSubmittedCommandSequence) == 0x00u);
static_assert(offsetof(XDspStreamStatus, lastProcessedCommandSequence) == 0x04u);
static_assert(offsetof(XDspStreamStatus, firstFailedCommandSequence) == 0x08u);
static_assert(offsetof(XDspStreamStatus, result) == 0x0Cu);
static_assert(sizeof(XDspSubmitCommandDesc) == 32u);
static_assert(offsetof(XDspSubmitCommandDesc, beginScale) == 0x00u);
static_assert(offsetof(XDspSubmitCommandDesc, endScale) == 0x04u);
static_assert(offsetof(XDspSubmitCommandDesc, inputBuffer) == 0x08u);
static_assert(offsetof(XDspSubmitCommandDesc, outputBuffer) == 0x10u);
static_assert(offsetof(XDspSubmitCommandDesc, blockBufferMultiplier) == 0x18u);

