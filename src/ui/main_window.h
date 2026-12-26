// SPDX-License-Identifier: MIT
#pragma once

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gfx.h"
#include "lc_api.h"
#include "text.h"
#include "theme.h"

class MainWindow {
public:
    static constexpr wchar_t kClassName[] = L"LightCompressor.MainWindow";
    static constexpr int kLogicalWidth = 1024;
    static constexpr int kLogicalHeight = 640;

    bool create(HINSTANCE instance);
    HWND hwnd() const { return hwnd_; }
    void show(int cmd_show);
    // Paths passed on the command line (file association "open") are added
    // to the list before the window is shown.
    void add_initial_paths(const std::vector<std::wstring>& paths);

private:
    static constexpr UINT WM_APP_PROGRESS = WM_APP + 1;
    static constexpr UINT WM_APP_JOB_DONE = WM_APP + 2;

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
    void apply_theme_mode();

    struct Layout {
        RECT header_icon{};
        RECT header_title{};
        RECT header_subtitle{};
        RECT btn_gear{};  // Segoe Fluent settings glyph (U+E713), header right
        // Toolbar row (WinRAR-style labeled buttons, real actions only).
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
        // Menu bar items (WinRAR-style File/Commands/Tools/Options/Help).
        RECT menu_items[5]{};
        // Read-only address/path bar under the toolbar.
        RECT path_bar{};
        RECT btn_up{};  // browse only: back to the parent folder level
        RECT list_card{};
        RECT col_header{};
        RECT rows_area{};
        RECT list_hint{};
        RECT profile_card{};
        RECT options_title{};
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
    };
    friend LRESULT CALLBACK compress_dialog_wndproc(HWND, UINT, WPARAM, LPARAM);
    Layout layout() const;
    RECT row_rect(int visible_index) const;
    RECT row_remove_rect(int visible_index) const;
    int visible_row_count() const;
    int row_at(POINT pt) const;  // active-list index (compress or browse), or -1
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
    void show_main_menu(int index, POINT pt);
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
    std::wstring fit_text(const std::wstring& text, int max_width_px,
                          const UiFont& font);

    HWND hwnd_ = nullptr;
    Theme theme_;
    Canvas canvas_;
    int dpi_ = 96;

    UiFont font_title_;    // page title: 22 semibold
    UiFont font_section_;  // card title: 13 semibold
    UiFont font_eyebrow_;  // eyebrow labels: 11 semibold, secondary color
    UiFont font_label_;    // control labels / row names: 12 regular
    UiFont font_small_;    // hints / metadata: 11 regular, secondary color
    UiFont font_status_;   // values + live status: 12 semibold
    UiFont font_button_;   // button labels: 12 semibold
    UiFont font_icon_;     // Segoe Fluent glyphs (toolbar/rows/path): 16 regular

    HICON icon_ = nullptr;  // resource 101 (class/window icons + header)

    std::vector<ListItem> items_;
    int selected_index_ = -1;
    int scroll_offset_ = 0;
    POINT hover_pt_{-1, -1};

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
};
