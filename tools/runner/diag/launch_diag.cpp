#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <sstream>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>
#include "runtime_telemetry_summary.h"
#include "common/page_audit_ring.h"

using Address = std::uintptr_t;
struct Module { std::wstring path; DWORD size; };
using Modules = std::map<Address, Module>;

template<class T>
bool read(HANDLE process, Address address, T& value) {
    return ReadProcessMemory(process, reinterpret_cast<const void*>(address),
                             &value, sizeof(value), nullptr) != FALSE;
}

Module module(HANDLE process, HANDLE file, Address base, const wchar_t* fallback) {
    Module result{fallback, 0};
    if (file && file != INVALID_HANDLE_VALUE) {
        const DWORD length = GetFinalPathNameByHandleW(file, nullptr, 0, 0);
        if (length) {
            std::wstring path(length, L'\0');
            const DWORD used = GetFinalPathNameByHandleW(file, path.data(), length, 0);
            if (used && used < length) { path.resize(used); result.path = path; }
        }
        CloseHandle(file);
    }
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (read(process, base, dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        dos.e_lfanew > 0 && dos.e_lfanew < 0x100000 &&
        read(process, base + static_cast<Address>(dos.e_lfanew), nt) &&
        nt.Signature == IMAGE_NT_SIGNATURE && nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        result.size = nt.OptionalHeader.SizeOfImage;
    return result;
}

std::wstring owner(const Modules& modules, Address address) {
    auto it = modules.upper_bound(address);
    if (it == modules.begin()) return L"<unknown>";
    --it;
    if (address - it->first >= it->second.size) return L"<unknown>";
    wchar_t offset[32]{};
    swprintf_s(offset, L"+0x%llX", static_cast<unsigned long long>(address - it->first));
    return std::filesystem::path(it->second.path).filename().wstring() + offset;
}

std::vector<wchar_t> environment(const std::wstring& dllDir, bool useDebugger, bool enableWin32DebugHeap) {
    auto original = GetEnvironmentStringsW();
    if (!original) return {};
    std::vector<std::wstring> entries;
    std::wstring path = L"PATH=" + dllDir + L";";
    for (auto entry = original; *entry; entry += wcslen(entry) + 1) {
        if (_wcsnicmp(entry, L"PATH=", 5) == 0) path += entry + 5;
        else if (!useDebugger || _wcsnicmp(entry, L"_NO_DEBUG_HEAP=", 15) != 0)
            entries.emplace_back(entry);
    }
    FreeEnvironmentStringsW(original);
    entries.push_back(path);
    // Set the child environment before the loader selects the process heap flags.
    if (useDebugger && !enableWin32DebugHeap) entries.emplace_back(L"_NO_DEBUG_HEAP=1");
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::vector<wchar_t> block;
    for (const auto& entry : entries) block.insert(block.end(), entry.c_str(), entry.c_str() + entry.size() + 1);
    block.push_back(L'\0');
    return block;
}

std::wstring decode(const char* data, int length, UINT page) {
    if (length == 0) return {};
    const int count = MultiByteToWideChar(page, 0, data, length, nullptr, 0);
    std::wstring result(static_cast<size_t>(count), L'\0');
    if (count) MultiByteToWideChar(page, 0, data, length, result.data(), count);
    return result;
}

bool readDebugString(HANDLE process, const OUTPUT_DEBUG_STRING_INFO& info, std::wstring& message, DWORD& error) {
    const size_t bytes = static_cast<size_t>(info.nDebugStringLength) * (info.fUnicode ? sizeof(wchar_t) : 1);
    std::vector<wchar_t> buffer((bytes + sizeof(wchar_t) - 1) / sizeof(wchar_t) + 1);
    if (bytes && !ReadProcessMemory(process, info.lpDebugStringData, buffer.data(), bytes, nullptr)) {
        error = GetLastError();
        return false;
    }
    message = info.fUnicode ? std::wstring(buffer.data()) :
        decode(reinterpret_cast<const char*>(buffer.data()),
               static_cast<int>(strlen(reinterpret_cast<const char*>(buffer.data()))), CP_ACP);
    return true;
}

void writeDebugString(std::wostream& log, bool readable, const std::wstring& message, DWORD error) {
    log << L"OUTPUT_DEBUG_STRING_EVENT ";
    if (!readable) {
        log << L"<unreadable> error=" << error << L'\n';
        return;
    }
    log << message << L'\n';
}

void backtrace(std::wostream& log, HANDLE process, HANDLE thread, CONTEXT context, const Modules& modules) {
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_NO_PROMPTS | SYMOPT_FAIL_CRITICAL_ERRORS);
    if (!SymInitializeW(process, L".", FALSE)) {
        log << L"backtrace unavailable error=0x" << GetLastError() << L'\n';
        return;
    }
    for (const auto& [base, loaded] : modules) {
        if (loaded.size && !loaded.path.empty() && loaded.path.front() != L'<') {
            SymLoadModuleExW(process, nullptr, loaded.path.c_str(), nullptr, base, loaded.size, nullptr, 0);
        }
    }
    STACKFRAME64 frame{};
    if (!context.Rip) {
        if (!read(process, context.Rsp, context.Rip)) {
            SymCleanup(process);
            return;
        }
        context.Rsp += sizeof(Address);
    }
    frame.AddrPC = {context.Rip, 0, AddrModeFlat};
    frame.AddrStack = {context.Rsp, 0, AddrModeFlat};
    frame.AddrFrame = {context.Rbp, 0, AddrModeFlat};
    const DWORD64 startPC = frame.AddrPC.Offset;
    const DWORD64 startStack = frame.AddrStack.Offset;
    unsigned logged = 0;
    for (unsigned index = 0; index < 24; ++index) {
        const DWORD64 currentPC = frame.AddrPC.Offset;
        const DWORD64 currentStack = frame.AddrStack.Offset;
        if (index != 1 || currentPC != startPC || currentStack != startStack) {
            log << L"backtrace[" << std::dec << logged++ << L"] 0x" << std::hex << currentPC
                << L' ' << owner(modules, currentPC) << L'\n';
        }
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &context, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
            !frame.AddrPC.Offset ||
            (index != 0 && frame.AddrPC.Offset == currentPC && frame.AddrStack.Offset == currentStack)) {
            break;
        }
    }
    SymCleanup(process);
}

// Optional live hang sampler; initialize symbols before suspending any thread.
// Every successful suspend is paired with a resume, including failed unwinds.
void sampleLiveThreads(std::wostream& log, HANDLE process, DWORD pid, ULONGLONG elapsed) {
    Modules modules;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32W mod{}; mod.dwSize = sizeof(mod);
    if (Module32FirstW(snap, &mod)) do {
        modules.emplace(reinterpret_cast<Address>(mod.modBaseAddr), Module{mod.szExePath, mod.modBaseSize});
    } while (Module32NextW(snap, &mod));
    CloseHandle(snap);
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_NO_PROMPTS | SYMOPT_FAIL_CRITICAL_ERRORS);
    if (!SymInitializeW(process, L".", FALSE)) return;
    for (const auto& [base, m] : modules) {
        SymLoadModuleExW(process, nullptr, m.path.c_str(), nullptr, base, m.size, nullptr, 0);
    }
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { SymCleanup(process); return; }
    log << L"LIVE_SAMPLE_BEGIN elapsed_ms=" << std::dec << elapsed << L'\n';
    THREADENTRY32 e{}; e.dwSize = sizeof(e);
    if (Thread32First(snap, &e)) do {
        if (e.th32OwnerProcessID != pid) continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                              FALSE, e.th32ThreadID);
        if (!t) continue;
        FILETIME created{}, exited{}, kernel{}, user{};
        GetThreadTimes(t, &created, &exited, &kernel, &user);
        auto ticks = [](FILETIME f) { return (uint64_t(f.dwHighDateTime) << 32u) | f.dwLowDateTime; };
        std::array<Address, 20> frames{};
        size_t count = 0;
        if (SuspendThread(t) != DWORD(-1)) {
            CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(t, &ctx)) {
                STACKFRAME64 f{};
                f.AddrPC = {ctx.Rip, 0, AddrModeFlat};
                f.AddrStack = {ctx.Rsp, 0, AddrModeFlat};
                f.AddrFrame = {ctx.Rbp, 0, AddrModeFlat};
                for (unsigned step = 0; f.AddrPC.Offset && count < frames.size() && step <= frames.size(); ++step) {
                    const auto pc = f.AddrPC.Offset, sp = f.AddrStack.Offset;
                    if (count == 0 || frames[count - 1] != pc) frames[count++] = pc;
                    if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, t, &f, &ctx, nullptr,
                                     SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
                        (step != 0 && pc == f.AddrPC.Offset && sp == f.AddrStack.Offset)) break;
                }
            }
            ResumeThread(t);
        }
        CloseHandle(t);
        log << L"LIVE_THREAD tid=" << std::dec << e.th32ThreadID
            << L" cpu100ns=" << ticks(kernel) + ticks(user) << L" frames=" << count << L'\n';
        for (size_t i = 0; i < count; ++i)
            log << L"  " << owner(modules, frames[i]) << L'\n';
    } while (Thread32Next(snap, &e));
    CloseHandle(snap);
    SymCleanup(process);
    log << L"LIVE_SAMPLE_END\n" << std::flush;
}

