// SPDX-License-Identifier: MIT
#pragma once

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../platform/window_placement.h"
#include "gfx.h"
#include "lc_api.h"
#include "progress_dialog.h"
#include "text.h"
#include "theme.h"

class MainWindow {
public:
    // Runtime class name (src/app_identity.h): DEV builds register/find
    // LightCompressor-DEV.MainWindow so both instances can coexist.
    static constexpr int kLogicalWidth = 1024;
    static constexpr int kLogicalHeight = 640;

    ~MainWindow();
    bool create(HINSTANCE instance);
    HWND hwnd() const { return hwnd_; }
    void show(int cmd_show);
    // Paths passed on the command line (file association "open") are added
    // to the list before the window is shown.
    void add_initial_paths(const std::vector<std::wstring>& paths);

private:
    static constexpr UINT WM_APP_PROGRESS = WM_APP + 1;
    static constexpr UINT WM_APP_JOB_DONE = WM_APP + 2;
    static constexpr UINT_PTR kExtractProgressTimer = 0x4C50;

    struct ListItem {
        std::wstring path;
        std::wstring name;
        std::uint64_t size = 0;
        std::wstring modified;  // formatted local mtime, or empty
        bool is_dir = false;
        bool is_archive = false;
    };

    // One entry inside a browsed archive (list_archive result).
    struct EntryItem {
        std::wstring name;  // as stored (relative path)
        std::uint64_t size = 0;
        std::uint64_t compressed_size = 0;
        bool is_dir = false;
        std::int64_t modified_unix = 0;  // 0 = unknown
        std::uint32_t crc32 = 0;         // 0 = unknown
        std::uint32_t method = 0;        // 0 unknown/store, 1 zstd, 2 lzma2, 8 deflate
    };

    enum class ViewMode { Compress, Browse };

    struct ProgressSnapshot {
        double fraction = 0.0;
        std::uint64_t done_bytes = 0;
        std::uint64_t total_bytes = 0;
        std::wstring phase;
        std::wstring current_file;
        bool finished = false;
        bool ok = false;
        bool cancelled = false;
        std::wstring error;
        double elapsed_seconds = 0.0;
    };

    enum class JobMode { None, Compress, Extract, ExtractSelected, Test };

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint(HDC target = nullptr);  // nullptr = normal WM_PAINT path
    void rebuild_fonts();
    void apply_theme_mode(bool refresh_system = false);
    void sync_ui_scale(const RECT* suggested, bool recenter);
    // Native small file-type icons (SHGetFileInfoW), cached by extension /
    // "<dir>" / actual path for special folders. The cache holds icons at
    // the current DPI size only and is cleared on DPI/theme change and at
    // destruction (DestroyIcon per entry).
    void clear_icon_cache();
    HICON icon_for_name(const std::wstring& name, bool is_dir);
    HICON icon_for_path(const std::wstring& path, bool is_dir);

