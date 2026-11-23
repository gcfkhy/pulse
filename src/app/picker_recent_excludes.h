// picker_recent_excludes.h — folders hidden from the sidebar "Recent" group of
// Pulse's open/save dialogs. Preferences store the list; the dialog snapshot is
// built from it in this process, so the shared-memory protocol stays unchanged.
#pragma once

#include "../common/path_utils.h"

#include <algorithm>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::app {

inline constexpr size_t kPickerRecentExcludeLimit = 64;
// Snapshot rows carry at most 1024 characters; longer preferences cannot match
// anything the dialog will show.
inline constexpr size_t kPickerRecentExcludeMaxPath = 1024;

// Trims, uses backslashes, strips a long-path / UNC prefix, collapses duplicated
// separators and drops a trailing separator (except on a drive root such as C:\).
// Returns an empty string for values that cannot be a folder.
inline std::wstring NormalizePickerRecentExclude(std::wstring_view value) {
    size_t begin = 0, end = value.size();
    while (begin < end && std::iswspace(value[begin])) ++begin;
    while (end > begin && std::iswspace(value[end - 1])) --end;
    if (begin == end) return {};
    std::wstring path(value.substr(begin, end - begin));
    for (wchar_t& c : path) if (c == L'/') c = L'\\';
    path = pulse::path::StripExtendedPathPrefix(path);

    // Keep the two leading separators of a UNC path; collapse repeats elsewhere.
    size_t start = path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\' ? 2 : 0;
    std::wstring collapsed;
    collapsed.reserve(path.size());
    collapsed.append(path, 0, start);
    for (size_t i = start; i < path.size(); ++i) {
        if (path[i] == L'\\' && !collapsed.empty() && collapsed.back() == L'\\') continue;
        collapsed.push_back(path[i]);
    }

    while (collapsed.size() > 1 && collapsed.back() == L'\\') {
        if (collapsed.size() == 3 && collapsed[1] == L':' && collapsed[2] == L'\\') break;
        collapsed.pop_back();
    }
    if (collapsed.empty() || collapsed == L"\\" || collapsed == L"\\\\") return {};
    return collapsed;
}

// Drops empty, overlong and case-insensitively duplicated entries, normalizes
// the rest and keeps at most kPickerRecentExcludeLimit of them.
inline std::vector<std::wstring> NormalizePickerRecentExcludes(
    const std::vector<std::wstring>& values) {
    std::vector<std::wstring> result;
    result.reserve((std::min)(values.size(), kPickerRecentExcludeLimit));
    for (const auto& value : values) {
        std::wstring path = NormalizePickerRecentExclude(value);
        if (path.empty() || path.size() > kPickerRecentExcludeMaxPath) continue;
        const std::wstring key = pulse::path::FoldedKey(path);
        bool duplicate = false;
        for (const auto& kept : result)
            if (pulse::path::FoldedKey(kept) == key) { duplicate = true; break; }
        if (duplicate) continue;
        result.push_back(std::move(path));
        if (result.size() == kPickerRecentExcludeLimit) break;
    }
    return result;
}

// Appends one normalized folder; false when it is empty, overlong or already
// excluded (case-insensitively). The list is capped at kPickerRecentExcludeLimit.
inline bool AddPickerRecentExclude(std::vector<std::wstring>& excludes,
                                   std::wstring_view value) {
    std::wstring path = NormalizePickerRecentExclude(value);
    if (path.empty() || path.size() > kPickerRecentExcludeMaxPath) return false;
    const std::wstring key = pulse::path::FoldedKey(path);
    for (const auto& kept : excludes)
        if (pulse::path::FoldedKey(kept) == key) return false;
    if (excludes.size() >= kPickerRecentExcludeLimit) return false;
    excludes.push_back(std::move(path));
    return true;
}

inline bool PickerRecentPathExcluded(std::wstring_view path,
                                     const std::vector<std::wstring>& excludes) {
    for (const auto& root : excludes)
        if (pulse::path::IsSamePathOrUnder(path, root)) return true;
    return false;
}

// Entries that are also open in a tab or pinned stay in the snapshot: the
// dialog shows those under "Open in Pulse" / Quick access, never as a recent
// row. Only plain recent folders are removed here.
inline bool KeepPickerRecentEntry(std::wstring_view path, bool open, bool pinned,
                                  const std::vector<std::wstring>& excludes) {
    return open || pinned || !PickerRecentPathExcluded(path, excludes);
}

} // namespace pulse::app