void logMemoryRegion(std::wostream& log, HANDLE process, const wchar_t* label, Address address) {
    MEMORY_BASIC_INFORMATION region{};
    log << L"FAULT_MEMORY " << label << L" address=0x" << std::hex << address;
    if (VirtualQueryEx(process, reinterpret_cast<const void*>(address), &region, sizeof(region))) {
        log << L" base=0x" << reinterpret_cast<Address>(region.BaseAddress)
            << L" allocation=0x" << reinterpret_cast<Address>(region.AllocationBase)
            << L" size=0x" << region.RegionSize << L" state=0x" << region.State
            << L" protect=0x" << region.Protect << L" allocationProtect=0x" << region.AllocationProtect
            << L" type=0x" << region.Type;
    } else {
        log << L" queryError=0x" << GetLastError();
    }
    log << L'\n';
}

template<std::size_t QwordCount>
void logHexQwords(std::wostream& log, HANDLE process, const Modules& modules,
                  const wchar_t* label, Address address) {
    if (address < 0x10000ull) return;
    log << L"FAULT_DUMP " << label << L" base=0x" << std::hex << address << L":";
    std::array<std::uint64_t, QwordCount> words{};
    const bool readable = read(process, address, words);
    for (std::size_t i = 0; i < words.size(); ++i) {
        auto& val = words[i];
        if (!readable && !read(process, address + i * sizeof(val), val)) {
            if (i == 0) {
                log << L" <unreadable>";
            } else {
                log << L" +0x" << (i * sizeof(val)) << L"=<unreadable>";
            }
            break;
        }
        log << L" +0x" << (i * sizeof(val)) << L"=0x" << val;
        const auto mod = owner(modules, val);
        if (mod != L"<unknown>") {
            log << L"(" << mod << L")";
        }
    }
    log << L'\n';
}

