#include "media_columns_ui.h"
#include "browser_media.h"
#include "media_folder.h"
#include "media_props.h"
#include "app_state.h"
#include "app_runtime.h"
#include "entry_group.h"
#include "folder_view_prefs.h"
#include "entry_sort.h"
#include "../common/localization.h"
#include "../common/string_ids.h"
#include "../common/text_format.h"
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <unordered_map>

namespace pulse::app {

namespace {

std::atomic<bool> g_enabled{true};
MediaViews g_views; // UI thread only

bool NeedsValues(const Tab& tab, const MediaColumnsState& state) {
    return state.kind != media::Kind::None && (g_views.Get(state.key, static_cast<int>(state.kind)).fields != 0 ||
        IsMediaGroup(GroupByFromInt(tab.EffectiveGroup())) || ui::IsMediaSortColumn(tab.sort_column));
}

using browser_media::Eligible;
using browser_media::Prefix;
using browser_media::Ticks;

std::shared_ptr<const MediaColumnsState> Build(const Tab& tab) {
    return browser_media::Build(&tab, tab.snapshot, tab.current_path, g_views,
        IsMediaGroup(GroupByFromInt(tab.EffectiveGroup())) || ui::IsMediaSortColumn(tab.sort_column));
}

bool MediaOrder(const Tab& tab) {
    return ui::IsMediaSortColumn(tab.sort_column) || IsMediaGroup(GroupByFromInt(tab.EffectiveGroup()));
}

bool CanReadMedia(const Tab& tab) {
    return g_enabled.load(std::memory_order_relaxed) && tab.snapshot && !tab.loading && !tab.content_results &&
           !tab.search_content_active && tab.snapshot_path == tab.current_path && Eligible(tab.current_path);
}

void EnsureMedia(const Tab& tab) {
    if (tab.media_snapshot != tab.snapshot || !tab.media_state ||
        tab.media_state->path != tab.current_path ||
        tab.media_state->profile_override != g_views.Override(tab.media_state->key) ||
        tab.media_state->reading != NeedsValues(tab, *tab.media_state)) {
        tab.media_snapshot = tab.snapshot;
        tab.media_state = Build(tab);
    }
}

void Decorate(const Tab& tab, ui::PaneViewModel& out) {
    const bool columns = tab.view_mode == ui::ViewMode::Details && !out.this_pc_columns &&
                         !out.is_search && !out.content_results && !out.column_strip.Active();
    // Sorting and grouping need the same asynchronous reads, even without visible columns.
    if ((columns || MediaOrder(tab)) && CanReadMedia(tab)) {
        EnsureMedia(tab);
    } else {
        media::Cancel(&tab);
        tab.media_snapshot.reset();
        tab.media_state.reset();
    }
    const std::shared_ptr<const MediaColumnsState>& state = tab.media_state;
    if (!state || state->kind == media::Kind::None) {
        if (ui::IsMediaSortColumn(out.sort_column)) out.sort_column = ui::SortColumn::Name;
        return;
    }
    if (!columns) return;
    browser_media::Decorate(out, state, g_views);
}

void SortKeys(const std::wstring& folder, const std::vector<fs::DirEntry>& entries, ui::SortColumn column,
              std::vector<MediaSortKey>& keys) {
    if (g_enabled.load(std::memory_order_relaxed)) browser_media::SortKeys(folder, entries, column, keys);
    else keys.clear();
}

// Group titles run as Explorer sorts names: case-insensitive, digits as numbers.
bool LabelLess(const std::wstring& a, const std::wstring& b) {
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS,
                           a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()),
                           nullptr, nullptr, 0) == CSTR_LESS_THAN;
}

