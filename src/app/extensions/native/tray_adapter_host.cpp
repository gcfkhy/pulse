#include "tray_adapter_host.h"

namespace pulse::extensions::native {

// This build keeps the staging tray removed. The SDK tray interface stays in
// the ABI, but the host backend has no operations, so TrayAdapter answers every
// snapshot, collect, remove, clear, release and subscribe call with
// PULSE_ERROR_UNAVAILABLE.
TrayBackend MakeTrayBackend(HWND owner) {
    TrayBackend backend;
    backend.valid_owner = [owner] { return IsWindow(owner) != FALSE; };
    return backend;
}

TrayAdapter::TrayAdapter(HWND owner, std::function<bool()> alive,
                         std::shared_ptr<DiagnosticsSink> diagnostics,
                         std::function<void()> wake)
    : TrayAdapter(MakeTrayBackend(owner), std::move(alive), std::move(diagnostics), std::move(wake)) {}

} // namespace pulse::extensions::native