Address resolveRemoteExport(const Modules& modules, const wchar_t* dllName, const char* exportName) {
    for (const auto& [base, loaded] : modules) {
        const auto fileName = std::filesystem::path(loaded.path).filename().wstring();
        if (_wcsicmp(fileName.c_str(), dllName) != 0) continue;
        HMODULE localMod = LoadLibraryExW(loaded.path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        if (!localMod) return 0;
        const auto sym = reinterpret_cast<Address>(GetProcAddress(localMod, exportName));
        const auto localBase = reinterpret_cast<Address>(localMod);
        FreeLibrary(localMod);
        if (!sym || sym < localBase) return 0;
        return base + (sym - localBase);
    }
    return 0;
}

const wchar_t* xmemAuditOpName(std::uint32_t op) noexcept {
    switch (op) {
    case pc_compat::kXMemOpMapScatter:       return L"MapScatter";
    case pc_compat::kXMemOpUnmap:            return L"Unmap";
    case pc_compat::kXMemOpMapPhysical:      return L"MapPhysical";
    case pc_compat::kXMemOpCompatWritePhys:  return L"CompatWritePhys";
    case pc_compat::kXMemOpFreePhys:         return L"FreePhys";
    case pc_compat::kXMemOpDoubleAliasPoolA: return L"DoubleAliasPoolA";
    case pc_compat::kXMemOpOverwriteMappedPoolA: return L"OverwritePoolA";
    case pc_compat::kXMemOpBuddyFree:        return L"BuddyFree";
    default:                                 return L"Unknown";
    }
}

void logPageAuditForensics(std::wostream& log, HANDLE process, const CONTEXT& ctx,
                           const Modules& modules, const std::vector<Address>& extraAddrs) {
    std::vector<Address> targetPages;
    auto considerAddr = [&](Address a) {
        if (a < 0x100000000ull) return;
        const Address page = a & ~0xFFFFull;
        if (std::find(targetPages.begin(), targetPages.end(), page) != targetPages.end()) return;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQueryEx(process, reinterpret_cast<const void*>(page), &mbi, sizeof(mbi)) &&
            mbi.State == MEM_COMMIT && mbi.Type == MEM_MAPPED) {
            targetPages.push_back(page);
        }
    };
    for (Address a : extraAddrs) considerAddr(a);
    considerAddr(ctx.R11);
    considerAddr(ctx.Rcx);
    considerAddr(ctx.Rdx);
    considerAddr(ctx.Rax);
    considerAddr(ctx.Rbx);
    considerAddr(ctx.Rsi);
    considerAddr(ctx.Rdi);
    considerAddr(ctx.R15);
    if (targetPages.empty()) return;
    if (targetPages.size() > 6u) targetPages.resize(6u);

    const Address xmemRingAddr = resolveRemoteExport(modules, L"xmem.dll", "g_xmemPageAuditRing");
    const Address xcrdRingAddr = resolveRemoteExport(modules, L"XCRDAPI.dll", "g_xcrdapiAuditRing");

    struct XMemHeader {
        uint32_t magic, version, capacity, reserved;
        uint64_t writeSeq, doubleAliasPoolACount;
        uint64_t poolABase, poolASize, poolBBase, poolBSize;
        uint64_t linearBase, linearSize, linearFirstPfn, overwriteMappedPoolACount;
        uint64_t entriesAddress;
    } xmemHdr{};
    static_assert(sizeof(XMemHeader) == sizeof(pc_compat::XMemAuditRing));
    std::vector<pc_compat::XMemAuditEntry> xmemEntries;
    bool hasXmem = false;
    if (xmemRingAddr && read(process, xmemRingAddr, xmemHdr) &&
        xmemHdr.magic == pc_compat::kXMemAuditMagic &&
        xmemHdr.version == pc_compat::kPageAuditVersion &&
        xmemHdr.capacity == pc_compat::kXMemAuditCapacity &&
        xmemHdr.entriesAddress != 0ull) {
        xmemEntries.resize(xmemHdr.capacity);
        SIZE_T br = 0;
        if (ReadProcessMemory(process, reinterpret_cast<const void*>(xmemHdr.entriesAddress),
                              xmemEntries.data(), xmemEntries.size() * sizeof(pc_compat::XMemAuditEntry), &br)) {
            hasXmem = true;
        }
    }

    struct XcrdHeader {
        uint32_t magic, version, capacity, reserved;
        uint64_t writeSeq;
        uint64_t pad[3];
        uint64_t entriesAddress;
    } xcrdHdr{};
    static_assert(sizeof(XcrdHeader) == sizeof(pc_compat::XcrdapiAuditRing));
    std::vector<pc_compat::XcrdapiAuditEntry> xcrdEntries;
    bool hasXcrd = false;
    if (xcrdRingAddr && read(process, xcrdRingAddr, xcrdHdr) &&
        xcrdHdr.magic == pc_compat::kXcrdapiAuditMagic &&
        xcrdHdr.version == pc_compat::kPageAuditVersion &&
        xcrdHdr.capacity == pc_compat::kXcrdapiAuditCapacity &&
        xcrdHdr.entriesAddress != 0ull) {
        xcrdEntries.resize(xcrdHdr.capacity);
        SIZE_T br = 0;
        if (ReadProcessMemory(process, reinterpret_cast<const void*>(xcrdHdr.entriesAddress),
                              xcrdEntries.data(), xcrdEntries.size() * sizeof(pc_compat::XcrdapiAuditEntry), &br)) {
            hasXcrd = true;
        }
    }

    log << L"PAGE_AUDIT_SUMMARY xmemOk=" << (hasXmem ? 1 : 0)
        << L" xmemSeq=" << std::dec << xmemHdr.writeSeq
        << L" doubleAliasPoolA=" << xmemHdr.doubleAliasPoolACount
        << L" overwritePoolA=" << xmemHdr.overwriteMappedPoolACount
        << std::hex << L" poolA=0x" << xmemHdr.poolABase << L"+0x" << xmemHdr.poolASize
        << L" linear=0x" << xmemHdr.linearBase << L"+0x" << xmemHdr.linearSize
        << L" linearPfn0=0x" << xmemHdr.linearFirstPfn
        << L" xcrdOk=" << (hasXcrd ? 1 : 0)
        << L" xcrdSeq=" << std::dec << xcrdHdr.writeSeq << std::hex << L'\n';

    if (hasXmem && xmemHdr.doubleAliasPoolACount > 0) {
        const uint64_t total = xmemHdr.writeSeq;
        const uint64_t count = (std::min<uint64_t>)(total, xmemHdr.capacity);
        const uint64_t start = total - count;
        int dumped = 0;
        for (uint64_t i = start; i < total && dumped < 16; ++i) {
            const auto& e = xmemEntries[static_cast<size_t>(i & (xmemHdr.capacity - 1u))];
            if (e.op == pc_compat::kXMemOpDoubleAliasPoolA) {
                log << L"PAGE_AUDIT_DOUBLE_ALIAS seq=" << std::dec << e.seq
                    << std::hex << L" pfn=0x" << e.pfn << L" newVa=0x" << e.va
                    << L" existingVa=0x" << e.extra << L" tid=0x" << e.tid << L'\n';
                ++dumped;
            }
        }
    }
    if (hasXmem && xmemHdr.overwriteMappedPoolACount > 0) {
        const uint64_t total = xmemHdr.writeSeq;
        const uint64_t count = (std::min<uint64_t>)(total, xmemHdr.capacity);
        const uint64_t start = total - count;
        int dumped = 0;
        for (uint64_t i = start; i < total && dumped < 24; ++i) {
            const auto& e = xmemEntries[static_cast<size_t>(i & (xmemHdr.capacity - 1u))];
            if (e.op == pc_compat::kXMemOpOverwriteMappedPoolA) {
                log << L"PAGE_AUDIT_OVERWRITE_POOLA seq=" << std::dec << e.seq
                    << std::hex << L" va=0x" << e.va << L" newPfn=0x" << e.pfn
                    << L" oldPfn=0x" << e.extra << L" idx=" << std::dec << e.aux1
                    << L"/" << e.aux2 << std::hex << L" tid=0x" << e.tid << L'\n';
                ++dumped;
            }
        }
    }

    for (Address targetPage : targetPages) {
        std::array<uint8_t, 128> pageHead{};
        SIZE_T headRead = 0;
        const bool headOk = ReadProcessMemory(process, reinterpret_cast<const void*>(targetPage),
                                              pageHead.data(), pageHead.size(), &headRead) && headRead >= 16;
        log << L"PAGE_AUDIT_TARGET page=0x" << std::hex << targetPage;
        if (headOk) {
            log << L" head32=";
            for (size_t b = 0; b < 32; ++b) {
                wchar_t h[4]{};
                swprintf_s(h, L"%02x", static_cast<unsigned>(pageHead[b]));
                log << h;
            }
            log << L" ascii=\"";
            for (size_t b = 0; b < 128; ++b) {
                const uint8_t c = pageHead[b];
                log << static_cast<wchar_t>((c >= 32u && c < 127u && c != '"') ? c : '.');
            }
            log << L"\"";
        }
        log << L'\n';

        uint64_t lastPfn = 0;
        std::vector<uint64_t> seenPfns;
        if (hasXmem) {
            const uint64_t total = xmemHdr.writeSeq;
            const uint64_t count = (std::min<uint64_t>)(total, xmemHdr.capacity);
            const uint64_t start = total - count;
            for (uint64_t i = start; i < total; ++i) {
                const auto& e = xmemEntries[static_cast<size_t>(i & (xmemHdr.capacity - 1u))];
                if (e.va == targetPage && (e.op == pc_compat::kXMemOpMapScatter || e.op == pc_compat::kXMemOpMapPhysical)) {
                    lastPfn = e.pfn;
                    if (std::find(seenPfns.begin(), seenPfns.end(), e.pfn) == seenPfns.end()) {
                        seenPfns.push_back(e.pfn);
                    }
                }
            }
            std::vector<pc_compat::XMemAuditEntry> hits;
            for (uint64_t i = start; i < total; ++i) {
                const auto& e = xmemEntries[static_cast<size_t>(i & (xmemHdr.capacity - 1u))];
                bool vaMatch = (e.va == targetPage);
                if (!vaMatch && e.op == pc_compat::kXMemOpBuddyFree && e.va != 0) {
                    const uint32_t ord = e.aux1 & 0x1Fu;
                    if (ord < 20u) {
                        const uint64_t span = 0x10000ull << ord;
                        vaMatch = (targetPage >= e.va && targetPage - e.va < span);
                    }
                }
                bool pfnMatch = false;
                if (lastPfn != 0 && e.pfn != 0) {
                    if (e.op == pc_compat::kXMemOpCompatWritePhys) {
                        const uint64_t spanPages = (static_cast<uint64_t>(e.aux1) + e.aux2 + 0xFFFFull) >> 16u;
                        pfnMatch = (e.pfn <= lastPfn && lastPfn < e.pfn + spanPages * 0x10ull);
                    } else if (e.op == pc_compat::kXMemOpMapPhysical && e.aux1 > 1u) {
                        pfnMatch = (e.aux1 <= 64u && e.pfn <= lastPfn && lastPfn < e.pfn + static_cast<uint64_t>(e.aux1) * 0x10ull);
                    } else {
                        pfnMatch = (e.pfn == lastPfn);
                    }
                }
                if (vaMatch || pfnMatch) {
                    hits.push_back(e);
                }
            }
            log << L"PAGE_AUDIT_XMEM_INFO page=0x" << std::hex << targetPage
                << L" lastPfn=0x" << lastPfn << L" seenPfns=" << std::dec << seenPfns.size()
                << L" totalHits=" << hits.size() << std::hex << L'\n';
            const size_t from = (hits.size() > 40u) ? (hits.size() - 40u) : 0u;
            for (size_t idx = from; idx < hits.size(); ++idx) {
                const auto& e = hits[idx];
                log << L"PAGE_AUDIT_XMEM seq=" << std::dec << e.seq
                    << L" op=" << xmemAuditOpName(e.op)
                    << std::hex << L" va=0x" << e.va << L" pfn=0x" << e.pfn
                    << L" extra=0x" << e.extra << L" aux1=0x" << e.aux1 << L" aux2=0x" << e.aux2
                    << L" tid=0x" << e.tid << L'\n';
            }
            uint64_t overwriteSeq = 0;
            uint64_t overwrittenOldPfn = 0;
            for (const auto& e : hits) {
                if (e.op == pc_compat::kXMemOpOverwriteMappedPoolA && e.va == targetPage) {
                    overwriteSeq = e.seq;
                    overwrittenOldPfn = e.extra;
                }
            }
            if (overwriteSeq > 0) {
                const uint64_t winFrom = (overwriteSeq > 8u) ? (overwriteSeq - 8u) : 1u;
                const uint64_t winTo = (std::min<uint64_t>)(total, overwriteSeq + 10u);
                for (uint64_t s = winFrom; s <= winTo; ++s) {
                    if (s == 0 || s - 1 < start) continue;
                    const auto& e = xmemEntries[static_cast<size_t>((s - 1u) & (xmemHdr.capacity - 1u))];
                    log << L"PAGE_AUDIT_XMEM_WIN seq=" << std::dec << e.seq
                        << L" op=" << xmemAuditOpName(e.op)
                        << std::hex << L" va=0x" << e.va << L" pfn=0x" << e.pfn
                        << L" extra=0x" << e.extra << L" aux1=0x" << e.aux1 << L" aux2=0x" << e.aux2
                        << L" tid=0x" << e.tid << L'\n';
                }
                int oldPfnDumped = 0;
                for (uint64_t i = start; i < total && oldPfnDumped < 24; ++i) {
                    const auto& e = xmemEntries[static_cast<size_t>(i & (xmemHdr.capacity - 1u))];
                    if ((overwrittenOldPfn != 0 && e.pfn == overwrittenOldPfn) || e.va == targetPage + 0x10000ull) {
                        log << L"PAGE_AUDIT_XMEM_NEIGHBOR seq=" << std::dec << e.seq
                            << L" op=" << xmemAuditOpName(e.op)
                            << std::hex << L" va=0x" << e.va << L" pfn=0x" << e.pfn
                            << L" extra=0x" << e.extra << L" aux1=0x" << e.aux1 << L" aux2=0x" << e.aux2
                            << L" tid=0x" << e.tid << L'\n';
                        ++oldPfnDumped;
                    }
                }
            }
        }

        if (hasXcrd) {
            uint64_t linearVa = 0;
            if (lastPfn != 0 && xmemHdr.linearBase != 0 && lastPfn >= xmemHdr.linearFirstPfn) {
                const uint64_t off = (lastPfn - xmemHdr.linearFirstPfn) << 12u;
                if (off < xmemHdr.linearSize) {
                    linearVa = xmemHdr.linearBase + off;
                }
            }
            uint64_t targetFirst8 = 0;
            if (headOk) std::memcpy(&targetFirst8, pageHead.data(), sizeof(targetFirst8));

            const uint64_t total = xcrdHdr.writeSeq;
            const uint64_t count = (std::min<uint64_t>)(total, xcrdHdr.capacity);
            const uint64_t start = total - count;
            std::vector<std::pair<const wchar_t*, pc_compat::XcrdapiAuditEntry>> addrHits;
            std::vector<pc_compat::XcrdapiAuditEntry> headHits;
            for (uint64_t i = start; i < total; ++i) {
                const auto& e = xcrdEntries[static_cast<size_t>(i & (xcrdHdr.capacity - 1u))];
                const bool dstPhys = (e.flags & 1u) != 0u;
                const wchar_t* tag = nullptr;
                if (!dstPhys && e.dstSize > 0u) {
                    const uint64_t end = e.dstVa + e.dstSize;
                    if (e.dstVa < targetPage + 0x10000ull && end > targetPage) {
                        tag = L"VA_HIT";
                    } else if (linearVa != 0 && e.dstVa < linearVa + 0x10000ull && end > linearVa) {
                        tag = L"LINEAR_HIT";
                    }
                } else if (dstPhys && lastPfn != 0 && e.dstPfn0 != 0 && e.dstSize > 0u) {
                    const uint64_t spanPages = (static_cast<uint64_t>(e.dstPageOffset) + e.dstSize + 0xFFFFull) >> 16u;
                    if (e.dstPfn0 <= lastPfn && lastPfn < e.dstPfn0 + spanPages * 0x10ull) {
                        tag = L"PFN_HIT";
                    }
                }
                if (tag) {
                    addrHits.emplace_back(tag, e);
                } else if (headOk && targetFirst8 != 0ull && targetFirst8 != 0xFFFFFFFFFFFFFFFFull &&
                           std::memcmp(e.head16, pageHead.data(), 8) == 0) {
                    headHits.push_back(e);
                }
            }
            log << L"PAGE_AUDIT_XCRD_INFO page=0x" << std::hex << targetPage
                << L" linearVa=0x" << linearVa
                << L" addrHits=" << std::dec << addrHits.size()
                << L" headHits=" << headHits.size() << std::hex << L'\n';
            auto emitXcrd = [&](const wchar_t* tag, const pc_compat::XcrdapiAuditEntry& e) {
                log << L"PAGE_AUDIT_XCRDAPI tag=" << tag << L" seq=" << std::dec << e.seq
                    << L" file=" << decode(e.fileName, static_cast<int>(strnlen(e.fileName, sizeof(e.fileName))), CP_ACP)
                    << std::hex << L" foff=0x" << e.fileOffset
                    << L" dstVa=0x" << e.dstVa << L" dstPfn0=0x" << e.dstPfn0
                    << L" pgOff=0x" << e.dstPageOffset << L" dstSz=0x" << e.dstSize
                    << L" srcSz=0x" << e.srcSize << L" opt=0x" << e.options
                    << L" flg=0x" << e.flags << L" hr=0x" << e.hr << L" tid=0x" << e.tid
                    << L" head16=";
                for (size_t b = 0; b < 16; ++b) {
                    wchar_t h[4]{};
                    swprintf_s(h, L"%02x", static_cast<unsigned>(e.head16[b]));
                    log << h;
                }
                log << L'\n';
            };
            const size_t aFrom = (addrHits.size() > 24u) ? (addrHits.size() - 24u) : 0u;
            for (size_t idx = aFrom; idx < addrHits.size(); ++idx) {
                emitXcrd(addrHits[idx].first, addrHits[idx].second);
            }
            const size_t hFrom = (headHits.size() > 12u) ? (headHits.size() - 12u) : 0u;
            for (size_t idx = hFrom; idx < headHits.size(); ++idx) {
                emitXcrd(L"HEAD8_HIT", headHits[idx]);
            }
        }
    }
}