// 拍摄月份 / 相机 / 专辑 / 艺术家 / 分辨率档 for the files of `folder` read so far.
std::shared_ptr<const MediaGroupMap> MediaGroups(const std::wstring& folder, GroupBy g) {
    struct Found {
        std::wstring name;
        uint64_t mtime = 0, size = 0;
        int value = 0;   // year * 12 + month - 1, media::Tier, or an index into texts
    };
    std::vector<Found> found;
    std::vector<std::wstring> texts;                   // distinct, as first spelt
    std::unordered_map<std::wstring, int> text_index;  // lower case -> texts
    media::ForEachInFolder(Prefix(folder), [&](std::wstring_view name, uint64_t mtime, uint64_t size,
                                               const media::Props& p) {
        int value = 0;
        if (g == GroupBy::MediaMonth) {
            if (!p.taken) return;
            const FILETIME utc{static_cast<DWORD>(p.taken & 0xFFFFFFFFu), static_cast<DWORD>(p.taken >> 32)};
            FILETIME local{};
            SYSTEMTIME st{};
            if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &st)) return;
            value = st.wYear * 12 + st.wMonth - 1;
        } else if (g == GroupBy::MediaTier) {
            const media::Tier tier = media::TierOf(p.width, p.height);
            if (tier == media::Tier::Unknown) return;
            value = static_cast<int>(tier);
        } else {
            const std::wstring& text = g == GroupBy::MediaCamera ? p.camera
                                     : g == GroupBy::MediaAlbum ? p.album : p.artist;
            if (text.empty()) return;
            std::wstring key = text;
            for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
            const auto [it, inserted] = text_index.try_emplace(std::move(key), static_cast<int>(texts.size()));
            if (inserted) texts.push_back(text);
            value = it->second;
        }
        found.push_back({std::wstring(name), mtime, size, value});
    });
    auto map = std::make_shared<MediaGroupMap>();
    std::vector<int> order;   // distinct values in group order
    for (const Found& f : found) order.push_back(f.value);
    std::sort(order.begin(), order.end());
    order.erase(std::unique(order.begin(), order.end()), order.end());
    if (g == GroupBy::MediaMonth) {
        std::reverse(order.begin(), order.end());   // newest first
    } else if (g != GroupBy::MediaTier) {
        std::sort(order.begin(), order.end(), [&](int a, int b) {
            return LabelLess(texts[static_cast<size_t>(a)], texts[static_cast<size_t>(b)]);
        });
    }
    std::unordered_map<int, int> rank_of;
    for (const int value : order) {
        rank_of.emplace(value, static_cast<int>(map->labels.size()));
        if (g == GroupBy::MediaMonth) {
            wchar_t buf[64]{};
            swprintf_s(buf, l10n::Get(l10n::StringId::GroupMediaMonth).c_str(), value / 12, value % 12 + 1);
            map->labels.emplace_back(buf);
        } else if (g == GroupBy::MediaTier) {
            static const wchar_t* const kTiers[] = {L"4K", L"1080p", L"720p"};
            map->labels.emplace_back(value >= 0 && value < 3 ? std::wstring(kTiers[value])
                                                             : l10n::Get(l10n::StringId::GroupNameOther));
        } else {
            map->labels.push_back(texts[static_cast<size_t>(value)]);
        }
    }
    map->by_name.reserve(found.size());
    for (Found& f : found)
        map->by_name.emplace(std::move(f.name), MediaGroupMap::Item{f.mtime, f.size, rank_of[f.value]});
    return map;
}

}  // namespace

void InstallMediaColumns() {
    SetMediaPaneDecorator(&Decorate);
    SetMediaSortKeySource(&SortKeys);
    SetMediaGroupSource(&MediaGroups);
}

void SetMediaColumnsEnabled(bool on, const MediaViews& views) {
    g_views = views;
    g_enabled.store(on, std::memory_order_relaxed);
}

bool SupportsMediaColumns(const Tab& tab) {
    return !tab.content_results && !tab.loading && tab.snapshot && Eligible(tab.current_path);
}

int MediaOverride(const Tab& tab) {
    if (tab.media_state && tab.media_state->path == tab.current_path)
        return g_views.Override(tab.media_state->key);
    return g_views.Override(FolderPrefKey(tab.current_path));
}