    struct Layout {
        // Custom Win11 title strip (Mica wash + caption buttons).
        RECT title_strip{};
        RECT title_icon{};
        RECT title_text{};
        RECT caption_min{};
        RECT caption_max{};
        RECT caption_close{};
        RECT header_icon{};
        RECT header_title{};
        RECT header_subtitle{};
        RECT btn_more{};  // Win11 overflow "…" button at the command bar right
        RECT btn_add_folder{};  // Compress mode: Add folder…
        // Command bar (icon + label actions, real actions only).
        // Compress mode: btn_add_files | btn_extract | btn_test | btn_clear |
        // btn_compress. Browse mode reuses the same slots:
        // btn_add_files = Close archive, btn_extract = Extract all,
        // btn_extract_to = Extract to folder…, btn_extract_selected =
        // Extract selected, btn_test = Test.
        RECT btn_add_files{};
        RECT btn_extract{};
        RECT btn_extract_to{};
        RECT btn_extract_selected{};
        RECT btn_test{};
        RECT btn_clear{};
        RECT btn_compress{};
        // Address/address row under the title strip.
        RECT path_bar{};
        RECT btn_up{};  // browse only: back to the parent folder level
        RECT list_card{};
        RECT col_header{};
        RECT rows_area{};
        RECT list_hint{};
        RECT profile_card{};
        RECT options_title{};
        RECT profile_label{};
        RECT profile_seg{};      // segmented container background
        RECT profile_btn[5]{};   // segments inside profile_seg
        RECT fmt_label{};
        RECT fmt_seg{};          // segmented container background
        RECT btn_fmt_lcp{};
        RECT btn_fmt_zip{};
        RECT output_label{};
        RECT output_text{};
        RECT extract_label{};
        RECT extract_text{};
        RECT progress_card{};
        RECT progress_title{};
        RECT btn_cancel{};
        RECT progress_bar{};
        RECT progress_text{};
        RECT progress_file{};
        RECT status_text{};
        RECT summary_text{};
        RECT output_field{};
        RECT summary_box{};
        RECT status_bar{};
        // Table column anchors (logical px, relative to the list card); shared by
        // paint and hit-testing so drawn rows and clickable rows never drift.
        int col_checkbox_x = 0;
        int col_icon_x = 0;
        int col_name_l = 0, col_name_r = 0;
        int col_size_l = 0, col_size_r = 0;
        int col_packed_l = 0, col_packed_r = 0;
        int col_type_l = 0, col_type_r = 0;
        int col_mod_l = 0, col_mod_r = 0;
        int col_crc_l = 0, col_crc_r = 0;
        int col_remove_l = 0, col_remove_r = 0;
        // Resizable columns + pane splitter (logical px). col_l/col_r/col_vis are
        // indexed [0 Name, 1 Size, 2 Packed, 3 Type, 4 Modified, 5 CRC32]; hidden or
        // mode-inapplicable columns carry 0/0. Paint and hit-testing share these,
        // exactly like the legacy anchors above (kept in sync for other readers).
        RECT splitter{};
        RECT scrollbar_v{};  // reserved vertical scrollbar track (never covers cells)
        RECT scrollbar_h{};  // horizontal scrollbar strip under the rows
        int cols_view_l = 0;  // first x of the scrolling column viewport (logical)
        int cols_view_r = 0;  // right x of the column viewport (logical)
        int cols_total_w = 0; // sum of explicit column widths + gaps (logical)
        int hscroll_offset = 0;
        int hscroll_max = 0;
        int col_l[6]{};
        int col_r[6]{};
        bool col_vis[6]{};
    };
    friend LRESULT CALLBACK compress_dialog_wndproc(HWND, UINT, WPARAM, LPARAM);
    Layout layout() const;
    RECT row_rect(int visible_index) const;
    RECT row_remove_rect(int visible_index) const;
    int visible_row_count() const;
    int row_at(POINT pt) const;  // active-list index (folder view or browse), or -1

    // Folder browsing (WinRAR model): current_dir_ lists on-disk rows in
    // folder_rows_; items_ is the independent staging set for compress.
    enum class FolderRowKind { Up, Folder, File, Archive };
    struct FolderRow {
        FolderRowKind kind = FolderRowKind::File;
        std::wstring path;      // full path (parent dir for Up)
        std::wstring name;      // display name (".." for Up)
        std::uint64_t size = 0;
        std::wstring modified;
        std::int64_t modified_unix = 0;
        bool is_archive = false;
    };
    enum class SortKey { Name, Size, Date, Type };
    // Editable address field state (Explorer-style click-to-edit path).
    bool path_edit_active_ = false;
    std::wstring path_edit_text_;
    std::wstring current_dir_;
    std::vector<FolderRow> folder_rows_;
    int folder_selected_ = -1;  // focus/anchor row (last plain-activated row)
    int folder_anchor_ = -1;    // Shift-range anchor row (view index)
    // Explorer/WinRAR selection set, parallel to folder_rows_. Staging
    // (items_) is separate state touched only by checkbox clicks, Space,
    // and "Add files to archive" — row clicks never stage.
    std::vector<char> folder_selected_flags_;
    bool folder_row_selected(int row) const;
    bool folder_has_selection() const;
    void folder_select_only(int row);
    void folder_select_range(int lo, int hi, bool clear_first);
    int folder_target_row() const;  // first selected row, else the focus row
    std::vector<std::wstring> folder_selection_paths() const;  // non-Up selected
    void stage_folder_selection();  // add selected (or focus) rows to items_
    RECT row_checkbox_rect(int row) const;  // staging checkbox of an active row
    int nearest_row_at(POINT pt) const;     // row clamped into the rows area
    std::vector<int> browse_entries_for_row(int row) const;
    void folder_activate_row(int row);  // double-click/Enter semantics (folder)
    void browse_activate_row(int row);  // double-click/Enter semantics (browse)
    void browse_select_only(int row);
    SortKey sort_key_ = SortKey::Name;
    bool sort_ascending_ = true;
    struct PathSegment { RECT rect{}; std::wstring target; std::wstring label; };
    std::vector<PathSegment> path_segments() const;
    bool folder_at_root() const;
    void refresh_folder_view();
    void navigate_folder(const std::wstring& dir);
    void folder_go_up();
    bool row_is_staged(const std::wstring& path) const;
    int staged_index_of(const std::wstring& path) const;
    void toggle_staged_row(int row);
    void ensure_staged_row(int row);
    std::wstring folder_summary_text() const;
    void show_context_menu(POINT pt);
    void show_header_menu(POINT pt);
    void reset_columns_default();
    void auto_fit_column(int col);
    void auto_fit_all_columns();
    void set_hscroll_from_x(int px, const Layout& lay);
    int header_divider_at(POINT pt) const;  // column index left of divider, or -1
    bool splitter_at(POINT pt) const;
    void ctx_select_all();
    void ctx_copy_files();
    void ctx_copy_names();
    void ctx_add_to_archive();
    void ctx_view_file();
    void ctx_run();
    void ctx_delete_selection();
    bool copy_text_to_clipboard(const std::wstring& text);
    bool copy_files_to_clipboard(const std::vector<std::wstring>& paths);
    bool extract_selected_to_temp(std::vector<std::wstring>& top_paths);
    // Extract the given archive entries into a fresh unique temp folder and
    // return each entry's exact extracted path (file or directory).
    bool extract_names_to_temp(const std::vector<std::wstring>& names,
                               std::wstring* temp_dir_out,
                               std::vector<std::wstring>& exact_paths);
    // Open a disk file/folder with the shell default verb ("open"). Harness
    // seam / DEV fail-closed guard: never launches a real app in tests/DEV.
    bool shell_open(const std::wstring& path);
    void cancel_pointer_drag();
    bool browse_mode() const { return mode_ == ViewMode::Browse; }
    int active_count() const;
    int& active_scroll();
    int active_scroll() const;

