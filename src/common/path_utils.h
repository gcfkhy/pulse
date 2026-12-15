// path_utils.h — Shared path helpers. Header-only on purpose: preview_host /
// shell_host / index host are separate exes and must not gain link dependencies.
#pragma once

#include "windows_path_prefix.h"

#include <cwctype>
#include <string>
#include <string_view>
#include <windows.h>
#include <shellapi.h>

namespace pulse::path {

inline bool Exists(std::wstring_view p) {
    const std::wstring path(p);
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool EqualInsensitive(std::wstring_view left, std::wstring_view right) {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

// One key for all spellings _wcsicmp calls equal (it lowers each character
// alike), so paths can go in hash sets.
inline std::wstring FoldedKey(std::wstring_view p) {
    std::wstring key(p);
    for (wchar_t& c : key) c = static_cast<wchar_t>(std::towlower(c));
    return key;
}

// Shell APIs (SHCreateItemFromParsingName, IFileOperation, SHGetFileInfo)
// reject \\?\ extended paths even for short paths, while the fs layer hands
// them out for long-path support. \\?\UNC\server\share -> \\server\share,
// \\?\C:\dir -> C:\dir.
inline std::wstring StripExtendedPathPrefix(std::wstring_view p) {
    switch (detail::ClassifyExtendedDosPrefix(p)) {
    case detail::ExtendedDosPrefix::Unc:
        return std::wstring(L"\\\\") + std::wstring(p.substr(8));
    case detail::ExtendedDosPrefix::Drive: p.remove_prefix(4); break;
    case detail::ExtendedDosPrefix::None: break;
    }
    return std::wstring(p);
}

// True when `candidate` is `root` or a descendant of `root`. Matching is
// case-insensitive, ignores a trailing separator and accepts either slash
// direction or a long-path / UNC prefix. The separator after `root` must end
// the name, so C:\Work does not catch C:\Work2.
inline bool IsSamePathOrUnder(std::wstring_view candidate, std::wstring_view root) {
    if (root.empty()) return false;
    std::wstring left = StripExtendedPathPrefix(candidate);
    std::wstring right = StripExtendedPathPrefix(root);
    for (wchar_t& c : left) if (c == L'/') c = L'\\';
    for (wchar_t& c : right) if (c == L'/') c = L'\\';
    while (left.size() > 1 && left.back() == L'\\') left.pop_back();
    while (right.size() > 1 && right.back() == L'\\') right.pop_back();
    if (right.empty()) return false;
    if (left.size() < right.size()) return false;
    if (CompareStringOrdinal(left.data(), static_cast<int>(right.size()),
                             right.data(), static_cast<int>(right.size()), TRUE) != CSTR_EQUAL)
        return false;
    return left.size() == right.size() || left[right.size()] == L'\\';
}

// Long paths get the \\?\ form so Win32 file APIs accept deep trees (>240 chars).
inline std::wstring ExtendForApi(std::wstring_view p) {
    if (p.size() < 240 || p.starts_with(L"\\\\?\\") || p.starts_with(L"\\??\\") || p.starts_with(L"\\\\.\\"))
        return std::wstring(p);
    if (p.starts_with(L"\\\\")) return std::wstring(L"\\\\?\\UNC\\") + std::wstring(p.substr(2));
    if (p.size() >= 3 && p[1] == L':' && p[2] == L'\\' &&
        ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')))
        return std::wstring(L"\\\\?\\") + std::wstring(p);
    return std::wstring(p);
}

} // namespace pulse::path
