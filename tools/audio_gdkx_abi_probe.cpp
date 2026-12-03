// Compile against the installed Xbox GDKX headers, not the compatibility declarations.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mf_x/xdspaudio.h>
#include <mf_x/xapu.h>
#include <apu.h>
#include <bit>
#include <cstddef>
#include <cstdio>

static_assert(sizeof(void*) == 8);
static_assert(sizeof(XDspActivationParameters) == 28);
static_assert(offsetof(XDspActivationParameters, impulseResponse) == 20);
static_assert(sizeof(XDspStatus) == 16);
static_assert(offsetof(XDspStatus, result) == 12);
static_assert(sizeof(XDspCommand) == 32);
static_assert(offsetof(XDspCommand, blockBufferMultiplier) == 24);
static_assert(sizeof(XApuConnectInputParameters) == 24);
static_assert(sizeof(XApuConnectOutputParameters) == 16);
static_assert(sizeof(XApuCommandId) == 24);
static_assert(sizeof(XApuDecodeConvertActivateCommand) == 56);
static_assert(sizeof(XApuDecodeConvertCommand) == 64);
static_assert(offsetof(XApuDecodeConvertCommand, inputData) == 44);
static_assert(offsetof(XApuDecodeConvertCommand, outputData) == 56);
static_assert(sizeof(XApuResult) == 80);
static_assert(offsetof(XApuResult, errorCode) == 44);
static_assert(offsetof(XApuResult, outputData) == 56);
static_assert(sizeof(APU_ADDRESS) == 4);
static_assert(APU_ALLOC_CACHED == 1 && APU_ALLOC_NONCACHED == 2);
static_assert(static_cast<unsigned>(XDspProcessType::Convolution) == 1);
static_assert(static_cast<unsigned>(XDspActivationOptions::StereoImpulseResponse) == 8);
static_assert(static_cast<unsigned>(XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED) == 0x8AC810A6u);
static_assert(static_cast<unsigned>(APU_E_HEAP_ALREADY_ALLOCATED) == 0x8ACA0001u);

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); return 1; } } while (false)
template<class T> T load(HMODULE m, const char* name, WORD ordinal) {
    const FARPROC p = GetProcAddress(m, name);
    if (!p || p != GetProcAddress(m, MAKEINTRESOURCEA(ordinal))) return nullptr;
    return std::bit_cast<T>(p);
}