int MediaFolderKindFor(const Tab& tab) {
    if (!g_enabled.load(std::memory_order_relaxed) || tab.content_results || tab.loading || !tab.snapshot ||
        !Eligible(tab.current_path))
        return 0;
    if (const int profile = MediaOverride(tab)) return std::max(0, profile);
    if (tab.media_state && tab.media_snapshot == tab.snapshot && !tab.media_state->profile_override)
        return static_cast<int>(tab.media_state->kind);
    return static_cast<int>(browser_media::Classify(*tab.snapshot));
}

bool MediaSortOffered(const Tab& tab) {
    return MediaFolderKindFor(tab) != 0 || ui::IsMediaSortColumn(tab.sort_column);
}

}  // namespace pulse::app

namespace pulse {
namespace {
// Live re-sorts copy the listing on the window thread: keep them small and paced.
constexpr size_t kLiveResortLimit = 20000;
constexpr uint64_t kResortIntervalMs = 400;
}  // namespace

bool ResortForMediaProps(AppState& s) {
    bool waiting = false;
    const uint64_t now = GetTickCount64();
    // Rows must not move under a press (the click resolves by index), a drag
    // or the rename box.
    const bool busy = s.scrollAnimating || s.scrollbarDragging ||
        s.renameIndex >= 0 || s.listSelection.BandActive() || s.listSelection.PendingFile() ||
        (GetKeyState(VK_LBUTTON) & 0x8000) != 0 || (GetKeyState(VK_RBUTTON) & 0x8000) != 0;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || !app::MediaOrder(*tab) || !app::CanReadMedia(*tab)) return;
        app::EnsureMedia(*tab);
        const uint64_t revision = app::media::Revision(tab->current_path);
        if (tab->media_state->kind == app::media::Kind::None ||
            tab->snapshot->size() > kLiveResortLimit ||
            (tab->media_resort_revision == revision && tab->media_resort_snapshot == tab->snapshot.get()))
            return;
        if (busy || tab->pending_generation != 0 || !tab->held_renames.empty() ||
            now - tab->media_resorted_at < kResortIntervalMs) {
            waiting = true;
            return;
        }
        tab->media_resort_revision = revision;
        tab->media_resort_snapshot = tab->snapshot.get();
        tab->media_resorted_at = now;
        auto sorted = std::make_shared<std::vector<fs::DirEntry>>(*tab->snapshot);
        {
            const app::ScopedEntryGrouping grouping(tab->EffectiveGroup(), tab->current_path);
            const app::ScopedFolderSortMode folder_mode(tab->EffectiveFolderSort());
            const app::ScopedMediaSortFolder media_folder(tab->current_path);
            app::SortEntries(*sorted, tab->sort_column, tab->sort_direction);
        }
        if (std::equal(sorted->begin(), sorted->end(), tab->snapshot->begin(), tab->snapshot->end(),
                       [](const fs::DirEntry& a, const fs::DirEntry& b) { return a.name == b.name; }))
            return;
        // The selection stays on the same items while the rows move.
        const bool all = tab->all_selected;
        std::vector<std::wstring> names;
        std::wstring focus;
        if (!all) {
            const int count = static_cast<int>(tab->EntryCount());
            for (const int index : tab->SelectedIndices())
                if (index >= 0 && index < count) names.push_back(tab->EntryAt(static_cast<size_t>(index)).name);
            if (tab->selected_index >= 0 && tab->selected_index < count)
                focus = tab->EntryAt(static_cast<size_t>(tab->selected_index)).name;
        }
        tab->SetSnapshot(std::move(sorted));
        // Same files in a new order: the cells index the new snapshot, and
        // nothing needs reading again.
        auto moved = std::make_shared<app::MediaColumnsState>(*tab->media_state);
        moved->snapshot = tab->snapshot;
        tab->media_state = std::move(moved);
        tab->media_snapshot = tab->snapshot;
        tab->media_resort_snapshot = tab->snapshot.get();
        tab->order_held = false;
        if (!all) {
            if (names.empty()) tab->ClearSelection();
            else tab->RemapSelection(names, focus);
        }
        if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    });
    return waiting;
}

}  // namespace pulse