void exception(std::wostream& log, HANDLE process, DWORD tid,
               const EXCEPTION_DEBUG_INFO& info, const Modules& modules) {
    const auto& record = info.ExceptionRecord;
    const auto address = reinterpret_cast<Address>(record.ExceptionAddress);
    log << L"EXCEPTION_DEBUG_EVENT " << (info.dwFirstChance ? L"FirstChance" : L"SecondChance")
        << L" code=0x" << std::hex << record.ExceptionCode << L" address=0x" << address
        << L" owner=" << owner(modules, address) << L" ExceptionInformation=[";
    for (DWORD i = 0; i < (std::min)(record.NumberParameters, DWORD{EXCEPTION_MAXIMUM_PARAMETERS}); ++i)
        log << (i ? L", " : L"") << L"0x" << record.ExceptionInformation[i];
    log << L"]\n";
    const bool fatalAccessFault = !info.dwFirstChance && record.NumberParameters >= 2 &&
        (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         record.ExceptionCode == EXCEPTION_IN_PAGE_ERROR);
    if (fatalAccessFault) {
        logMemoryRegion(log, process, L"access", record.ExceptionInformation[1]);
    }
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    HANDLE thread = OpenThread(THREAD_GET_CONTEXT, FALSE, tid);
    const BOOL gotContext = thread && GetThreadContext(thread, &ctx);
    const DWORD contextError = gotContext ? 0 : GetLastError();
    if (!gotContext) {
        if (thread) CloseHandle(thread);
        log << L"context unavailable error=" << std::dec << contextError << L'\n';
        return;
    }
    log << L"RIP=0x" << ctx.Rip << L" RSP=0x" << ctx.Rsp << L" RBP=0x" << ctx.Rbp
        << L" RAX=0x" << ctx.Rax << L" RBX=0x" << ctx.Rbx << L" RCX=0x" << ctx.Rcx
        << L" RDX=0x" << ctx.Rdx << L" R8=0x" << ctx.R8 << L" R9=0x" << ctx.R9
        << L"\nRSI=0x" << ctx.Rsi << L" RDI=0x" << ctx.Rdi << L" R10=0x" << ctx.R10
        << L" R11=0x" << ctx.R11 << L" R12=0x" << ctx.R12 << L" R13=0x" << ctx.R13
        << L" R14=0x" << ctx.R14 << L" R15=0x" << ctx.R15 << L"\nRIP bytes:";
    // Fall back to individual values if the dump straddles a protected page.
    std::array<BYTE, 16> instruction{};
    const bool instructionReadable = read(process, ctx.Rip, instruction);
    for (std::size_t i = 0; i < instruction.size(); ++i) {
        auto& value = instruction[i];
        if (instructionReadable || read(process, ctx.Rip + i, value)) {
            wchar_t byte[4]{};
            swprintf_s(byte, L"%02X", static_cast<unsigned>(value));
            log << L' ' << byte;
        } else log << L" ??";
    }
    log << L'\n';
    std::array<Address, 8> stack{};
    const bool stackReadable = read(process, ctx.Rsp, stack);
    for (std::size_t i = 0; i < stack.size(); ++i) {
        auto& value = stack[i];
        log << L"stack+0x" << i * sizeof(value) << L' ';
        if (stackReadable || read(process, ctx.Rsp + i * sizeof(value), value))
            log << L"0x" << value << L' ' << owner(modules, value);
        else log << L"<unreadable>";
        log << L'\n';
    }
    if (fatalAccessFault) {
        if (ctx.Rax >= 0x10000ull) logMemoryRegion(log, process, L"RAX", ctx.Rax);
        if (ctx.Rbx >= 0x10000ull) logMemoryRegion(log, process, L"RBX", ctx.Rbx);
        if (ctx.Rcx >= 0x10000ull) logMemoryRegion(log, process, L"RCX", ctx.Rcx);
        logMemoryRegion(log, process, L"RDX", ctx.Rdx);
        logMemoryRegion(log, process, L"RDI", ctx.Rdi);
        if (ctx.R15 >= 0x10000ull) logMemoryRegion(log, process, L"R15", ctx.R15);
        logHexQwords<16>(log, process, modules, L"RCX[0..0x78]", ctx.Rcx);
        logHexQwords<16>(log, process, modules, L"RAX[0..0x78]", ctx.Rax);
        logHexQwords<8>(log, process, modules, L"RDI[0..0x38]", ctx.Rdi);
        logHexQwords<8>(log, process, modules, L"R15[0..0x38]", ctx.R15);
    }
    std::vector<Address> extraAuditAddrs;
    if (fatalAccessFault) {
        logPageAuditForensics(log, process, ctx, modules, extraAuditAddrs);
    }
    if (!info.dwFirstChance || (ctx.Rip && record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION)) {
        backtrace(log, process, thread, ctx, modules);
    }
    CloseHandle(thread);
}

