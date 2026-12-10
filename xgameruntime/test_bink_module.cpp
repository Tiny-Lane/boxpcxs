#include <windows.h>

extern "C" __declspec(dllexport) DWORD_PTR WINAPI RequestFixtureAffinity(DWORD_PTR mask)
{
    // Keep the native affinity call in the fixture DLL's own import table.
    return SetThreadAffinityMask(GetCurrentThread(), mask);
}
