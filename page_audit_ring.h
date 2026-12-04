#pragma once

#include <atomic>
#include <cstdint>

namespace pc_compat {

constexpr uint32_t kXMemAuditMagic    = 0x584D4155u; // 'XMAU'
constexpr uint32_t kXcrdapiAuditMagic = 0x58434155u; // 'XCAU'
constexpr uint32_t kPageAuditVersion  = 2u;

constexpr uint32_t kXMemAuditCapacity    = 131072u; // power of 2 (~6 MiB when enabled)
constexpr uint32_t kXcrdapiAuditCapacity = 65536u;  // power of 2 (~6.5 MiB when enabled)

enum XMemAuditOp : uint32_t {
    kXMemOpNone                 = 0u,
    kXMemOpMapScatter           = 1u,
    kXMemOpUnmap                = 2u,
    kXMemOpMapPhysical          = 3u,
    kXMemOpCompatWritePhys      = 4u,
    kXMemOpFreePhys             = 5u,
    kXMemOpDoubleAliasPoolA     = 6u,
    kXMemOpOverwriteMappedPoolA = 7u,
    kXMemOpBuddyFree            = 8u,
};

struct XMemAuditEntry {
    uint64_t seq;
    uint64_t va;
    uint64_t pfn;
    uint64_t extra;     // map: prevPfn/otherVa; write: first 8 bytes written
    uint32_t op;
    uint32_t tid;
    uint32_t aux1;      // pageCount or pageOffsetBytes
    uint32_t aux2;      // byteCount or flags
};

struct XMemAuditRing {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t reserved;
    std::atomic<uint64_t> writeSeq;
    std::atomic<uint64_t> doubleAliasPoolACount;
    uint64_t poolABase;
    uint64_t poolASize;
    uint64_t poolBBase;
    uint64_t poolBSize;
    uint64_t linearBase;
    uint64_t linearSize;
    uint64_t linearFirstPfn;
    std::atomic<uint64_t> overwriteMappedPoolACount;
    // v2: lazily allocated array of `capacity` XMemAuditEntry elements (0 when audit disabled).
    std::atomic<uint64_t> entriesAddress;
};

struct XcrdapiAuditEntry {
    uint64_t seq;
    uint64_t dstVa;
    uint64_t dstPfn0;
    uint64_t fileOffset;
    uint64_t options;
    uint32_t dstSize;
    uint32_t srcSize;
    uint32_t dstPageOffset;
    uint32_t hr;
    uint32_t tid;
    uint32_t flags;     // b0=dstPhys, b1=srcPhys, b2=isFile, b3=zlib, b4=bcpack, b5=cancelled
    uint8_t  head16[16];
    char     fileName[24];
};

struct XcrdapiAuditRing {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t reserved;
    std::atomic<uint64_t> writeSeq;
    uint64_t pad[3];
    // v2: lazily allocated array of `capacity` XcrdapiAuditEntry elements (0 when audit disabled).
    std::atomic<uint64_t> entriesAddress;
};

} // namespace pc_compat