constexpr std::array<BYTE, 3> kClzeroOpcode{0x0F, 0x01, 0xFC};

bool isClzeroAt(HANDLE process, Address fault) {
    std::array<BYTE, kClzeroOpcode.size()> bytes{};
    return read(process, fault, bytes) && bytes == kClzeroOpcode;
}

bool IsNotificationException(DWORD code) noexcept {
    switch (code) {
    case 0x406D1388u: // MSVC thread naming
    case 0x40080201u: // WinRT RoOriginateError
    case 0xE06D7363u: // MSVC C++ exception
    case 0xC0020050u: // RPC_NT_CALL_CANCELLED
    case RPC_S_CALL_CANCELLED:
        return true;
    default:
        return false;
    }
}

bool isCommittedWritableDataPage(const MEMORY_BASIC_INFORMATION& mbi) noexcept {
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & PAGE_GUARD) return false;
    const DWORD baseProtect = mbi.Protect & 0xFFu;
    return baseProtect == PAGE_READWRITE || baseProtect == PAGE_WRITECOPY;
}

void updateCmpFlags64(DWORD& eflags, std::uint64_t lhs, std::uint64_t rhs) noexcept {
    const std::uint64_t diff = lhs - rhs;
    constexpr DWORD kArithmeticMask = 0x08D5u;
    DWORD flags = eflags & ~kArithmeticMask;
    if (lhs < rhs) flags |= 0x0001u;
    unsigned lo = static_cast<unsigned>(diff & 0xFFu);
    lo ^= lo >> 4;
    lo ^= lo >> 2;
    lo ^= lo >> 1;
    if ((lo & 1u) == 0u) flags |= 0x0004u;
    if (((lhs ^ rhs ^ diff) & 0x10u) != 0u) flags |= 0x0010u;
    if (diff == 0u) flags |= 0x0040u;
    if ((diff >> 63) != 0u) flags |= 0x0080u;
    if ((((lhs ^ rhs) & (lhs ^ diff)) >> 63) != 0u) flags |= 0x0800u;
    eflags = flags;
}

bool matchClzeroLoopBound(const std::array<BYTE, 12>& code, const CONTEXT& ctx, std::uint64_t& bound) noexcept {
    if (code[0] != 0x0F || code[1] != 0x01 || code[2] != 0xFC) return false;
    if (code[3] != 0x48 || code[4] != 0x83 || code[5] != 0xC0 || code[6] != 0x40) return false;
    if (code[10] != 0x72 || code[11] != 0xF4) return false;
    if (code[7] == 0x4C && code[8] == 0x39) {
        if (code[9] == 0xD0) { bound = ctx.R10; return true; }
        if (code[9] == 0xC8) { bound = ctx.R9; return true; }
        if (code[9] == 0xC0) { bound = ctx.R8; return true; }
    } else if (code[7] == 0x48 && code[8] == 0x39 && code[9] == 0xD0) {
        bound = ctx.Rdx;
        return true;
    }
    return false;
}

struct ClzeroEmulationResult {
    bool handled{};
    bool batched{};
    std::uint64_t linesCleared{};
};

ClzeroEmulationResult emulateClzero(HANDLE process, DWORD tid, Address fault) {
    if (!isClzeroAt(process, fault)) return {};
    HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, tid);
    if (!thread) return {};
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    const auto emulate = [&]() -> ClzeroEmulationResult {
        if (!GetThreadContext(thread, &ctx) || ctx.Rip != fault) return {};

        std::array<BYTE, 12> loopCode{};
        std::uint64_t bound{};
        const std::uint64_t startRax = ctx.Rax;
        if (read(process, fault, loopCode) &&
            matchClzeroLoopBound(loopCode, ctx, bound) &&
            (startRax & 63ULL) == 0ULL &&
            startRax < bound) {
            const std::uint64_t diff = bound - startRax;
            const std::uint64_t totalLines = 1ULL + (diff - 1ULL) / 64ULL;
            if (totalLines <= (UINT64_MAX - startRax) / 64ULL) {
                const std::uint64_t targetEnd = startRax + totalLines * 64ULL;
                constexpr std::size_t kChunkBytes = 64u * 1024u;
                static const std::vector<BYTE> kZeroChunk(kChunkBytes, 0);
                std::uint64_t cur = startRax;
                while (cur < targetEnd) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (!VirtualQueryEx(process, reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) ||
                        !isCommittedWritableDataPage(mbi)) {
                        break;
                    }
                    const auto regionBase = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
                    if (mbi.RegionSize == 0 || regionBase > UINT64_MAX - mbi.RegionSize) break;
                    const std::uint64_t regionEnd = regionBase + mbi.RegionSize;
                    if (regionEnd <= cur) break;
                    const std::uint64_t writableEnd = (std::min)(targetEnd, regionEnd);
                    const std::uint64_t spanBytes = (writableEnd - cur) & ~63ULL;
                    if (spanBytes == 0ULL) break;
                    bool writeOk = true;
                    std::uint64_t offset = 0;
                    while (offset < spanBytes) {
                        const std::size_t toWrite = static_cast<std::size_t>(
                            (std::min)(static_cast<std::uint64_t>(kChunkBytes), spanBytes - offset));
                        SIZE_T written{};
                        if (!WriteProcessMemory(process, reinterpret_cast<void*>(cur + offset),
                                                kZeroChunk.data(), toWrite, &written) ||
                            written != toWrite) {
                            offset += static_cast<std::uint64_t>(written) & ~63ULL;
                            writeOk = false;
                            break;
                        }
                        offset += toWrite;
                    }
                    cur += offset;
                    if (!writeOk) break;
                }
                const std::uint64_t linesCleared = (cur - startRax) / 64ULL;
                if (linesCleared == 0ULL) return {};
                ctx.Rax = cur;
                ctx.Rip = (cur == targetEnd) ? (fault + loopCode.size()) : fault;
                updateCmpFlags64(ctx.EFlags, cur, bound);
                if (SetThreadContext(thread, &ctx) == FALSE) return {};
                return {true, true, linesCleared};
            }
        }

        constexpr std::array<BYTE, 64> zero{};
        const auto line = static_cast<Address>(ctx.Rax) & ~Address{zero.size() - 1};
        auto* destination = reinterpret_cast<void*>(line);
        MEMORY_BASIC_INFORMATION page{};
        if (!VirtualQueryEx(process, destination, &page, sizeof(page)) ||
            !isCommittedWritableDataPage(page)) return {};
        SIZE_T cleared{};
        if (!WriteProcessMemory(process, destination, zero.data(), zero.size(), &cleared) ||
            cleared != zero.size()) return {};
        ctx.Rip += kClzeroOpcode.size();
        if (SetThreadContext(thread, &ctx) == FALSE) return {};
        return {true, false, 1ULL};
    };
    const auto result = emulate();
    CloseHandle(thread);
    return result;
}

bool clzeroDebuggerOverrideRequested() {
    wchar_t value[4]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_CLZERO_DEBUGGER_OVERRIDE", value, static_cast<DWORD>(std::size(value)));
    return len == 1 && value[0] == L'1';
}

bool recordDistinctSite(std::vector<Address>& sites, Address fault) {
    if (std::find(sites.begin(), sites.end(), fault) != sites.end()) return false;
    if (sites.size() >= 16u) return false;
    sites.push_back(fault);
    return true;
}

void logSite(std::wostream& log, const Modules& modules, Address fault) {
    const auto site = owner(modules, fault);
    log << site;
    if (site == L"<unknown>") log << L" address=0x" << std::hex << fault;
}

