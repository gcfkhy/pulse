#include "app_internal.h"
#include "app_column_view.h"
#include "../common/path_utils.h"
#include "../ui/column_strip_layout.h"
#include "../ui/ui_renderer.h"
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <optional>

namespace pulse {

namespace {

constexpr size_t kMaxAncestors = 12; // bounded by the snapshot store's LRU

bool SamePath(const std::wstring& a, const std::wstring& b) {
    return a.size() == b.size() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring Join(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L'\\' + name;
}

std::wstring Leaf(const std::wstring& path) {
    std::wstring p = path;
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? p : p.substr(slash + 1);
}

bool Eligible(const app::Tab& tab) {
    return tab.column_layout && !tab.current_path.empty() &&
           !fs::IsVirtualPath(tab.current_path) && !tab.content_results &&
           !tab.search_entries;
}

// Folder the column to the right of the list shows, or empty.
std::wstring SelectedFolder(const app::Tab& tab) {
    if (tab.SelectedCount() != 1 || tab.selected_index < 0 ||
        tab.selected_index >= static_cast<int>(tab.EntryCount())) {
        return {};
    }
    const fs::DirEntry entry = tab.EntryAt(static_cast<size_t>(tab.selected_index));
    if (entry.change_record_only) return {};
    if (entry.is_dir) return fs::NormalizePath(Join(tab.current_path, entry.name));
    if (entry.link_target_is_dir && !entry.link_target.empty())
        return fs::NormalizePath(entry.link_target);
    return {};
}

// A column lists its folder in that folder's own remembered sort and folders-first mode,
// the ones opening it would use, not in the sort of the folder the list is in: otherwise
// entering a folder, or listing the others again after a move, reorders every column.
void RequestColumn(AppState& s, app::ColumnStripColumn& col) {
    col.requested = true;
    col.error = false;
    uint64_t gen = 0;
    if (fs::SnapshotPtr fresh = s.store.GetOrStart(col.path, gen)) {
        col.snapshot = std::move(fresh);
        col.generation = 0;
        return;
    }
    if (!col.snapshot) col.snapshot = s.store.Peek(col.path);
    // A pane already loading this folder owns the refresh; issuing another
    // would cancel its generation.
    uint64_t shared = 0;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        ForEachPane(window, [&](app::Pane& pane) {
            const app::Tab* other = pane.ActiveTab();
            if (shared == 0 && other && other->pending_generation != 0 &&
                SamePath(other->current_path, col.path)) {
                shared = other->pending_generation;
            }
        });
    });
    const app::FolderSort sort = s.appPrefs.folder_sorts.Find(col.path)
        .value_or(s.appPrefs.folder_sorts.Default());
    const int folder_mode = s.appPrefs.folder_sorts.FindFolderMode(col.path).value_or(-1);
    col.generation = shared != 0 ? shared
                                 : s.worker.Refresh(col.path, sort.column, sort.direction, 0, nullptr,
                                                    folder_mode >= 0 ? app::FolderSortModeFromInt(folder_mode)
                                                                     : app::DefaultFolderSortMode());
}

void RebuildRows(app::ColumnStripColumn& col, const app::Tab& tab) {
    if (col.rows && col.rows_snapshot == col.snapshot &&
        col.rows_show_hidden == tab.show_hidden_files &&
        col.rows_show_protected == tab.show_protected_os_files) return;
    col.rows_snapshot = col.snapshot;
    col.rows_show_hidden = tab.show_hidden_files;
    col.rows_show_protected = tab.show_protected_os_files;
    col.highlight_row = -1;
    if (!col.snapshot) {
        col.rows.reset();
        return;
    }
    auto rows = std::make_shared<std::vector<int>>();
    rows->reserve(col.snapshot->size());
    const auto& entries = *col.snapshot;
    for (size_t i = 0; i < entries.size(); ++i) {
        const fs::DirEntry& e = entries[i];
        if (e.change_record_only) continue;
        if (!tab.AllowsAttributes(e.attrs)) continue;
        if (!col.highlight_name.empty() && col.highlight_row < 0 &&
            SamePath(e.name, col.highlight_name)) {
            col.highlight_row = static_cast<int>(rows->size());
        }
        rows->push_back(static_cast<int>(i));
    }
    col.rows = std::move(rows);
}

void SyncColumn(AppState& s, const app::Tab& tab, app::ColumnStripColumn& col) {
    if (col.path.empty()) return;
    // A copy / move / delete (or a watch) marked the folder dirty: list it
    // again. GetOrStart clears the mark when it starts that listing.
    if (col.requested && col.generation == 0 && s.store.IsDirty(col.path)) col.requested = false;
    if (!col.requested) RequestColumn(s, col);
    RebuildRows(col, tab);
}

void RebuildAncestors(app::Tab& tab) {
    std::vector<std::wstring> chain; // parent first
    std::wstring child = tab.current_path;
    while (chain.size() < kMaxAncestors) {
        std::wstring parent = fs::ParentPath(child);
        if (parent.empty() || SamePath(parent, child)) break;
        chain.push_back(parent);
        child = std::move(parent);
    }
    std::vector<app::ColumnStripColumn> next;
    next.reserve(chain.size());
    for (size_t i = chain.size(); i-- > 0;) {
        const std::wstring path = fs::NormalizePath(chain[i]);
        const std::wstring highlight = Leaf(i == 0 ? tab.current_path : chain[i - 1]);
        app::ColumnStripColumn col;
        for (auto& old : tab.column_strip.ancestors) {
            if (SamePath(old.path, path)) {
                col = std::move(old);
                break;
            }
        }
        if (col.path.empty()) col.path = path;
        if (!SamePath(col.highlight_name, highlight)) {
            col.highlight_name = highlight;
            col.rows.reset(); // re-resolve the highlight row
            col.auto_scroll = true;
        }
        next.push_back(std::move(col));
    }
    tab.column_strip.ancestors = std::move(next);
    // Listings may be stale after navigation; revalidate against the store.
    for (auto& col : tab.column_strip.ancestors) col.requested = false;
    tab.column_strip.for_path = tab.current_path;
    tab.column_strip.scroll_from_right_dip = 0.0f;
}

void SyncTab(AppState& s, app::Tab& tab) {
    app::ColumnStripState& state = tab.column_strip;
    if (!Eligible(tab)) {
        if (!state.Empty()) state = {};
        return;
    }
    if (state.for_path != tab.current_path) RebuildAncestors(tab);
    // The strip can be scrolled with the list out of sight; a selection that moves (keys,
    // a click) belongs on screen.
    if (state.seen_selection_revision != tab.selection_revision) {
        state.seen_selection_revision = tab.selection_revision;
        state.scroll_from_right_dip = 0.0f;
    }
    for (auto& col : state.ancestors) SyncColumn(s, tab, col);

    std::wstring folder = SelectedFolder(tab);
    if (!folder.empty()) {
        state.kept_child.clear(); // a selected folder takes the column over
        state.kept_for.clear();
    } else if (!state.kept_child.empty()) {
        if (SamePath(state.kept_for, tab.current_path) &&
            SamePath(fs::ParentPath(state.kept_child), tab.current_path)) {
            folder = state.kept_child;
        } else {
            state.kept_child.clear(); // the list moved on
            state.kept_for.clear();
        }
    }
    if (!SamePath(folder, state.child.path)) {
        state.child = {};
        state.child.path = folder;
    }
    SyncColumn(s, tab, state.child);
}

app::Tab* TabAtSlot(AppState& s, int pane_index) {
    app::Pane* pane = PaneAtSlot(s, pane_index);
    return pane ? pane->ActiveTab() : nullptr;
}

app::ColumnStripColumn* StripColumn(app::Tab& tab, int id) {
    if (id == ui::kColumnStripChildId) {
        return tab.column_strip.child.path.empty() ? nullptr : &tab.column_strip.child;
    }
    if (id < 0 || static_cast<size_t>(id) >= tab.column_strip.ancestors.size()) return nullptr;
    return &tab.column_strip.ancestors[static_cast<size_t>(id)];
}

const D2D1_RECT_F* SlotRect(const ui::WindowViewModel& vm, int pane_index) {
    if (pane_index < 0 || pane_index >= static_cast<int>(vm.pane_slots.size())) return nullptr;
    return &vm.pane_slots[static_cast<size_t>(pane_index)].rect;
}

const ui::PaneViewModel* SlotPane(const ui::WindowViewModel& vm, int pane_index) {
    if (pane_index >= 0 && pane_index < static_cast<int>(vm.pane_slots.size()))
        return &vm.pane_slots[static_cast<size_t>(pane_index)].pane;
    return pane_index <= 0 ? &vm.pane : nullptr;
}

bool SlotLayout(AppState& s, const ui::WindowViewModel& vm, int pane_index,
                ui::ColumnStripLayout& out) {
    const ui::PaneViewModel* pane = SlotPane(vm, pane_index);
    if (!pane) return false;
    const D2D1_RECT_F* rect = SlotRect(vm, pane_index);
    const D2D1_RECT_F bounds = rect ? *rect
        : s.renderer.ContentRect(static_cast<float>(s.compositor.Width()),
                                 static_cast<float>(s.compositor.Height()));
    out = s.renderer.ColumnStripGeometry(*pane, bounds);
    return out.active;
}

bool ScrollStripBy(AppState& s, const ui::WindowViewModel& vm, int pane_index, float delta_dip) {
    app::Tab* tab = TabAtSlot(s, pane_index);
    ui::ColumnStripLayout layout;
    if (!tab || !SlotLayout(s, vm, pane_index, layout) || layout.max_scroll_px <= 0.0f) return false;
    const float scale = s.scale > 0.0f ? s.scale : 1.0f;
    float& offset = tab->column_strip.scroll_from_right_dip;
    offset = std::clamp(offset + delta_dip, 0.0f, layout.max_scroll_px / scale);
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

// One wheel notch pans the ancestor strip this far.
constexpr float kWheelPanDip = 96.0f;
// A wheel event that finds a column at the end of its own scroll pans the
// strip only after this pause since a column last took one: the tail of a
// fast spin down a long list must not slide the columns.
constexpr ULONGLONG kWheelChainPauseMs = 350;

// Arrow click: the strip moves one column toward `direction`.
bool StepStrip(AppState& s, const ui::WindowViewModel& vm, int pane_index, int direction) {
    app::Tab* tab = TabAtSlot(s, pane_index);
    const ui::PaneViewModel* pane = SlotPane(vm, pane_index);
    ui::ColumnStripLayout layout;
    if (!tab || !pane || !SlotLayout(s, vm, pane_index, layout) || layout.max_scroll_px <= 0.0f) return false;
    const float scale = s.scale > 0.0f ? s.scale : 1.0f;
    const float target = ui::StepColumnStripScroll(layout, pane->column_strip.ancestors.size(),
                                                   pane->column_strip.widths_dip, scale,
                                                   layout.scroll_px, direction);
    tab->column_strip.scroll_from_right_dip =
        std::clamp((layout.max_scroll_px - target) / scale, 0.0f, layout.max_scroll_px / scale);
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

// Selects `name` in the active tab now (when listed) and after the pending
// refresh lands.
void SelectByName(AppState& s, app::Tab& tab, const std::wstring& name) {
    tab.pending_selected_names = {name};
    tab.pending_selected_name = name;
    tab.pending_selection_revision = tab.selection_revision;
    tab.pending_ensure_selection_visible = true;
    if (!tab.snapshot) return;
    const auto& entries = *tab.snapshot;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!SamePath(entries[i].name, name) || !tab.EntryVisible(static_cast<int>(i))) continue;
        tab.SelectOnly(static_cast<int>(i));
        tab.pending_selection_revision = tab.selection_revision;
        EnsureRowVisible(s, tab, static_cast<int>(i));
        s.scrollTargetY = tab.scroll_y;
        s.scrollAnimating = false;
        break;
    }
}

bool ClickRow(AppState& s, app::Tab& tab, int column_id, int row) {
    app::ColumnStripColumn* col = StripColumn(tab, column_id);
    if (!col || !col->rows || !col->rows_snapshot || row < 0 ||
        static_cast<size_t>(row) >= col->rows->size()) {
        return false;
    }
    const int source = (*col->rows)[static_cast<size_t>(row)];
    if (source < 0 || static_cast<size_t>(source) >= col->rows_snapshot->size()) return false;
    const fs::DirEntry& clicked = (*col->rows_snapshot)[static_cast<size_t>(source)];
    const std::wstring name = clicked.name;
    const std::wstring folder = col->path; // col is invalidated by navigation
    // A file in an earlier column leaves the folder open beside it where it was: the list
    // moves up, but the column the user just had open does not close.
    std::wstring keep;
    const bool opens_folder = clicked.is_dir || (clicked.link_target_is_dir && !clicked.link_target.empty());
    if (column_id != ui::kColumnStripChildId && !opens_folder && !col->highlight_name.empty() &&
        !SamePath(folder, tab.current_path)) {
        keep = fs::NormalizePath(Join(folder, col->highlight_name));
    }
    if (!SamePath(folder, tab.current_path)) NavigateTo(s, folder);
    if (app::Tab* active = ActiveTab(s)) {
        SelectByName(s, *active, name);
        if (!keep.empty()) {
            active->column_strip.kept_child = keep;
            active->column_strip.kept_for = fs::NormalizePath(folder);
        }
    }
    s.stripClickTick = GetTickCount64();
    return true;
}

} // namespace

