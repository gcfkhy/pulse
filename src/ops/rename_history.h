#pragma once
#include "../common/rename_identity_types.h"
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::ops {

inline bool UsableRenameId(const RenameIdentity& id) {
    return (id.source.high || id.source.low) && (id.parent.high || id.parent.low);
}

// Fixed-width hex avoids precision loss when a session passes through JSON.
inline void AppendRenameIds(std::wstring& out, const std::vector<RenameIdentity>& ids) {
    if (ids.empty()) return;
    out += L",\"rename_ids\":\"";
    for (const auto& id : ids) {
        for (const auto& part : {id.source, id.parent}) {
            wchar_t text[25];
            swprintf_s(text, L"%08lx%08lx%08lx", part.volume, part.high, part.low);
            out += text;
        }
    }
    out += L'"';
}

inline bool ParseRenameIds(std::wstring_view text, size_t count, std::vector<RenameIdentity>& ids) {
    if (!count || text.size() % 48 || text.size() / 48 != count) return false;
    ids.resize(count);
    for (auto& id : ids) {
        for (auto* part : {&id.source, &id.parent}) {
            for (DWORD* word : {&part->volume, &part->high, &part->low}) {
                *word = 0;
                for (wchar_t c : text.substr(0, 8)) {
                    const int digit = c >= L'0' && c <= L'9' ? c - L'0'
                        : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
                    if (digit < 0) return false;
                    *word = (*word << 4) | static_cast<DWORD>(digit);
                }
                text.remove_prefix(8);
            }
        }
        if (!UsableRenameId(id)) return false;
    }
    return true;
}

} // namespace pulse::ops
