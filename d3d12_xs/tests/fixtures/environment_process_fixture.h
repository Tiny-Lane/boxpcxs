#pragma once

#include "device_fixture.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pc_compat::test_fixtures {

inline std::wstring MakeChildEnvironment(const wchar_t* name, const wchar_t* value)
{
    const std::unique_ptr<wchar_t, decltype(&::FreeEnvironmentStringsW)> inherited(
        ::GetEnvironmentStringsW(), &::FreeEnvironmentStringsW);
    if (!inherited) return {};
    const std::wstring prefix = std::wstring(name) + L'=';
    const std::wstring replacement = value ? prefix + value : std::wstring{};
    std::vector<std::wstring_view> entries;
    for (const wchar_t* entry = inherited.get(); *entry;) {
        const std::wstring_view item(entry);
        entry += item.size() + 1u;
        if (item.size() < prefix.size() ||
            ::CompareStringOrdinal(item.data(), static_cast<int>(prefix.size()),
                                   prefix.data(), static_cast<int>(prefix.size()), TRUE) != CSTR_EQUAL) {
            entries.push_back(item);
        }
    }
    if (value) entries.push_back(replacement);
    std::sort(entries.begin(), entries.end(), [](std::wstring_view a, std::wstring_view b) {
        return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                      b.data(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
    });
    std::wstring block;
    for (const auto item : entries) {
        block.append(item);
        block.push_back(L'\0');
    }
    if (block.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

// A null name inherits the environment unchanged for process-only isolation.
inline bool RunSelfWithEnvironment(const wchar_t* name, const wchar_t* value,
                                   std::wstring_view probe, DWORD timeoutMs)
{
    std::wstring exe(32768u, L'\0');
    const DWORD len = ::GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (len == 0u || len >= exe.size()) return false;
    exe.resize(len);
    auto environment = name ? MakeChildEnvironment(name, value) : std::wstring{};
    if (name && environment.empty()) return false;
    auto cmd = L"\"" + exe + L"\" ";
    cmd.append(probe);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION child{};
    std::fflush(nullptr);
    if (!::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, name ? environment.data() : nullptr, nullptr, &startup, &child)) {
        std::printf("FAIL: launching %ls, error=%lu\n", cmd.c_str(), ::GetLastError());
        return false;
    }
    const ScopedHandle process(child.hProcess);
    const ScopedHandle thread(child.hThread);
    const DWORD wait = ::WaitForSingleObject(process.Get(), timeoutMs);
    if (wait != WAIT_OBJECT_0) {
        ::TerminateProcess(process.Get(), 1u);
        static_cast<void>(::WaitForSingleObject(process.Get(), 5000u));
        std::printf("FAIL: child did not exit, wait=%lu\n", wait);
        return false;
    }
    DWORD code = 0u;
    if (!::GetExitCodeProcess(process.Get(), &code) || code != 0u) {
        std::printf("FAIL: child probe exit=%lu\n", code);
        return false;
    }
    return true;
}

} // namespace pc_compat::test_fixtures
