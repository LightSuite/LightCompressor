// SPDX-License-Identifier: MIT
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#ifdef __CRT_UUID_DECL
// MinGW-w64's shlobj.h declares IProgressDialog without the __uuidof
// specialization that IID_PPV_ARGS needs.
__CRT_UUID_DECL(IProgressDialog, 0xebbc7c04, 0x315e, 0x11d2, 0xb6, 0x2f, 0x00, 0x60, 0x97,
                0xdf, 0x5b, 0xd4)
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace lc::ui {

inline std::wstring progress_basename(const std::wstring& path)
{
    const std::size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

inline std::wstring progress_extract_title(const std::wstring& archive_path)
{
    return L"Extracting " + progress_basename(archive_path);
}

inline std::wstring progress_archive_title(const std::wstring& target_path)
{
    return L"Creating archive " + progress_basename(target_path);
}

// Deterministic seam over the native Windows IProgressDialog operations.
// Production uses NativeProgressDialogSink on the calling UI thread; tests
// inject a fake sink and never create a real dialog.
class ProgressDialogSink {
public:
    virtual ~ProgressDialogSink() = default;
    virtual bool start(HWND owner, const std::wstring& title) = 0;
    virtual void set_line(const std::wstring& line) = 0;
    virtual void set_progress64(std::uint64_t done, std::uint64_t total) = 0;
    virtual bool has_user_cancelled() = 0;
    virtual void stop() = 0;
};

// Real IProgressDialog wrapper. The caller's UI thread must have COM
// initialized (STA) and must keep pumping messages while the dialog is open;
// every method here runs on that same UI thread.
class NativeProgressDialogSink final : public ProgressDialogSink {
public:
    NativeProgressDialogSink() = default;
    ~NativeProgressDialogSink() override { stop(); }
    NativeProgressDialogSink(const NativeProgressDialogSink&) = delete;
    NativeProgressDialogSink& operator=(const NativeProgressDialogSink&) = delete;

    bool start(HWND owner, const std::wstring& title) override
    {
        if (started_)
            return true;
        IProgressDialog* dlg = nullptr;
        const HRESULT hr =
            CoCreateInstance(CLSID_ProgressDialog, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&dlg));
        if (FAILED(hr) || !dlg)
            return false;
        dlg->SetTitle(title.c_str());
        if (FAILED(dlg->StartProgressDialog(owner, nullptr,
                                            PROGDLG_NORMAL | PROGDLG_AUTOTIME, nullptr))) {
            dlg->Release();
            return false;
        }
        dlg_ = dlg;
        started_ = true;
        return true;
    }
    void set_line(const std::wstring& line) override
    {
        if (started_ && dlg_)
            dlg_->SetLine(1, line.c_str(), TRUE, nullptr);
    }
    void set_progress64(std::uint64_t done, std::uint64_t total) override
    {
        if (started_ && dlg_)
            dlg_->SetProgress64(static_cast<ULONGLONG>(done), static_cast<ULONGLONG>(total));
    }
    bool has_user_cancelled() override
    {
        return started_ && dlg_ && dlg_->HasUserCancelled() != FALSE;
    }
    void stop() override
    {
        if (dlg_) {
            if (started_)
                dlg_->StopProgressDialog();
            dlg_->Release();
            dlg_ = nullptr;
        }
        started_ = false;
    }

private:
    IProgressDialog* dlg_ = nullptr;
    bool started_ = false;
};

// Owns a progress dialog for one extraction/creation job. start(), pump()
// and finish() are called on the UI/main thread (owner HWND's thread); the
// worker calls report() from the extraction/compression loop and checks
// cancelled(). pump() applies the latest update to the dialog and polls
// HasUserCancelled(), so long operations stay responsive without any
// cross-thread COM calls or secondary dialog threads.
class ExtractionProgressSession {
public:
    ExtractionProgressSession() = default;
    explicit ExtractionProgressSession(std::unique_ptr<ProgressDialogSink> fake_sink)
        : sink_(std::move(fake_sink)), fake_mode_(sink_ != nullptr)
    {
    }
    ~ExtractionProgressSession() { finish(); }
    ExtractionProgressSession(const ExtractionProgressSession&) = delete;
    ExtractionProgressSession& operator=(const ExtractionProgressSession&) = delete;

    bool start(HWND owner, const std::wstring& title)
    {
        if (started_)
            return attached_;
        started_ = true;
        cancelled_.store(false);
        if (!fake_mode_)
            sink_ = std::make_unique<NativeProgressDialogSink>();
        attached_ = sink_ && sink_->start(owner, title);
        return attached_;
    }

    // Called from the extraction/compression progress callback (worker thread).
    void report(const std::wstring& current_file, std::uint64_t done_bytes,
                std::uint64_t total_bytes)
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_.current_file = current_file;
        pending_.done = done_bytes;
        pending_.total = total_bytes;
        pending_.valid = true;
    }

    bool cancelled() const { return cancelled_.load(); }

    // Called on the UI thread whenever progress messages/timers fire.
    void pump()
    {
        if (!started_ || !attached_ || !sink_)
            return;
        Snapshot snap;
        bool has = false;
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            if (pending_.valid) {
                snap = pending_;
                pending_.valid = false;
                has = true;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        bool line_changed = false;
        if (has) {
            if (!snap.current_file.empty() && snap.current_file != last_line_) {
                sink_->set_line(snap.current_file);
                last_line_ = snap.current_file;
                line_changed = true;
            }
            const bool changed =
                !have_progress_ || snap.done != last_done_ || snap.total != last_total_;
            const auto interval =
                fake_mode_ ? std::chrono::milliseconds(0) : std::chrono::milliseconds(35);
            if (changed && (line_changed || !have_progress_ ||
                            now - last_progress_time_ >= interval)) {
                std::uint64_t done = snap.done;
                if (snap.total > 0 && done > snap.total)
                    done = snap.total;
                sink_->set_progress64(done, snap.total);
                last_done_ = snap.done;
                last_total_ = snap.total;
                have_progress_ = true;
                last_progress_time_ = now;
            }
        }
        if (sink_->has_user_cancelled())
            cancelled_.store(true);
    }

    // Always stops the native dialog and releases the COM interface.
    void finish()
    {
        if (!started_)
            return;
        pump();
        // Final flush of the last latched byte count.
        Snapshot snap;
        bool has = false;
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            if (pending_.valid) {
                snap = pending_;
                pending_.valid = false;
                has = true;
            }
        }
        if (has && attached_ && sink_) {
            if (!snap.current_file.empty() && snap.current_file != last_line_) {
                sink_->set_line(snap.current_file);
                last_line_ = snap.current_file;
            }
            if (!have_progress_ || snap.done != last_done_ || snap.total != last_total_) {
                std::uint64_t done = snap.done;
                if (snap.total > 0 && done > snap.total)
                    done = snap.total;
                sink_->set_progress64(done, snap.total);
                last_done_ = snap.done;
                last_total_ = snap.total;
                have_progress_ = true;
            }
        }
        if (attached_ && sink_ && sink_->has_user_cancelled())
            cancelled_.store(true);
        if (sink_)
            sink_->stop();
        attached_ = false;
        started_ = false;
    }

private:
    struct Snapshot {
        bool valid = false;
        std::wstring current_file;
        std::uint64_t done = 0;
        std::uint64_t total = 0;
    };

    std::unique_ptr<ProgressDialogSink> sink_;
    bool fake_mode_ = false;
    bool started_ = false;
    bool attached_ = false;
    std::mutex pending_mutex_;
    Snapshot pending_;
    std::atomic<bool> cancelled_{false};
    std::wstring last_line_;
    std::uint64_t last_done_ = 0;
    std::uint64_t last_total_ = 0;
    bool have_progress_ = false;
    std::chrono::steady_clock::time_point last_progress_time_{};
};

// RAII COM STA scope for a UI/main thread that hosts IProgressDialog.
class ComStaScope {
public:
    ComStaScope()
    {
        const HRESULT hr =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        initialized_ = SUCCEEDED(hr);
    }
    ~ComStaScope()
    {
        if (initialized_)
            CoUninitialize();
    }
    ComStaScope(const ComStaScope&) = delete;
    ComStaScope& operator=(const ComStaScope&) = delete;

private:
    bool initialized_ = false;
};

} // namespace lc::ui