    // Browse mode: open one archive in the entry table (compress list stays
    // intact underneath), close it back to the compress list, and run the
    // browse-mode extraction actions.
    bool open_archive(const std::wstring& archive);
    void close_browse();
    // Folder navigation inside an open archive (WinRAR-style levels):
    // browse_view_* is the current level's rows over browse_entries_.
    void refresh_browse_view();
    void browse_go_up();
    void browse_descend(const std::wstring& segment);
    std::vector<std::wstring> selected_entry_names() const;
    std::wstring browse_extract_all_dest() const;  // parent dir + archive stem folder
    void start_extract_all_browse();
    void start_extract_to_folder();
    void start_extract_selected_browse();
    void start_drag_out();  // extract selected to temp, then DoDragDrop

    void pick_and_add_files();
    void add_paths(const std::vector<std::wstring>& paths);
    void remove_item(int index);
    void clear_items();
    std::wstring derived_archive_path() const;
    std::wstring effective_format_ext() const;  // format_ext_ or .lcp/.zip by use_zip_
    std::wstring archive_path_for_extract() const;
    std::wstring extract_dest_for(const std::wstring& archive) const;
    void start_compress();
    // WinRAR-style "Add to archive" dialog (archive name, format, profile).
    bool show_compress_dialog();
    void show_overflow_menu(POINT pt);
    void start_extract(const std::wstring& archive);
    void start_extract_to(const std::wstring& archive, const std::wstring& dest,
                          JobMode mode,
                          const std::vector<std::wstring>& entry_names);
    void start_test();
    std::wstring selected_archive_path() const;
    void start_job(JobMode mode, const std::vector<std::wstring>& inputs,
                   const lc::JobOptions& opts,
                   const std::vector<std::wstring>& entry_names = {});
    void run_job(JobMode mode, const std::vector<std::wstring>& inputs,
                 lc::JobOptions opts,
                 const std::vector<std::wstring>& entry_names);
    void on_job_done();
    void set_status(const std::wstring& text, bool error);
    void load_config();
    void save_config() const;
    void update_window_placement();
    void restore_window_placement();
    std::wstring fit_text(const std::wstring& text, int max_width_px,
                          const UiFont& font);

    HWND hwnd_ = nullptr;
    Theme theme_;
    Canvas canvas_;
    int dpi_ = 96;
    int monitor_dpi_ = 96;
    HMONITOR last_monitor_ = nullptr;
    bool adjusting_window_ = false;
    lc::placement::WindowPlacement window_placement_;

    UiFont font_title_;    // page title: 22 semibold
    UiFont font_section_;  // card title: 13 semibold
    UiFont font_eyebrow_;  // eyebrow labels: 11 semibold, secondary color
    UiFont font_label_;    // control labels / row names: 12 regular
    UiFont font_small_;    // hints / metadata: 11 regular, secondary color
    UiFont font_status_;   // values + live status: 12 semibold
    UiFont font_button_;   // button labels: 12 semibold
    UiFont font_control_;  // compact control labels: 12 regular
    UiFont font_icon_;     // Segoe Fluent glyphs (toolbar/rows/path): 16 regular
    UiFont font_icon_small_;  // 12 Fluent glyphs: checks, chevrons, remove chips
    UiFont font_icon_large_;  // 28 Fluent glyphs: empty state

    HICON icon_ = nullptr;  // resource 101 (class/window icons + header)

