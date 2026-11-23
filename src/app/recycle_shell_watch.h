#pragma once
#include <windows.h>
#include <shlobj.h>
#include <atomic>

namespace pulse::app {
// Emptying the bin (from Explorer, the desktop icon or another app) does not
// report CREATE/DELETE/UPDATEDIR to a registration on the bin folder: the Shell
// raises SHCNE_UPDATEIMAGE (the bin icon flips full <-> empty) and
// SHCNE_EXTENDED_EVENT, and the same two are the only signal when an item is
// recycled from outside Pulse. Without them an external empty left the sidebar
// count stale until the window was shown again.
inline constexpr LONG kRecycleWatchEvents =
    SHCNE_CREATE | SHCNE_DELETE | SHCNE_MKDIR | SHCNE_RMDIR | SHCNE_RENAMEITEM |
    SHCNE_RENAMEFOLDER | SHCNE_UPDATEDIR | SHCNE_UPDATEITEM | SHCNE_UPDATEIMAGE | SHCNE_EXTENDED_EVENT;

// Registration is prepared on the I/O worker; cancellation does not join that worker.
class RecycleShellWatch {
public:
    const HWND owner;
    explicit RecycleShellWatch(HWND hwnd) : owner(hwnd) {}
    ~RecycleShellWatch() { Cancel(); }
    void Cancel() {
        cancelled_ = true;
        if (const ULONG id = registration_.exchange(0)) SHChangeNotifyDeregister(id);
    }
    bool Active() const { return registration_.load() != 0; }
    void Register(UINT message, PCIDLIST_ABSOLUTE root = nullptr) {
        if (cancelled_ || Active()) return;
        PIDLIST_ABSOLUTE recycle = nullptr;
        if (!root) {
            if (FAILED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &recycle))) return;
            root = recycle;
        }
        SHChangeNotifyEntry entry{root, TRUE};
        const ULONG id = SHChangeNotifyRegister(owner, SHCNRF_ShellLevel | SHCNRF_InterruptLevel | SHCNRF_NewDelivery,
            kRecycleWatchEvents, message, 1, &entry);
        if (recycle) CoTaskMemFree(recycle);
        registration_ = id;
        if (cancelled_) Cancel();
    }
private:
    std::atomic<ULONG> registration_{0};
    std::atomic<bool> cancelled_{false};
};
} // namespace pulse::app
