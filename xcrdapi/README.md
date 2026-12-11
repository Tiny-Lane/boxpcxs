# PC-Compatible Xbox DirectStorage Runtime (`XCRDAPI.dll`)

Clean-room x64 Windows implementation of the publicly documented Microsoft GDK
Xbox Series X|S DirectStorage (`dstorage_xs.h`) COM runtime, exporting
`DStorageGetFactory` via `XCRDAPI.def`.

## Implemented Interfaces & Capabilities

- **`DStorageGetFactory(REFIID riid, void** ppv)`**: returns the static COM
  factory singleton supporting `IUnknown`, `IDStorageFactoryX`,
  `IDStorageFactoryX1`, and `IDStorageFactoryX2`.
- **`IDStorageFileX`**: wraps real Win32 `CreateFileW` (`GENERIC_READ`,
  `FILE_SHARE_READ`, `FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS`) with
  `Close()` and `GetHandle()`. Close drains active I/O
  before releasing the original and reopened handles. `PC_COMPAT_XCRDAPI_IO`
  selects the mode for each opened file. Archive identity and size are
  captured once when the read-only file is opened.
  - `handles` (default) caches up to 64 synchronous positioned handles per
    file, one for each I/O thread that claims a slot.
  - `overlapped` shares the original asynchronous handle and uses one event per thread.
    `one` is a compatibility spelling for this mode.
  - `direct` uses per-thread unbuffered handles with 4 KiB alignment and a
    64 KiB per-thread bounce buffer. Buffered reads cover unsupported volumes.
- **`IDStorageStatusArrayX`**: lock-free atomic completion array implementing
  `IsComplete(index)` and `GetHResult(index)` with `E_PENDING` while in flight.
- **`IDStorageQueueX` / `IDStorageQueueX1` / `IDStorageQueueX2`**:
  - Dedicated queue coordinator dispatches independent requests to a shared worker
    pool. Overlapping transfers and completion barriers preserve enqueue order.
    `PC_COMPAT_XCRDAPI_WORKERS` sets the helper count (1 to 32). The default is
    the logical CPU count clamped to 4 to 12 helpers. Contending work is
    scheduled by source bytes with LOW, NORMAL, HIGH and REALTIME weights of
    1, 10, 100 and 1000. Small mapped-memory waves still run on their coordinator.
    If queue creation cannot allocate storage or start its coordinator, it
    releases any acquired pool, cache session and error event before returning
    the failure HRESULT.
  - `SetStagingBufferSize()` caps the combined in-flight compressed input and
    chained intermediate staging across queues. The default is 32 MiB.
    Requests that need more staging than the configured cap return
    `E_DSTORAGE_STAGING_BUFFER_TOO_SMALL`.
  - Supports `EnqueueRequest`, `EnqueueStatus`, `EnqueueSignal(ID3D12Fence*)`,
    `EnqueueSetEvent(HANDLE)`, `Submit`, `CancelRequestsWithTag`, `Close`,
    `GetErrorEvent`, `RetrieveErrorRecord`, `Query`, and `Query1`. Cancelling a
    running request keeps its overlapping ranges ordered until the worker finishes.
  - Enforces queue capacity bounds (`128..8192`), half-capacity auto-submit
    (configurable via `DSTORAGE_QUEUE_OPTIONS::AutoSubmitDisabled`), and
    `DSTORAGE_PRIORITY_REALTIME` for memory-sourced queues.
- **Compression Pipeline (Hardware Order: RFC 1950 Zlib -> BCPack)**:
  1. **Uncompressed (`NONE`)**: positioned Win32 overlapped file reads and
     memory-to-memory copies.
     XMem reads and writes first resolve the whole requested range. Mixed
     direct and aliased mappings are transferred in proven subranges, with
     staging for file I/O and overlapping memory copies. Each successful
     virtual write publishes one logical notification to the push consumer.
     Pull publication starts only when a consumer requests a drain.
  2. **Zlib (`ZlibDecompress = 1`)**: real RFC 1950 decompression via the
     `third_party\libdeflate\lib\libdeflate.lib`, enforcing RFC 1950 header
     validation, full-stream Adler-32 verification, and exact `DestinationSize`
     matching with zero writes on error. Each worker reuses its libdeflate
     decompressor and bounded staging buffers. Pure Zlib requests with a
     virtual memory source decode from the mapped source into worker scratch.
     Final destination memory is written only after successful validation.
  3. **BCPack (`BcpackMode = BC1..BC7`)**: self-contained C++20 Scarlett
     BCPack decoder (`pc_compat` namespace in `scarlett_bcpack_decoder.{h,cpp}`,
     `scarlett_bcpack_avx2.cpp`, and `scarlett_bcpack_tables.h`) with
     BC1/BC3/BC4/BC5/BC6H/BC7 decode paths (bit-exact Gen9 SDK parity is not
     established for every codec; with
     `PC_COMPAT_XCRDAPI_BCPACK_DECODE=0` fallback switch) and safe neutral
     placeholder fallback on error or disabled decode when
     `PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK=1`. Mapped compressed memory
     sources feed the decoder directly when contiguous. Overlapping, split and
     physical-page destinations use output staging. `PC_COMPAT_XCRDAPI_BCPACK_SCALAR=1`
     forces scalar decoding for parity checks. The v3 disk cache identifies
     archives by volume serial, file ID, size, and modification time.
     Title launchers enable the persistent cache by supplying an absolute
     application-owned path in `PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR`. The cache
     is off when this path is absent or when `PC_COMPAT_XCRDAPI_BCPACK_CACHE=0`.
     `PC_COMPAT_XCRDAPI_BCPACK_CACHE_MAX_MB` sets the cap in MiB (default
     `4096` MiB). Cache hits validate the CRC in write-back worker scratch
     before publishing any bytes to the destination. SDK decode uses the
     same scratch so persistence never reads write-combined guest pages.
     Reads work without the SDK. To avoid persisting incorrect blocks, v3 writes require
     successful local SDK decoding. The writer deduplicates in-flight keys, with
     a limit of 64 payloads and 64 MiB across copies, queued items, and the
     current write. The last queue drains its requests before the writer
     flushes accepted items and closes the cache. On cache misses, the default
     policy uses the standalone decoder for every codec: it matched the SDK
     byte-for-byte on the full archived corpus (including BC6H/BC7) and
     measured faster in queue replay. Set
     `PC_COMPAT_XCRDAPI_BCPACK_SDK=1` to use the SDK for every codec,
     `=2` for the legacy automatic policy (SDK for BC6H/BC7, standalone
     decoder otherwise; retained for A/B replay and SDK cache population),
     or `=0` for explicit native-only decoding. The SDK backend is
     resolved via `GameDKXboxLatest`, never falls back to incorrect native
     blocks on SDK failure, and does not ship SDK binaries. Without the SDK,
     BC6H/BC7 cache misses report an error only in the `=1`/`=2` modes.
  - `PC_COMPAT_TRACE=1` includes per-I/O-mode read and fallback totals,
    per-codec decode and neutral totals, and peak compressed staging bytes
    when the last queue using the worker pool closes.

