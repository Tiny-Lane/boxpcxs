#pragma once
#include "pe_image.h"

namespace boxpcxs::host {

// Bind an EXE's slot-zero TLS ABI to the slot assigned by the Windows DLL
// loader. No other module's TLS array, index, or code is changed.
HRESULT BindExecutableTls(HMODULE module) noexcept;

// Deliver deferred process attach on the title thread, then publish the
// callback list to the host's native TLS notification callback.
HRESULT AttachExecutableTls(HMODULE module, const DeferredTls& deferred) noexcept;
}