int wmain(int argc, wchar_t** argv) {
    CHECK(argc == 4);
    HMODULE chad = LoadLibraryW(argv[1]);
    CHECK(chad);
    auto connectDsp = load<decltype(&XDspConnectWithMaximumStreamLimit)>(chad, "XDspConnectWithMaximumStreamLimit", 2);
    auto activateDsp = load<decltype(&XDspActivate)>(chad, "XDspActivate", 1);
    auto deactivateDsp = load<decltype(&XDspDeactivate)>(chad, "XDspDeactivate", 3);
    auto disconnectDsp = load<decltype(&XDspDisconnect)>(chad, "XDspDisconnect", 4);
    auto submitDsp = load<decltype(&XDspSubmitCommand)>(chad, "XDspSubmitCommand", 5);
    auto connectDefault = load<decltype(&XDspConnect)>(chad, "XDspConnect", 6);
    auto submitEnvelope = load<decltype(&XDspSubmitCommandWithEnvelope)>(chad, "XDspSubmitCommandWithEnvelope", 7);
    CHECK(connectDsp && activateDsp && deactivateDsp && disconnectDsp && submitDsp && connectDefault && submitEnvelope);
    alignas(16) static float mem[16384]{};
    XDspClientHandle client{};
    CHECK(connectDsp(mem, sizeof(mem), 1u, 2u, 1u, &client) == S_OK);
    XDspActivationParameters config{XDspProcessType::Convolution, XDspActivationOptions::None, 1024u, 2u, 0u, nullptr};
    XDspStatus* status{};
    XDspStreamHandle stream{};
    CHECK(activateDsp(client, &config, &status, &stream) == E_INVALIDARG);
    config.channelCount = 1;
    CHECK(activateDsp(client, &config, &status, &stream) == S_OK);
    CHECK(status && status->lastProcessedCommandSequence == 0u);
    XDspCommand command{1.0f, 1.0f, mem, mem + 1024, nullptr};
    uint32_t sequence{};
    mem[0] = 0.5f;
    CHECK(submitDsp(stream, &command, &sequence) == S_OK);
    CHECK(sequence == 1u && status->lastProcessedCommandSequence == sequence);
    CHECK(mem[1024] == 0.5f);
    command.outputBlockBuffer = nullptr;
    CHECK(submitDsp(stream, &command, &sequence) == E_INVALIDARG);
    CHECK(status->lastProcessedCommandSequence == 1u);
    CHECK(disconnectDsp(client) == XDSP_E_NOT_ALL_HANDLES_DEACTIVATED);
    CHECK(deactivateDsp(stream) == S_OK);
    CHECK(disconnectDsp(client) == S_OK);
    CHECK(connectDefault(mem, sizeof(mem), 1u, &client) == S_OK);
    CHECK(activateDsp(client, &config, &status, &stream) == S_OK);
    command.outputBlockBuffer = mem + 1024;
    CHECK(submitEnvelope(stream, &command, nullptr, &sequence) == S_OK);
    CHECK(deactivateDsp(stream) == S_OK && disconnectDsp(client) == S_OK);
    FreeLibrary(chad);
    std::puts("PASS: GDKX XDSP layouts, named/ordinal exports and typed calls");

    HMODULE xapu = LoadLibraryW(argv[2]);
    CHECK(xapu);
    auto connectApu = load<decltype(&XApuConnect)>(xapu, "XApuConnect", 1);
    auto dequeue = load<decltype(&XApuDequeueResult)>(xapu, "XApuDequeueResult", 2);
    auto disconnectApu = load<decltype(&XApuDisconnect)>(xapu, "XApuDisconnect", 3);
    auto enqueue = load<decltype(&XApuEnqueueCommand)>(xapu, "XApuEnqueueCommand", 4);
    auto count = load<decltype(&XApuGetResultCount)>(xapu, "XApuGetResultCount", 5);
    auto utilization = load<decltype(&XApuGetUtilization)>(xapu, "XApuGetUtilization", 6);
    CHECK(connectApu && dequeue && disconnectApu && enqueue && count && utilization);
    XApuUtilization usage{};
    CHECK(utilization(static_cast<XApuProcessType>(1), 2u, &usage) == S_OK);
    CHECK(usage.availableStreamCount == usage.maximumStreamCount && usage.maximumStreamCount > 0u);
    XApuConnectInputParameters input{};
    input.processType = static_cast<XApuProcessType>(1);
    input.maxStreamCount = 2;
    input.maxQueuedCommandsPerStream = 2;
    input.baseDataLength = 0x10000;
    XApuConnectOutputParameters output{};
    XApuHandle handle{};
    CHECK(connectApu(&input, &output, &handle) == S_OK && handle);
    XApuResult result{};
    CHECK(count(handle, nullptr) == 0);
    CHECK(dequeue(handle, &result) == XAPU_E_PENDING_RESULTS);
    // Use the actual SDK command declaration, with sufficient readable storage
    // for the existing title-compatible descriptor prefetch.
    XApuDecodeConvertCommand storage{};
    auto& id = storage.id;
    id.type = XApuCommandType::Reset;
    id.streamIndex = 2u;
    CHECK(enqueue(handle, &id, nullptr) == XAPU_E_INVALID_STREAM_INDEX);
    id.streamIndex = 0u;
    id.sequence = 1u;
    CHECK(enqueue(handle, &id, nullptr) == S_OK);
    id.sequence = 2u;
    CHECK(enqueue(handle, &id, nullptr) == S_OK);
    CHECK(enqueue(handle, &id, nullptr) == XAPU_E_QUEUE_FULL);
    id.streamIndex = 1u;
    id.sequence = 3u;
    CHECK(enqueue(handle, &id, nullptr) == S_OK);
    uint32_t total{};
    CHECK(count(handle, &total) == 3u && total == 3u);
    for (uint32_t seq = 1u; seq <= 3u; ++seq) {
        CHECK(dequeue(handle, &result) == S_OK && result.id.sequence == seq);
    }
    CHECK(count(handle, &total) == 0u && total == 3u);
    CHECK(disconnectApu(handle) == S_OK);
    FreeLibrary(xapu);
    std::puts("PASS: GDKX XAPU layouts, named/ordinal exports and typed calls");

    HMODULE acp = LoadLibraryW(argv[3]);
    CHECK(acp);
    auto createHeap = load<decltype(&ApuCreateHeap)>(acp, "ApuCreateHeap", 5);
    auto alloc = load<decltype(&ApuAlloc)>(acp, "ApuAlloc", 4);
    auto freeAlloc = load<decltype(&ApuFree)>(acp, "ApuFree", 6);
    CHECK(createHeap && alloc && freeAlloc);
    auto heapState = std::bit_cast<decltype(&ApuHeapGetState)>(GetProcAddress(acp, "ApuHeapGetState"));
    CHECK(heapState);
    static_assert(sizeof(ApuHeapState) == 20u);
    ApuHeapState hs{};
    CHECK(heapState(&hs, APU_ALLOC_CACHED) == APU_E_HEAP_NOT_ALLOCATED);
    CHECK(createHeap(4u * 1024u * 1024u, 0u) == S_OK);
    CHECK(heapState(&hs, APU_ALLOC_CACHED) == S_OK && hs.bytesFree == 4u * 1024u * 1024u && hs.allocationCount == 0u);
    CHECK(createHeap(65536u, 0u) == APU_E_HEAP_ALREADY_ALLOCATED);
    void* ptr{};
    APU_ADDRESS address{};
    CHECK(alloc(&ptr, &address, 4096u, 0u, APU_ALLOC_CACHED) == E_INVALIDARG);
    CHECK(alloc(&ptr, &address, 4096u, 2u * 1024u * 1024u, APU_ALLOC_CACHED) == S_OK);
    CHECK((address & 0x1fffffu) == 0u && (reinterpret_cast<uintptr_t>(ptr) & 0x1fffffu) == 0u);
    auto map = load<decltype(&ApuMapVirtualAddress)>(acp, "ApuMapVirtualAddress", 9);
    CHECK(map && map(ptr) == address);
    CHECK(heapState(&hs, APU_ALLOC_CACHED) == S_OK && hs.bytesAllocated == 4096u && hs.allocationCount == 1u);
    CHECK(hs.bytesFree + hs.bytesAllocated == 4u * 1024u * 1024u);
    freeAlloc(ptr);
    CHECK(map(ptr) == 0u);
    CHECK(heapState(&hs, APU_ALLOC_CACHED) == S_OK && hs.bytesFree == hs.maximumBlockSizeAvailable && hs.allocationCount == 0u);
    FreeLibrary(acp);
    std::puts("PASS: GDKX APU constants, named/ordinal exports and typed calls");
    return 0;
}