struct WindowScan { DWORD pid; std::wostream& log; unsigned count{}; };
BOOL CALLBACK window(HWND handle, LPARAM param) {
    auto& scan = *reinterpret_cast<WindowScan*>(param);
    DWORD pid{};
    GetWindowThreadProcessId(handle, &pid);
    if (pid == scan.pid && IsWindowVisible(handle)) {
        wchar_t title[512]{}, type[256]{};
        GetWindowTextW(handle, title, static_cast<int>(std::size(title)));
        GetClassNameW(handle, type, static_cast<int>(std::size(type)));
        scan.log << L"WINDOW hwnd=0x" << std::hex << reinterpret_cast<Address>(handle)
                 << L" class=\"" << type << L"\" title=\"" << title << L"\"\n";
        ++scan.count;
    }
    return TRUE;
}

std::wstring readEnvVarW(const wchar_t* name) {
    if (!name || !*name) return {};
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring value(static_cast<size_t>(needed), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0 || written >= needed) return {};
    value.resize(static_cast<size_t>(written));
    return value;
}

void appendInProcessTelemetrySummary(std::wostream& log, const std::wstring& telemetryPath) {
    if (telemetryPath.empty()) return;
    HANDLE file = CreateFileW(telemetryPath.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        log << L"TELEMETRY_SUMMARY file=\"" << telemetryPath << L"\" status=missing error="
            << std::dec << GetLastError() << L'\n';
        return;
    }
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart <= 0) {
        CloseHandle(file);
        log << L"TELEMETRY_SUMMARY file=\"" << telemetryPath << L"\" status=empty bytes=0\n";
        return;
    }
    constexpr DWORD kMaxBytes = 64u * 1024u;
    const DWORD toRead = static_cast<DWORD>((std::min<LONGLONG>)(fileSize.QuadPart, kMaxBytes));
    std::string raw(static_cast<size_t>(toRead), '\0');
    DWORD bytesRead{};
    const BOOL readOk = ReadFile(file, raw.data(), toRead, &bytesRead, nullptr);
    CloseHandle(file);
    if (!readOk) {
        log << L"TELEMETRY_SUMMARY file=\"" << telemetryPath << L"\" status=read_failed error="
            << std::dec << GetLastError() << L'\n';
        return;
    }
    raw.resize(static_cast<size_t>(bytesRead));
    std::wstring text = decode(raw.data(), static_cast<int>(raw.size()), CP_UTF8);
    log << L"TELEMETRY_SUMMARY file=\"" << telemetryPath << L"\" status=ok bytes="
        << std::dec << bytesRead << L" truncated=" << (fileSize.QuadPart > kMaxBytes ? L"yes" : L"no") << L'\n';
    runtime_telemetry::WriteFileGraphicsSummary(log, text);
    log << L"[IN_PROCESS_TELEMETRY_BEGIN]\n";
    log << text;
    if (!text.empty() && text.back() != L'\n') {
        log << L'\n';
    }
    log << L"[IN_PROCESS_TELEMETRY_END]\n";
}

struct SessionStop {
    HANDLE event{};
    ULONGLONG deadline{};

    ~SessionStop() { if (event) CloseHandle(event); }

    bool Pending() const {
        return event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
    }