## Build & Verification

Run from `xcrdapi\`:

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
.\build\xcrdapi_test.exe
Get-Content .\build\xcrdapi_exports.txt
```

Use `-Lane _lane_L03_XCRDAPI` to build in `build\_lane_L03_XCRDAPI\`.
Use `-SkipTests` to compile only the DLL. Run `.\build\xcrdapi_test.exe` to
execute the XCRDAPI and BCPack error/placeholder regression suite. For actual
compressed-data differential checks, run `build\\xcrdapi_test.exe --sdk-bcpack`
against the locally installed Gen9 PC tools. Set
`PC_COMPAT_XCRDAPI_BCPACK_SCALAR=1` before a separate invocation to check the
scalar path. All 42 SDK-compressed generated cases pass in both scalar and
AVX2 paths, including all BC6H/BC7 modes and mixed-mode streams. The
5,705-request replay from 48 archives passed cache-disabled native storage
queue parity against independent SDK decoding (BC1 5107/5107, BC3 4/4,
BC5 122/122, BC6H 8/8, BC7 464/464). The archive corpus has no BC4 requests.
The default backend is now the standalone decoder for BC6H/BC7 as well,
backed by the byte-identical corpus parity and queue-replay measurements
above; `PC_COMPAT_XCRDAPI_BCPACK_SDK=1`/`2` remain available as the explicit
reference path. A successful native decode alone is not proof of parity.

Use `--verify-native-queue <manifest>` and `--verify-auto-queue <manifest>`
with the same archive replay and `PC_COMPAT_XCRDAPI_WORKERS` for a decoder
comparison. Both queue modes disable the BCPack disk cache and placeholders,
submit up to 32 independent requests from the same archive per wave, and
compare every result with the SDK. Reported `submit-to-event` P50/P95 cover
wave completion, with SDK oracle work outside the timed interval. Compare
separate runs at the same OS file-cache state.

To populate and verify a v3 cache offline from an exported request index
manifest without launching the application, use Python 3 and the built test
executable:

```powershell
python .\\rebuild_bcpack_cache.py --old-index "<manifest>\\index.bin" `
    --archive-root "<original-archives>" --cache-dir "<title-runner-cache>\\bcpack_v3" `
    --exclude "<project-directory>"
```

The tool validates manifest record CRCs and archive metadata, configures
`PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR` and
`PC_COMPAT_XCRDAPI_BCPACK_CACHE_MAX_MB` for the replay size, replays the
source requests through the SDK-backed storage queue, and then verifies
cache-only reads in a separate process without SDK access. Start with an
empty destination to force all requests to be decoded again. An existing v3
destination can be resumed. `--check-native` also compares standalone
decoding against the verified cache and exits nonzero on any mismatch.
`--check-native-queue` additionally disables cache and SDK use in the storage
queue, submits real file requests through the native decoder, and compares
queue output to independent SDK decoding of the same compressed payloads.
The source manifest and archives are not modified.

All build outputs and temporary files remain strictly inside `build\`. Third-party
decompression dependencies are self-contained under
`third_party\libdeflate\`.

## File Read Trace

Set `XCRDAPI_READ_TRACE` in the debugged process environment before it starts
to enable the `[xcrdapi-read]` debug strings. The variable is unset by default.
The selector takes a case-insensitive file basename and up to two hexadecimal
offsets. For example:

```powershell
$env:XCRDAPI_READ_TRACE = 'archive.bin@1000,2000'
```

Each offset selects a 16-byte window. A file request is traced if its source
range intersects either window. A basename alone traces all nonempty reads of
that file and samples the beginning of each uncompressed read. The `enabled`
record confirms the active selector, even when no request matches.

- Match lines by `q` and `id`. `off` and `src` describe the source range,
  `dst` and `len` describe the requested destination, and `qpc` gives the
  performance-counter timestamp.
- `read-begin` and `read-end` report the actual I/O address in `write`.
  In `read-end`, `done` counts bytes confirmed by the read loop and `hr`
  records its result. A compressed request reads into staging and reports
  its final destination separately in `copy-begin` and `copy-end`.
- A `sample` records the bytes observed in the intersection of a selected
  source window and an uncompressed read's confirmed output. Use its
  `addr` to compare against the resident range. `type` and `base` report
  the virtual mapping type and allocation base at that address. These values
  alone cannot establish whether two different virtual addresses share backing
  pages. The trace covers matching file requests processed by this queue.