bool ColumnStripKeepsFolderOnBlank(const app::Tab& tab) {
    return Eligible(tab) && !SelectedFolder(tab).empty();
}

void SyncColumnStrips(AppState& s) {
    ForEachPane(s, [&](app::Pane& pane) {
        if (app::Tab* tab = pane.ActiveTab()) SyncTab(s, *tab);
    });
}

void NoteColumnStripResult(AppState& s, const app::WorkResult& res) {
    if (res.cancelled || fs::IsVirtualPath(res.path)) return;
    bool changed = false;
    auto apply = [&](app::ColumnStripColumn& col) {
        if (col.path.empty() || !SamePath(col.path, res.path)) return;
        if (res.error) {
            if (col.generation == 0 || res.generation < col.generation) return;
            col.generation = 0;
            col.error = true;
            changed = true;
            return;
        }
        if (!res.snapshot) return;
        if (col.generation != 0 && res.generation < col.generation) return;
        col.generation = 0;
        col.error = false;
        col.snapshot = res.snapshot;
        changed = true;
    };
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || tab->column_strip.Empty()) return;
        for (auto& col : tab->column_strip.ancestors) apply(col);
        apply(tab->column_strip.child);
    });
    if (changed && s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool HandleColumnStripMouseDown(AppState& s, const ui::WindowViewModel& vm,
                                const ui::HitTestResult& hit, int x) {
    using R = ui::HitTestResult;
    switch (hit.region) {
    case R::PaneColumnLayout:
        ToggleColumnLayout(s, hit.index);
        return true;
    case R::ColumnStripDivider: {
        app::Tab* tab = TabAtSlot(s, hit.pane_index);
        if (!tab) return true;
        const size_t slot = ui::ColumnStripWidthSlot(hit.sub_index,
                                                     tab->column_strip.ancestors.size());
        s.stripResizing = true;
        s.stripResizePane = hit.pane_index;
        s.stripResizeColumn = hit.sub_index;
        s.stripResizeStartX = x;
        s.stripResizeStartDip = ui::ColumnStripWidthDip(tab->column_widths_dip, slot);
        s.hoverRegion = static_cast<int>(R::ColumnStripDivider);
        s.hoverSubIndex = hit.sub_index;
        s.hoverPaneIndex = hit.pane_index;
        SetCapture(s.hwnd);
        return true;
    }
    case R::ColumnStripRow: {
        app::Tab* tab = TabAtSlot(s, hit.pane_index);
        if (tab) ClickRow(s, *tab, hit.sub_index, hit.index);
        return true;
    }
    case R::ColumnStripBlank:
        // Empty space leaves the open columns as they are: navigating here
        // would collapse every column to the right of this one.
        return true;
    case R::ColumnStripNav:
        // The arrow that just ran out of travel disappears under the pointer.
        if (StepStrip(s, vm, hit.pane_index, hit.index)) RefreshScrolledHover(s);
        return true;
    case R::ColumnStripHScroll: {
        app::Tab* tab = TabAtSlot(s, hit.pane_index);
        ui::ColumnStripLayout layout;
        D2D1_RECT_F track{}, thumb{};
        if (!tab || !SlotLayout(s, vm, hit.pane_index, layout) ||
            !s.renderer.ColumnStripHScrollRects(layout, track, thumb)) {
            return true;
        }
        const float scale = s.scale > 0.0f ? s.scale : 1.0f;
        const float fx = static_cast<float>(x);
        if (fx < thumb.left || fx >= thumb.right) {
            // Page toward the click, like a classic scrollbar track.
            const float page = (layout.viewport.right - layout.viewport.left) / scale;
            ScrollStripBy(s, vm, hit.pane_index, fx < thumb.left ? page : -page);
            return true;
        }
        const float travel = (track.right - track.left) - (thumb.right - thumb.left);
        s.stripHScrolling = true;
        s.stripResizePane = hit.pane_index;
        s.stripResizeStartX = x;
        s.stripHScrollStartDip = tab->column_strip.scroll_from_right_dip;
        s.stripHScrollRatio = travel > 0.0f ? layout.max_scroll_px / travel : 0.0f;
        s.stripHScrollMaxDip = layout.max_scroll_px / scale;
        SetCapture(s.hwnd);
        return true;
    }
    default:
        return false;
    }
}

bool ActivateStripChildOnBlank(AppState& s, const ui::HitTestResult& hit) {
    if (hit.region != ui::HitTestResult::ColumnStripBlank ||
        hit.sub_index != ui::kColumnStripChildId) {
        return false;
    }
    app::Tab* tab = TabAtSlot(s, hit.pane_index);
    const app::ColumnStripColumn* col = tab ? StripColumn(*tab, hit.sub_index) : nullptr;
    if (!col || col->path.empty() || SamePath(col->path, tab->current_path)) return false;
    const std::wstring folder = col->path; // col is invalidated by navigation
    NavigateTo(s, folder);
    s.stripClickTick = GetTickCount64();
    return true;
}

bool SelectColumnStripRow(AppState& s, const ui::HitTestResult& hit) {
    if (hit.region != ui::HitTestResult::ColumnStripRow) return false;
    app::Tab* tab = TabAtSlot(s, hit.pane_index);
    if (!tab || !ClickRow(s, *tab, hit.sub_index, hit.index)) return false;
    s.stripClickTick = 0; // not a folder change the next click should ignore
    const app::Tab* active = ActiveTab(s);
    return active && active->SelectedCount() > 0;
}

bool ColumnStripDropFolder(AppState& s, const ui::HitTestResult& hit, std::wstring& folder,
                           int* folder_row) {
    using R = ui::HitTestResult;
    if (folder_row) *folder_row = -1;
    if (hit.region != R::ColumnStripRow && hit.region != R::ColumnStripBlank) return false;
    app::Tab* tab = TabAtSlot(s, hit.pane_index);
    const app::ColumnStripColumn* col = tab ? StripColumn(*tab, hit.sub_index) : nullptr;
    if (!col || col->path.empty()) return false;
    folder = col->path;
    if (hit.region != R::ColumnStripRow || !col->rows || !col->rows_snapshot || hit.index < 0 ||
        static_cast<size_t>(hit.index) >= col->rows->size()) {
        return true;
    }
    const int source = (*col->rows)[static_cast<size_t>(hit.index)];
    if (source < 0 || static_cast<size_t>(source) >= col->rows_snapshot->size()) return true;
    const fs::DirEntry& entry = (*col->rows_snapshot)[static_cast<size_t>(source)];
    if (!entry.is_dir || entry.change_record_only || !entry.recycle_path.empty()) return true;
    if (!folder.ends_with(L"\\")) folder += L"\\";
    folder += entry.name;
    if (folder_row) *folder_row = hit.index;
    return true;
}

bool UpdateColumnStripResize(AppState& s, int x) {
    if (s.stripHScrolling) {
        app::Tab* tab = TabAtSlot(s, s.stripResizePane);
        if (!tab) return true;
        const float scale = s.scale > 0.0f ? s.scale : 1.0f;
        const float moved = static_cast<float>(x - s.stripResizeStartX) * s.stripHScrollRatio / scale;
        tab->column_strip.scroll_from_right_dip =
            std::clamp(s.stripHScrollStartDip - moved, 0.0f, s.stripHScrollMaxDip);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return true;
    }
    if (!s.stripResizing) return false;
    app::Tab* tab = TabAtSlot(s, s.stripResizePane);
    if (!tab) return true;
    const size_t slot = ui::ColumnStripWidthSlot(s.stripResizeColumn,
                                                 tab->column_strip.ancestors.size());
    const float scale = s.scale > 0.0f ? s.scale : 1.0f;
    // Every divider is its column's right edge: dragging right widens it.
    const float dx = static_cast<float>(x - s.stripResizeStartX) / scale;
    const float width = std::clamp(s.stripResizeStartDip + dx,
                                   ui::kColumnStripMinDip, ui::kColumnStripMaxDip);
    if (tab->column_widths_dip.size() <= slot) tab->column_widths_dip.resize(slot + 1, 0.0f);
    tab->column_widths_dip[slot] = width;
    s.hoverRegion = static_cast<int>(ui::HitTestResult::ColumnStripDivider);
    s.hoverSubIndex = s.stripResizeColumn;
    s.hoverPaneIndex = s.stripResizePane;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

void ResetColumnStripWidth(AppState& s, const ui::HitTestResult& hit) {
    EndColumnStripResize(s);
    app::Tab* tab = TabAtSlot(s, hit.pane_index);
    if (!tab) return;
    const size_t slot = ui::ColumnStripWidthSlot(hit.sub_index, tab->column_strip.ancestors.size());
    if (slot < tab->column_widths_dip.size()) tab->column_widths_dip[slot] = 0.0f;
    while (!tab->column_widths_dip.empty() && tab->column_widths_dip.back() <= 0.0f)
        tab->column_widths_dip.pop_back();
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

void EndColumnStripResize(AppState& s) {
    if (!s.stripResizing && !s.stripHScrolling) return;
    s.stripResizing = false;
    s.stripHScrolling = false;
    s.stripResizePane = -1;
    s.stripResizeColumn = -1;
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool ColumnStripSwallowDoubleClick(const AppState& s) {
    return s.stripClickTick != 0 &&
           GetTickCount64() - s.stripClickTick <= static_cast<ULONGLONG>(GetDoubleClickTime());
}

bool HandleColumnStripWheel(AppState& s, const ui::WindowViewModel& vm,
                            const ui::HitTestResult& hit, int wheel_delta) {
    using R = ui::HitTestResult;
    const bool in_column = hit.region == R::ColumnStripRow || hit.region == R::ColumnStripBlank;
    // Wheel up reveals older ancestors (to the left), wheel down moves back.
    const float pan = static_cast<float>(wheel_delta) / WHEEL_DELTA * kWheelPanDip;
    if (hit.region == R::ColumnStripHScroll || hit.region == R::ColumnStripNav ||
        ((GetKeyState(VK_SHIFT) & 0x8000) != 0 && in_column)) {
        ScrollStripBy(s, vm, hit.pane_index, pan);
        return true;
    }
    if (!in_column) return false;
    app::Tab* tab = TabAtSlot(s, hit.pane_index);
    const D2D1_RECT_F* rect = SlotRect(vm, hit.pane_index);
    const ui::PaneViewModel* pane = SlotPane(vm, hit.pane_index);
    if (!tab || !pane) return true;
    D2D1_RECT_F bounds = rect ? *rect
        : s.renderer.ContentRect(static_cast<float>(s.compositor.Width()),
                                 static_cast<float>(s.compositor.Height()));
    const ui::ColumnStripLayout layout = s.renderer.ColumnStripGeometry(*pane, bounds);
    // The column under the pointer scrolls its rows while it can move that way.
    bool has_rows_to_scroll = false;
    app::ColumnStripColumn* col = StripColumn(*tab, hit.sub_index);
    const ui::ColumnStripColumnView* view = nullptr;
    if (hit.sub_index == ui::kColumnStripChildId) view = &pane->column_strip.child;
    else if (hit.sub_index >= 0 &&
             static_cast<size_t>(hit.sub_index) < pane->column_strip.ancestors.size())
        view = &pane->column_strip.ancestors[static_cast<size_t>(hit.sub_index)];
    if (col && view) {
        for (const auto& slot : layout.columns) {
            if (slot.id != hit.sub_index) continue;
            const float view_h = s.renderer.ColumnStripViewHeight(slot.rect);
            const float scale = s.scale > 0.0f ? s.scale : 1.0f;
            const float current = s.renderer.ColumnStripScrollPx(*view, view_h);
            const float max_scroll = s.renderer.ColumnStripMaxScrollPx(*view, view_h);
            const float step = static_cast<float>(wheel_delta) / WHEEL_DELTA * 3.0f *
                               s.renderer.RowHeight();
            const float next = std::clamp(current - step, 0.0f, max_scroll);
            has_rows_to_scroll = max_scroll > 0.5f;
            if (std::fabs(next - current) > 0.5f) {
                col->auto_scroll = false;
                col->scroll_dip = next / scale;
                s.stripWheelTick = GetTickCount64();
                InvalidateRect(s.hwnd, nullptr, FALSE);
                return true;
            }
            break;
        }
    }
    // Nothing to scroll that way: the wheel pans the strip of columns (like
    // the arrows), unless a spin down this column's rows is still going.
    const ULONGLONG now = GetTickCount64();
    if (has_rows_to_scroll && now - s.stripWheelTick < kWheelChainPauseMs) {
        s.stripWheelTick = now;
        return true;
    }
    if ((GetKeyState(VK_CONTROL) & 0x8000) == 0) ScrollStripBy(s, vm, hit.pane_index, pan);
    return true;
}

namespace {
// Pane body of a column view that the strip pans over: below the header, the
// current folder's list and the columns right of it (as far as they are on screen).
bool OverStripBody(const ui::ColumnStripLayout& layout, const D2D1_RECT_F* pane_rect, int x, int y) {
    if (!layout.active || layout.max_scroll_px <= 0.0f || layout.viewport.right <= layout.viewport.left)
        return false;
    const float fx = static_cast<float>(x), fy = static_cast<float>(y);
    return fy >= layout.viewport.top && fy < layout.viewport.bottom &&
           fx >= layout.body.left && (!pane_rect || fx < pane_rect->right);
}
} // namespace

bool HandleColumnStripBodyWheel(AppState& s, const ui::WindowViewModel& vm,
                                const ui::HitTestResult& hit, int x, int y, int wheel_delta) {
    if (hit.pane_index < 0) return false;
    ui::ColumnStripLayout layout;
    if (!SlotLayout(s, vm, hit.pane_index, layout) ||
        !OverStripBody(layout, SlotRect(vm, hit.pane_index), x, y)) {
        return false;
    }
    return ScrollStripBy(s, vm, hit.pane_index,
                         static_cast<float>(wheel_delta) / WHEEL_DELTA * kWheelPanDip);
}

bool HandleColumnStripHWheel(AppState& s, const ui::WindowViewModel& vm,
                             const ui::HitTestResult& hit, int x, int y, int wheel_delta) {
    if (hit.pane_index < 0) return false;
    ui::ColumnStripLayout layout;
    if (!SlotLayout(s, vm, hit.pane_index, layout)) return false;
    const float fx = static_cast<float>(x), fy = static_cast<float>(y);
    const D2D1_RECT_F* rect = SlotRect(vm, hit.pane_index);
    const bool over_ancestors = layout.viewport.right > layout.viewport.left &&
        fx >= layout.viewport.left && fx < layout.viewport.right &&
        fy >= layout.viewport.top && fy < layout.viewport.bottom;
    if (!over_ancestors && !OverStripBody(layout, rect, x, y)) return false;
    // Tilting right looks further right: back toward the parent.
    return ScrollStripBy(s, vm, hit.pane_index,
                         -static_cast<float>(wheel_delta) / WHEEL_DELTA * kWheelPanDip);
}

namespace {

constexpr float kDropScrollZoneDip = 24.0f;

float DropScrollSpeed(float beyond, float scale) {
    return std::clamp(beyond * 0.022f, 0.125f * scale, 3.75f * scale);
}

float DropOverflowY(float y, const D2D1_RECT_F& list, float zone) {
    if (y < list.top + zone) return y - (list.top + zone);
    if (y > list.bottom - zone) return y - (list.bottom - zone);
    return 0.0f;
}

D2D1_RECT_F DropPaneBounds(AppState& s, const ui::WindowViewModel& vm, int pane_index) {
    if (const D2D1_RECT_F* rect = SlotRect(vm, pane_index)) return *rect;
    return s.renderer.ContentRect(static_cast<float>(s.compositor.Width()),
                                  static_cast<float>(s.compositor.Height()));
}

int DropPaneIndexAt(const ui::WindowViewModel& vm, const ui::HitTestResult& hit, POINT pt) {
    if (hit.pane_index >= 0) return hit.pane_index;
    const float x = static_cast<float>(pt.x), y = static_cast<float>(pt.y);
    for (int i = 0; i < static_cast<int>(vm.pane_slots.size()); ++i) {
        const D2D1_RECT_F& rc = vm.pane_slots[static_cast<size_t>(i)].rect;
        if (x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom) return i;
    }
    return vm.pane_slots.empty() ? 0 : -1;
}

const ui::ColumnStripColumnView* DropStripView(const ui::ColumnStripView& cs, int id) {
    if (id == ui::kColumnStripChildId) return cs.child.path.empty() ? nullptr : &cs.child;
    if (id < 0 || static_cast<size_t>(id) >= cs.ancestors.size()) return nullptr;
    return &cs.ancestors[static_cast<size_t>(id)];
}

void RequestDropFrame(AppState& s) {
    if (s.framePump.Running()) s.framePump.Arm();
    else if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

} // namespace

bool LocateDropScrollBand(AppState& s, const ui::WindowViewModel& vm,
                          const ui::HitTestResult& hit, POINT pt,
                          app::Tab*& tab, int& column_id, D2D1_RECT_F& list, float& max_px) {
    tab = nullptr;
    column_id = -1;
    list = {};
    max_px = 0.0f;
    using R = ui::HitTestResult;
    switch (hit.region) {
    case R::Tab:
    case R::TabClose:
    case R::TabNew:
    case R::TabGroup:
    case R::SidebarHeader:
    case R::SidebarItem:
    case R::SidebarBlank:
    case R::AddressBar:
    case R::BreadcrumbSegment:
    case R::ToolbarPin:
    case R::FavoritesBarItem:
    case R::Splitter:
    case R::SettingsButton:
        return false;
    default:
        break;
    }
    const int pane_index = DropPaneIndexAt(vm, hit, pt);
    tab = TabAtSlot(s, pane_index);
    const ui::PaneViewModel* pane = SlotPane(vm, pane_index);
    if (!tab || !pane) return false;
    const D2D1_RECT_F bounds = DropPaneBounds(s, vm, pane_index);
    const float x = static_cast<float>(pt.x);
    const float y = static_cast<float>(pt.y);
    ui::ColumnStripLayout layout;
    if (SlotLayout(s, vm, pane_index, layout)) {
        for (const ui::ColumnStripSlot& slot : layout.columns) {
            if (x < slot.rect.left || x >= slot.rect.right) continue;
            if (slot.id >= 0 && slot.id != ui::kColumnStripChildId &&
                layout.viewport.right > layout.viewport.left &&
                (x < layout.viewport.left || x >= layout.viewport.right)) {
                continue;
            }
            const ui::ColumnStripColumnView* view = DropStripView(pane->column_strip, slot.id);
            if (!view) continue;
            const float view_h = s.renderer.ColumnStripViewHeight(slot.rect);
            list = D2D1::RectF(slot.rect.left, slot.rect.top, slot.rect.right, slot.rect.top + view_h);
            if (y < bounds.top || y > list.bottom + 8.0f * s.scale) return false;
            column_id = slot.id;
            max_px = s.renderer.ColumnStripMaxScrollPx(*view, view_h);
            return max_px > 0.5f;
        }
        if (x >= layout.body.left && x < layout.body.right && y >= bounds.top &&
            y <= bounds.bottom) {
            column_id = -1;
            list = s.renderer.PaneListRect(*pane, bounds);
            max_px = s.renderer.MaxScrollForPane(*pane, bounds);
            return max_px > 0.5f;
        }
        return false;
    }
    list = s.renderer.PaneListRect(*pane, bounds);
    if (x < list.left || x >= list.right || y < bounds.top || y > list.bottom + 8.0f * s.scale)
        return false;
    column_id = -1;
    max_px = s.renderer.MaxScrollForPane(*pane, bounds);
    return max_px > 0.5f;
}

bool ApplyDropScroll(AppState& s, app::Tab& tab, int column_id, int pane_index,
                     const ui::WindowViewModel& vm, float delta_px) {
    if (std::fabs(delta_px) < 0.05f) return false;
    if (column_id < 0) {
        if (s.pane && s.pane->ActiveTab() == &tab && s.scrollAnimating) CancelScrollAnimation(s);
        const float before = tab.scroll_y;
        const ui::PaneViewModel* pane = SlotPane(vm, pane_index);
        const D2D1_RECT_F bounds = DropPaneBounds(s, vm, pane_index);
        const float max_px = pane ? s.renderer.MaxScrollForPane(*pane, bounds) : 0.0f;
        tab.scroll_y = std::clamp(tab.scroll_y + delta_px, 0.0f, max_px);
        if (s.pane && s.pane->ActiveTab() == &tab) s.scrollTargetY = tab.scroll_y;
        return tab.scroll_y != before;
    }
    app::ColumnStripColumn* col = StripColumn(tab, column_id);
    const ui::PaneViewModel* pane = SlotPane(vm, pane_index);
    ui::ColumnStripLayout layout;
    if (!col || !pane || !SlotLayout(s, vm, pane_index, layout)) return false;
    const ui::ColumnStripColumnView* view = DropStripView(pane->column_strip, column_id);
    if (!view) return false;
    for (const ui::ColumnStripSlot& slot : layout.columns) {
        if (slot.id != column_id) continue;
        const float view_h = s.renderer.ColumnStripViewHeight(slot.rect);
        const float max_px = s.renderer.ColumnStripMaxScrollPx(*view, view_h);
        const float shown = s.renderer.ColumnStripScrollPx(*view, view_h);
        const float scale = s.scale > 0.0f ? s.scale : 1.0f;
        col->auto_scroll = false;
        const float next = std::clamp(shown + delta_px, 0.0f, max_px);
        if (std::fabs(next - shown) < 0.5f) return false;
        col->scroll_dip = next / scale;
        return true;
    }
    return false;
}

void StopDropAutoScroll(AppState& s) {
    if (s.dropAutoScroll && s.hwnd) KillTimer(s.hwnd, kTimerDropScroll);
    s.dropAutoScroll = false;
    s.dropScrollSources.clear();
    s.dropScrollKeys = 0;
    s.dropScrollAllowed = 0;
    s.dropScrollPreferred = 0;
}

void UpdateDropAutoScroll(AppState& s, const ui::WindowViewModel& vm,
                          const ui::HitTestResult& hit, POINT pt,
                          const std::vector<std::wstring>& sources,
                          DWORD keys, DWORD allowed, DWORD preferred) {
    s.dropScrollSources = sources;
    s.dropScrollKeys = keys;
    s.dropScrollAllowed = allowed;
    s.dropScrollPreferred = preferred;
    app::Tab* tab = nullptr;
    int column_id = -1;
    D2D1_RECT_F list{};
    float max_px = 0.0f;
    const bool have = LocateDropScrollBand(s, vm, hit, pt, tab, column_id, list, max_px);
    const float zone = kDropScrollZoneDip * (s.scale > 0.5f ? s.scale : 0.5f);
    const float over = have ? DropOverflowY(static_cast<float>(pt.y), list, zone) : 0.0f;
    const bool want = have && over != 0.0f && max_px > 0.5f;
    if (want == s.dropAutoScroll || !s.hwnd) return;
    if (!want) {
        s.dropAutoScroll = false;
        KillTimer(s.hwnd, kTimerDropScroll);
        return;
    }
    s.dropAutoScroll = true;
    s.dropScrollLast = std::chrono::steady_clock::now();
    SetTimer(s.hwnd, kTimerDropScroll, 16, nullptr);
    RequestDropFrame(s);
}

void TickDropAutoScroll(AppState& s) {
    if (!s.dropAutoScroll || s.dropScrollSources.empty()) {
        StopDropAutoScroll(s);
        return;
    }
    RequestDropFrame(s);
}

void UpdateDropScrollFrame(AppState& s) {
    if (!s.dropAutoScroll) return;
    if (s.dropScrollSources.empty()) {
        StopDropAutoScroll(s);
        return;
    }
    POINT cursor{};
    if (!s.hwnd || !GetCursorPos(&cursor) || !ScreenToClient(s.hwnd, &cursor)) {
        StopDropAutoScroll(s);
        return;
    }
    ui::WindowViewModel vm = BuildVm(s);
    D2D1_RECT_F rect = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                                   static_cast<float>(s.compositor.Height()));
    ui::HitTestResult hit = s.renderer.HitTest(vm, rect, static_cast<float>(cursor.x),
                                               static_cast<float>(cursor.y));
    app::Tab* tab = nullptr;
    int column_id = -1;
    D2D1_RECT_F list{};
    float max_px = 0.0f;
    if (!LocateDropScrollBand(s, vm, hit, cursor, tab, column_id, list, max_px)) {
        StopDropAutoScroll(s);
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const float elapsed = static_cast<float>(std::clamp(
        std::chrono::duration<double, std::milli>(now - s.dropScrollLast).count(), 0.0, 50.0));
    s.dropScrollLast = now;
    const float zone = kDropScrollZoneDip * (s.scale > 0.5f ? s.scale : 0.5f);
    const float over = DropOverflowY(static_cast<float>(cursor.y), list, zone);
    if (over == 0.0f) {
        s.dropAutoScroll = false;
        if (s.hwnd) KillTimer(s.hwnd, kTimerDropScroll);
        return;
    }
    const int pane_index = DropPaneIndexAt(vm, hit, cursor);
    const float step = DropScrollSpeed(std::abs(over), s.scale > 0.5f ? s.scale : 0.5f) * elapsed;
    const float delta = over < 0.0f ? -step : step;
    if (!ApplyDropScroll(s, *tab, column_id, pane_index, vm, delta)) {
        s.dropAutoScroll = false;
        if (s.hwnd) KillTimer(s.hwnd, kTimerDropScroll);
        return;
    }
    ResolveDropTarget(s, s.dropScrollSources, cursor, s.dropScrollKeys, s.dropScrollAllowed,
                      s.dropScrollPreferred);
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool HandleColumnArrowKey(AppState& s, bool right) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || !Eligible(*tab)) return false;
    if (tab->view_mode != ui::ViewMode::Details && tab->view_mode != ui::ViewMode::Content)
        return false;
    if (!right) {
        GoUp(s);
        return true;
    }
    const std::wstring folder = SelectedFolder(*tab);
    if (folder.empty()) return false;
    NavigateTo(s, folder);
    return true;
}

void ToggleColumnLayout(AppState& s, int pane_index) {
    app::Pane* pane = PaneAtSlot(s, pane_index);
    if (!pane) pane = s.pane;
    app::Tab* tab = pane ? pane->ActiveTab() : nullptr;
    if (!tab) return;
    tab->column_layout = !tab->column_layout;
    if (!tab->column_layout) {
        tab->column_strip = {};
    }
    SyncColumnStrips(s);
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool SetWindowColumnLayout(AppState& s, bool on) {
    bool changed = false;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || tab->column_layout == on) return;
        tab->column_layout = on;
        if (!on) tab->column_strip = {};
        changed = true;
    });
    if (!changed) return false;
    SyncColumnStrips(s);
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

bool WindowColumnLayout(const AppState& s) {
    const app::Tab* tab = s.pane ? s.pane->ActiveTab() : nullptr;
    return tab && tab->column_layout;
}

} // namespace pulse