    std::vector<ListItem> items_;
    int selected_index_ = -1;
    int scroll_offset_ = 0;
    POINT hover_pt_{-1, -1};
    int hover_row_ = -1;  // active-list row under the mouse, or -1
    int caption_pressed_ = -1;  // 0 min, 1 max, 2 close while mouse captured
    bool window_active_ = true;
    bool has_focus_ = false;  // WM_SETFOCUS/WM_KILLFOCUS: drives selection colours
    std::map<std::wstring, HICON> icon_cache_;

    // Browse mode state. items_ (the compress list) is preserved untouched
    // while an archive is open so Close returns to it exactly as it was.
    ViewMode mode_ = ViewMode::Compress;
    std::wstring browse_archive_;
    std::vector<EntryItem> browse_entries_;
    std::vector<char> browse_selected_;   // parallel to browse_entries_
    int browse_anchor_ = -1;              // shift-range anchor row (view row)
    int browse_scroll_ = 0;
    // Current folder level inside the archive ("" = root, else "a/b/").
    std::wstring browse_prefix_;
    std::vector<int> browse_view_entries_;        // entry index, -1 = folder row
    std::vector<std::wstring> browse_view_names_; // display segment per row
    std::vector<char> browse_view_is_dir_;

    // Drag-out (browse only): a press on a selected row arms the drag; past
    // ~6 logical px of movement the selected entries are extracted to a
    // temp folder and offered to Explorer via DoDragDrop.
    bool drag_armed_ = false;
    POINT drag_start_pt_{-1, -1};
    // Rubber-band selection drag (both views): a press on empty area or an
    // unselected row, then movement across rows. Selection follows the
    // drag row-by-row; the band outline is painted in paint().
    bool drag_select_active_ = false;
    bool drag_select_add_ = false;  // Ctrl held at drag start: keep prior selection
    int drag_select_anchor_ = -1;
    std::vector<char> drag_select_before_;

    // Column widths are logical px (index: Name, Size, Packed, Type, Modified,
    // CRC32); the last visible column absorbs spare pane width in layout() so
    // custom column positions are respected. split_left_ is the persisted
    // left-pane width in logical px
    // (0 = default split).
    static constexpr int kColCount = 6;
    int col_width_[kColCount] = {162, 76, 76, 92, 104, 56};
    bool col_visible_[kColCount] = {true, true, true, true, true, true};
    int col_order_[kColCount] = {0, 1, 2, 3, 4, 5};  // display order by column id
    // Header drag-to-reorder state (press on label, ~4px threshold, then drop).
    int col_header_drag_id_ = -1;
    bool col_header_dragging_ = false;
    POINT col_header_drag_start_{-1, -1};
    int col_header_insert_x_ = -1;  // logical insertion boundary x while dragging
    int split_left_ = 0;
    int col_drag_index_ = -1;  // column left of the dragged header divider
    int col_drag_next_ = -1;
    int col_drag_start_x_ = 0;
    int col_drag_start_w_ = 0;
    int col_drag_next_start_w_ = 0;  // displayed width of last column at drag start
    int col_drag_disp_left_ = 0;     // displayed width of dragged column at drag start
    int hscroll_offset_ = 0;         // horizontal column scroll (logical px)
    bool hscroll_drag_ = false;
    // Windowless harness seam: when non-empty, layout() uses this logical
    // client size instead of GetClientRect(nullptr).
    SIZE test_client_size_{0, 0};
    bool splitter_drag_ = false;
    int splitter_start_x_ = 0;
    int splitter_start_left_ = 0;
    int hover_col_divider_ = -1;
    bool hover_splitter_ = false;

    int profile_index_ = 2;  // Default
    bool use_zip_ = false;
    std::wstring format_ext_;  // chosen output extension; empty = .lcp/.zip by use_zip_
    std::wstring output_dir_;
    std::wstring compress_output_override_;  // set by the compress dialog

    std::wstring status_text_ = L"Ready";
    bool status_is_error_ = false;

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_requested_{false};
    bool close_requested_ = false;
    JobMode job_mode_ = JobMode::None;
    std::wstring job_archive_path_;
    std::wstring job_dest_dir_;  // extract destination (for the done status)
    std::uint64_t job_input_bytes_ = 0;
    mutable std::mutex progress_mutex_;
    ProgressSnapshot progress_;
    // Harness seam: injects a deterministic fake progress sink for extraction
    // jobs so windowless tests never create the real native dialog.
    std::function<std::unique_ptr<lc::ui::ProgressDialogSink>()> progress_sink_factory_;
    // Harness seam: records/replaces ShellExecute for activation tests.
    std::function<bool(const std::wstring& verb, const std::wstring& path)>
        shell_execute_seam_;
    // Native extraction progress dialog (UI-thread owned; pumped by timer /
    // WM_APP_PROGRESS while the worker extracts).
    std::unique_ptr<lc::ui::ExtractionProgressSession> extract_progress_;
};