    // Leave the debugger's event pump running while the title handles WM_CLOSE.
    // The existing process handle remains the authority for waiting/termination.
    bool GraceExpired(DWORD processId, std::wostream& log) {
        if (!deadline) {
            if (!Pending()) return false;
            // A title can still be processing a long render frame when the
            // close request arrives. Keep pumping debug events during teardown.
            constexpr ULONGLONG kWindowCloseGraceMs = 15000;
            deadline = GetTickCount64() + kWindowCloseGraceMs;
            log << L"PROCESS_STOP_REQUESTED\n";
            struct CloseWindows {
                DWORD owner;
                unsigned posted{};
                unsigned failed{};
            } request{processId};
            EnumWindows([](HWND hwnd, LPARAM owner) -> BOOL {
                auto& request = *reinterpret_cast<CloseWindows*>(owner);
                DWORD pid{};
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid == request.owner && IsWindowVisible(hwnd)) {
                    if (PostMessageW(hwnd, WM_CLOSE, 0, 0)) {
                        ++request.posted;
                    } else {
                        ++request.failed;
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&request));
            log << L"PROCESS_CLOSE_POST posted=" << std::dec << request.posted
                << L" failed=" << request.failed << L" grace_ms=" << kWindowCloseGraceMs << L'\n';
        }
        return GetTickCount64() >= deadline;
    }
};

bool WaitForDebuggeeExit(const PROCESS_INFORMATION& process, bool exitAcknowledged, std::wostream& log) {
    // TerminateProcess returns before kernel and driver teardown. The exit debug
    // event must be continued, and the process handle must signal before the
    // caller can restore the staged executable and DLLs.
    constexpr DWORD kExitWaitMs = 30000;
    const ULONGLONG started = GetTickCount64();
    while (true) {
        const ULONGLONG elapsed = GetTickCount64() - started;
        const DWORD remaining = elapsed < kExitWaitMs ? static_cast<DWORD>(kExitWaitMs - elapsed) : 0;
        const DWORD wait = WaitForSingleObject(process.hProcess, exitAcknowledged ? remaining : 0);
        if (wait == WAIT_OBJECT_0) return true;
        if (wait == WAIT_FAILED) {
            log << L"DEBUG_EXIT_WAIT_FAILED error=" << std::dec << GetLastError() << L'\n';
            return false;
        }
        if (!remaining || exitAcknowledged) {
            log << L"DEBUG_EXIT_WAIT_TIMEOUT elapsed_ms=" << std::dec << GetTickCount64() - started << L'\n';
            return false;
        }

        DEBUG_EVENT event{};
        if (!WaitForDebugEvent(&event, (std::min)(100u, static_cast<unsigned>(remaining)))) {
            const DWORD error = GetLastError();
            if (error == ERROR_SEM_TIMEOUT) continue;
            log << L"DEBUG_EXIT_EVENT_WAIT_FAILED error=" << std::dec << error << L'\n';
            return false;
        }
        if (event.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && event.u.LoadDll.hFile)
            CloseHandle(event.u.LoadDll.hFile);
        if (event.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT && event.u.CreateProcessInfo.hFile)
            CloseHandle(event.u.CreateProcessInfo.hFile);
        if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
            log << L"EXIT_PROCESS_DEBUG_EVENT code=0x" << std::hex << event.u.ExitProcess.dwExitCode
                << std::dec << L" (" << event.u.ExitProcess.dwExitCode << L")\n";
        }
        if (!ContinueDebugEvent(event.dwProcessId, event.dwThreadId, DBG_CONTINUE)) {
            log << L"DEBUG_EXIT_EVENT_CONTINUE_FAILED error=" << std::dec << GetLastError() << L'\n';
            return false;
        }
        exitAcknowledged = event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT && event.dwProcessId == process.dwProcessId;
    }
}

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    bool noDebugger = false;
    bool enableWin32DebugHeap = false;
    const wchar_t* hostedOriginal = nullptr;
    const wchar_t* hostedPrepared = nullptr;
    const wchar_t* stopEventName = nullptr;
    std::vector<const wchar_t*> positional;
    positional.reserve(static_cast<size_t>(argc));
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--no-debugger") == 0) {
            noDebugger = true;
        } else if (wcscmp(argv[i], L"--enable-win32-debug-heap") == 0) {
            enableWin32DebugHeap = true;
        } else if (wcscmp(argv[i], L"--hosted-image") == 0) {
            if (hostedOriginal || i + 2 >= argc) return 2;
            hostedOriginal = argv[++i];
            hostedPrepared = argv[++i];
        } else if (wcscmp(argv[i], L"--hosted-exe") == 0) {
            if (hostedOriginal || i + 1 >= argc) return 2;
            hostedOriginal = argv[++i];
        } else if (wcscmp(argv[i], L"--stop-event") == 0) {
            if (stopEventName || i + 1 >= argc) return 2;
            stopEventName = argv[++i];
        } else {
            positional.push_back(argv[i]);
        }
    }
    if (positional.size() != 5u) {
        std::wcerr << L"Usage: launch_diag [--no-debugger] [--enable-win32-debug-heap] [--hosted-exe <original> | --hosted-image <original> <prepared>] [--stop-event <name>] <target_exe> <dll_dir> <workdir> <timeout_ms (0 for none)> <log_file>\n";
        return 2;
    }
    const wchar_t* targetExe = positional[0];
    const wchar_t* dllDir = positional[1];
    const wchar_t* workdir = positional[2];
    const wchar_t* timeoutArg = positional[3];
    const wchar_t* logFile = positional[4];

    wchar_t* end{};
    const auto timeout = wcstoull(timeoutArg, &end, 10);
    if (!*timeoutArg || *end || timeout > MAXDWORD) return 2;
    SessionStop stop;
    if (stopEventName) {
        stop.event = OpenEventW(SYNCHRONIZE, FALSE, stopEventName);
        if (!stop.event) {
            std::wcerr << L"Cannot open session stop event, Win32 error " << GetLastError() << L'\n';
            return 2;
        }
    }
    const bool clzeroDebuggerOverride = clzeroDebuggerOverrideRequested();
    const std::wstring telemetryFile = readEnvVarW(L"PC_COMPAT_TELEMETRY_FILE");
    HANDLE output = CreateFileW(logFile, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) {
        std::wcerr << L"Cannot open report, Win32 error " << GetLastError() << L'\n';
        return 2;
    }
    std::wostringstream log;
    runtime_telemetry::Tracker telemetry;
    auto finish = [&](const wchar_t* summary, int result) {
        log << L"SUMMARY " << summary << L'\n';
        const auto report = log.str();
        const int size = WideCharToMultiByte(CP_UTF8, 0, report.data(), static_cast<int>(report.size()),
                                             nullptr, 0, nullptr, nullptr);
        std::string utf8(static_cast<size_t>(size), '\0');
        if (size) WideCharToMultiByte(CP_UTF8, 0, report.data(), static_cast<int>(report.size()),
                                      utf8.data(), size, nullptr, nullptr);
        DWORD written{};
        const BOOL ok = WriteFile(output, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        CloseHandle(output);
        std::wcout << summary << L'\n';
        return ok && written == utf8.size() ? result : 2;
    };

    std::error_code error;
    std::filesystem::create_directories(workdir, error);
    if (error) { log << L"workdir creation error=" << error.value() << L'\n'; return finish(L"Workdir setup failed", 2); }
    auto env = environment(dllDir, !noDebugger, enableWin32DebugHeap);
    if (env.empty()) { log << L"environment error=" << GetLastError() << L'\n'; return finish(L"Environment setup failed", 2); }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION process{};
    log << L"TARGET " << targetExe << L"\nDLL_DIR " << dllDir << L"\nWORKDIR " << workdir
        << L"\nWINDOW_MODE normal\n";
    if (noDebugger) {
        log << L"DEBUGGER_MODE no-debugger\n";
    } else {
        log << L"WIN32_DEBUG_HEAP " << (enableWin32DebugHeap ? L"enabled" : L"disabled (_NO_DEBUG_HEAP=1)") << L'\n';
    }
    if (!telemetryFile.empty()) {
        log << L"TELEMETRY_FILE " << telemetryFile << L'\n';
    }
    const DWORD creationFlags = (noDebugger ? 0u : DEBUG_ONLY_THIS_PROCESS) | CREATE_UNICODE_ENVIRONMENT;
    // Monitor the execution host directly in both image preparation modes.
    std::wstring command;
    if (hostedOriginal) {
        auto quotePath = [](std::wstring value) {
            const auto last = value.find_last_not_of(L'\\');
            const auto trailing = last == std::wstring::npos ? value.size() : value.size() - last - 1;
            return L"\"" + value + std::wstring(trailing, L'\\') + L"\"";
        };
        command = quotePath(targetExe) + L" run-prepared-exe ";
        if (hostedPrepared) {
            command += quotePath(hostedOriginal) + L" " + quotePath(hostedPrepared);
            log << L"PREPARED_IMAGE " << hostedPrepared << L'\n';
        } else {
            command += L"--reuse " + quotePath(hostedOriginal);
        }
        log << L"HOSTED_TITLE " << hostedOriginal << L'\n';
    }
    if (stop.Pending()) return finish(L"Stopped before title launch", 130);
    if (!CreateProcessW(targetExe, command.empty() ? nullptr : command.data(), nullptr, nullptr, FALSE,
                        creationFlags,
                        env.data(), workdir, &startup, &process)) {
        const DWORD code = GetLastError();
        wchar_t message[512]{};
        FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                       message, static_cast<DWORD>(std::size(message)), nullptr);
        log << L"CreateProcessW failed error=0x" << std::hex << code << std::dec << L" (" << code << L") " << message << L'\n';
        return finish(noDebugger ? L"CreateProcessW failed (no-debugger)"
                                 : L"CreateProcessW failed before any debug events", 1);
    }
    CloseHandle(process.hThread);

    if (noDebugger) {
        log << L"PROCESS_STARTED pid=" << std::dec << process.dwProcessId << L'\n';
        bool exited = false, timedOut = false, waitError = false, forceStop = false;
        const auto started = GetTickCount64();
        wchar_t sampleEnv[16]{};
        const DWORD sampleLen = GetEnvironmentVariableW(L"PC_COMPAT_LIVE_STACK_SAMPLE", sampleEnv, 16);
        const bool sampleEnabled = sampleLen == 1u && sampleEnv[0] == L'1';
        ULONGLONG nextSample = 55000ull;
        while (!exited) {
            const ULONGLONG elapsed = GetTickCount64() - started;
            if (stop.GraceExpired(process.dwProcessId, log)) { forceStop = true; break; }
            if (sampleEnabled && !stop.deadline && elapsed >= nextSample && (!timeout || elapsed < timeout)) {
                sampleLiveThreads(log, process.hProcess, process.dwProcessId, elapsed);
                nextSample = GetTickCount64() - started + 5000ull;
            }
            if (timeout && !stop.deadline && elapsed >= timeout) { timedOut = true; break; }
            // An untimed, passive run can block on the process without polling.
            DWORD waitSlice = stop.event || sampleEnabled ? 100u : INFINITE;
            if (timeout && !stop.deadline) {
                waitSlice = static_cast<DWORD>((std::min<ULONGLONG>)(waitSlice, timeout - elapsed));
            }
            const DWORD waitRes = WaitForSingleObject(process.hProcess, waitSlice);
            if (waitRes == WAIT_OBJECT_0) {
                exited = true;
                break;
            }
            if (waitRes == WAIT_FAILED) {
                log << L"WaitForSingleObject failed error=" << std::dec << GetLastError() << L'\n';
                waitError = true;
                break;
            }
        }
        const ULONGLONG elapsedMs = GetTickCount64() - started;
        if (timedOut) {
            WindowScan scan{process.dwProcessId, log};
            log << L"[TIMEOUT]\n";
            if (!EnumWindows(window, reinterpret_cast<LPARAM>(&scan)))
                log << L"EnumWindows failed error=" << std::dec << GetLastError() << L'\n';
            log << L"visible_windows=" << std::dec << scan.count << L'\n';
        }
        if (forceStop) log << L"PROCESS_STOP_FORCED\n";
        if ((timedOut || waitError || forceStop) &&
            !TerminateProcess(process.hProcess, forceStop ? ERROR_CANCELLED : ERROR_TIMEOUT))
            log << L"TerminateProcess failed error=" << std::dec << GetLastError() << L'\n';
        // TerminateProcess returns before kernel and driver teardown. Wait for
        // the process handle with the same bound as the debugger branch so the
        // caller can safely restore the staged executable and DLLs.
        constexpr DWORD kStoppedWaitMs = 30000;
        const bool stopped = WaitForSingleObject(process.hProcess, kStoppedWaitMs) == WAIT_OBJECT_0;
        DWORD exitCode{};
        const bool hasExitCode = stopped && GetExitCodeProcess(process.hProcess, &exitCode);
        if (hasExitCode)
            log << L"PROCESS_EXIT code=0x" << std::hex << exitCode << std::dec << L" (" << exitCode << L")\n";
        CloseHandle(process.hProcess);
        appendInProcessTelemetrySummary(log, telemetryFile);
        log << std::dec << L"debugger_mode=no-debugger elapsed_ms=" << elapsedMs
            << L" process_stopped=" << (stopped ? L"yes" : L"no") << L'\n';
        const auto summary = std::wstring(stop.deadline ? L"Stopped" : timedOut ? L"Timed out" : waitError ? L"Wait API failed" : L"Child exited")
            + L" (no-debugger), elapsed " + std::to_wstring(elapsedMs)
            + L"ms, exit " + std::to_wstring(exitCode);
        return finish(summary.c_str(), !hasExitCode ? 1 : stop.deadline ? 130 : timedOut || waitError || exitCode != 0 ? 1 : 0);
    }

    Modules modules;
    bool loader = false, exited = false, fatal = false, timedOut = false, debugError = false, forceStop = false;
    std::uint64_t clzeroCount{};
    std::uint64_t clzeroLinesCleared{};
    std::uint64_t clzeroVehForwarded{};
    std::vector<Address> clzeroEmulatedLoggedSites;
    std::vector<Address> clzeroVehLoggedSites;
    unsigned firstChance{}, loads{};
    const auto started = GetTickCount64();
    while (!exited && !fatal) {
        if (stop.GraceExpired(process.dwProcessId, log)) { forceStop = true; break; }
        if (timeout && !stop.deadline && GetTickCount64() - started >= timeout) { timedOut = true; break; }
        DEBUG_EVENT event{};
        if (!WaitForDebugEvent(&event, 100)) {
            const DWORD code = GetLastError();
            if (code == ERROR_SEM_TIMEOUT) continue;
            log << L"WaitForDebugEvent failed error=" << std::dec << code << L'\n';
            debugError = true;
            break;
        }
        DWORD status = DBG_CONTINUE;
        DWORD fatalCode{};
        log << std::hex;
        switch (event.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT: {
            const auto& info = event.u.CreateProcessInfo;
            const auto base = reinterpret_cast<Address>(info.lpBaseOfImage);
            modules[base] = module(process.hProcess, info.hFile, base, targetExe);
            log << L"CREATE_PROCESS_DEBUG_EVENT pid=" << std::dec << event.dwProcessId << std::hex
                << L" base=0x" << base << L" entry=0x" << reinterpret_cast<Address>(info.lpStartAddress) << L'\n';
            break;
        }
        case LOAD_DLL_DEBUG_EVENT: {
            const auto& info = event.u.LoadDll;
            const auto base = reinterpret_cast<Address>(info.lpBaseOfDll);
            const auto& loaded = modules[base] = module(process.hProcess, info.hFile, base, L"<unresolved>");
            log << L"LOAD_DLL_DEBUG_EVENT base=0x" << base << L" SizeOfImage=0x" << loaded.size
                << L" path=" << loaded.path << L'\n';
            ++loads;
            break;
        }
        case UNLOAD_DLL_DEBUG_EVENT: {
            const auto base = reinterpret_cast<Address>(event.u.UnloadDll.lpBaseOfDll);
            const auto it = modules.find(base);
            log << L"UNLOAD_DLL_DEBUG_EVENT base=0x" << base;
            if (it != modules.end()) { log << L" path=" << it->second.path; modules.erase(it); }
            log << L'\n';
            break;
        }
        case OUTPUT_DEBUG_STRING_EVENT:
            {
                std::wstring message;
                DWORD readError{};
                const bool readable = readDebugString(process.hProcess, event.u.DebugString, message, readError);
                if (readable) telemetry.ObserveDebugString(message);
                log << L"tid=0x" << event.dwThreadId << L' ';
                writeDebugString(log, readable, message, readError);
            }
            break;
        case EXCEPTION_DEBUG_EVENT: {
            const auto& info = event.u.Exception;
            const auto& record = info.ExceptionRecord;
            // Leave notification and language exceptions to the child. A
            // second-chance event still takes the full crash reporting path.
            if (info.dwFirstChance && IsNotificationException(record.ExceptionCode)) {
                status = DBG_EXCEPTION_NOT_HANDLED;
                break;
            }
            const auto fault = reinterpret_cast<Address>(record.ExceptionAddress);
            if (info.dwFirstChance && record.ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION &&
                isClzeroAt(process.hProcess, fault)) {
                if (telemetry.Clzero().vehArmed && !clzeroDebuggerOverride) {
                    status = DBG_EXCEPTION_NOT_HANDLED;
                    ++clzeroVehForwarded;
                    telemetry.RecordRunnerClzeroVehForwarded();
                    if (recordDistinctSite(clzeroVehLoggedSites, fault)) {
                        log << L"CPU_COMPAT CLZERO_VEH_FORWARD ";
                        logSite(log, modules, fault);
                        log << L'\n';
                    }
                    break;
                }
                const auto clzeroResult = emulateClzero(process.hProcess, event.dwThreadId, fault);
                if (clzeroResult.handled) {
                    ++clzeroCount;
                    clzeroLinesCleared += clzeroResult.linesCleared;
                    telemetry.RecordRunnerClzeroEmulated(clzeroResult.linesCleared);
                    if (recordDistinctSite(clzeroEmulatedLoggedSites, fault)) {
                        log << L"CPU_COMPAT CLZERO ";
                        logSite(log, modules, fault);
                        log << L" mode=" << (clzeroResult.batched ? L"batch" : L"single")
                            << L" lines=" << std::dec << clzeroResult.linesCleared << std::hex << L'\n';
                    }
                    break;
                }
            }
            if (!loader && info.dwFirstChance && record.ExceptionCode == EXCEPTION_BREAKPOINT) {
                loader = true;
                const auto address = reinterpret_cast<Address>(record.ExceptionAddress);
                log << L"[LOADER_COMPLETE] address=0x" << address << L' ' << owner(modules, address) << L'\n';
                break;
            }
            status = DBG_EXCEPTION_NOT_HANDLED;
            if (!info.dwFirstChance || firstChance++ < 32) exception(log, process.hProcess, event.dwThreadId, info, modules);
            if (!info.dwFirstChance) {
                fatal = true;
                fatalCode = record.ExceptionCode;
                log << L"[FATAL_SECOND_CHANCE]\n";
                WindowScan scan{process.dwProcessId, log};
                if (!EnumWindows(window, reinterpret_cast<LPARAM>(&scan)))
                    log << L"EnumWindows failed error=" << std::dec << GetLastError() << L'\n';
                log << L"visible_windows=" << std::dec << scan.count << L'\n';
            }
            break;
        }
        case EXIT_PROCESS_DEBUG_EVENT:
            log << L"EXIT_PROCESS_DEBUG_EVENT code=0x" << event.u.ExitProcess.dwExitCode
                << std::dec << L" (" << event.u.ExitProcess.dwExitCode << L")\n";
            exited = true;
            break;
        }
        if (fatal && !TerminateProcess(process.hProcess, fatalCode))
            log << L"TerminateProcess failed error=" << std::dec << GetLastError() << L'\n';
        if (!ContinueDebugEvent(event.dwProcessId, event.dwThreadId, status)) {
            log << L"ContinueDebugEvent failed error=" << std::dec << GetLastError() << L'\n';
            exited = false;
            debugError = true;
            break;
        }
    }

    if (timedOut) {
        WindowScan scan{process.dwProcessId, log};
        log << L"[TIMEOUT]\n";
        if (!EnumWindows(window, reinterpret_cast<LPARAM>(&scan)))
            log << L"EnumWindows failed error=" << std::dec << GetLastError() << L'\n';
        log << L"visible_windows=" << std::dec << scan.count << L'\n';
    }
    if (forceStop) log << L"PROCESS_STOP_FORCED\n";
    if ((timedOut || debugError || forceStop) &&
        !TerminateProcess(process.hProcess, forceStop ? ERROR_CANCELLED : ERROR_TIMEOUT))
        log << L"TerminateProcess failed error=" << std::dec << GetLastError() << L'\n';
    const bool stopped = WaitForDebuggeeExit(process, exited, log);
    DWORD exitCode{};
    const bool hasExitCode = stopped && GetExitCodeProcess(process.hProcess, &exitCode);
    if (hasExitCode)
        log << L"PROCESS_EXIT code=0x" << std::hex << exitCode << std::dec << L" (" << exitCode << L")\n";
    CloseHandle(process.hProcess);
    telemetry.WriteSummary(log);
    appendInProcessTelemetrySummary(log, telemetryFile);
    log << std::dec << L"loader_breakpoint=" << (loader ? L"yes" : L"no") << L" dll_loads=" << loads
        << L" clzero_emulated=" << clzeroCount
        << L" clzero_lines_cleared=" << clzeroLinesCleared
        << L" clzero_veh_forwarded=" << clzeroVehForwarded
        << L" first_chance_suppressed=" << (firstChance > 32 ? firstChance - 32 : 0)
        << L" process_stopped=" << (stopped ? L"yes" : L"no") << L'\n';
    const auto summary = std::wstring(fatal ? L"Fatal second-chance exception" :
        stop.deadline ? L"Stopped" : timedOut ? L"Timed out" : debugError ? L"Debug API failed" : L"Child exited")
        + L", loader breakpoint " + (loader ? L"reached" : L"absent")
        + L", DLL loads " + std::to_wstring(loads) + L", exit " + std::to_wstring(exitCode);
    return finish(summary.c_str(), !hasExitCode || fatal || debugError ? 1 :
        stop.deadline ? 130 : timedOut || exitCode != 0 ? 1 : 0);
}
