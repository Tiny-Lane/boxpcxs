#pragma once
#include "exe_loader.h"

namespace boxpcxs::host {
// Only bind the title's own identity imports. Host and Windows DLL calls
// must still see the real process, not a synthetic PEB or module list.
HRESULT BindTitleIdentityImports(TitleMapping& mapping, TitleArguments arguments) noexcept;
}
