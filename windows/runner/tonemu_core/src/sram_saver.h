// Port of the battery-save half of GameSession.java. libretro cores never write .srm themselves:
// the frontend reads retro_get_memory_data(RETRO_MEMORY_SAVE_RAM) and persists it. Every write goes
// through ONE worker thread so they cannot overlap or arrive out of order, is atomic (tmp + fsync +
// rename), skips identical data, and keeps "<name>.bak" at most every 5 minutes.
#pragma once
#include "file_util.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace tonemu {

class SramSaver {
public:
    explicit SramSaver(fs::path file) : file_(std::move(file)), worker_([this] { loop(); }) {}
    SramSaver(const SramSaver&) = delete;
    SramSaver& operator=(const SramSaver&) = delete;

    ~SramSaver() {
        { std::lock_guard<std::mutex> l(m_); stop_ = true; }
        cv_.notify_all();
        worker_.join(); // drains whatever is still queued first
    }

    /**
     * Hands the current SRAM to the writer. async=true (periodic flush / pause) never waits;
     * async=false (stop / quit) waits, bounded, so the save is on disk before the process ends.
     */
    void flush(const std::vector<uint8_t>& sram, bool async) {
        uint64_t ticket;
        {
            std::lock_guard<std::mutex> l(m_);
            if (!sram.empty() && sram != queuedSram_) { // queuedSram_ = newest submitted data (cleared if its write failed)
                queuedSram_ = sram;
                jobs_.push_back(sram);
                ++submitted_;
                cv_.notify_one();
            }
            ticket = submitted_;
        }
        if (async) return;
        std::unique_lock<std::mutex> l(m_);
        done_.wait_for(l, std::chrono::seconds(2), [&] { return completed_ >= ticket; });
    }

    const fs::path& file() const { return file_; }

    static fs::path backupOf(const fs::path& sram) { fs::path b = sram; b += ".bak"; return b; }
    static bool hasBackup(const fs::path& sram) {
        std::error_code ec; fs::path b = backupOf(sram);
        return fs::exists(b, ec) && fs::file_size(b, ec) > 0;
    }
    /** Rolls the battery save back to its backup (call BEFORE the game starts). */
    static bool restoreBackup(const fs::path& sram) {
        return hasBackup(sram) && copyFile(backupOf(sram), sram);
    }

private:
    void loop() {
        std::unique_lock<std::mutex> l(m_);
        for (;;) {
            cv_.wait(l, [&] { return stop_ || !jobs_.empty(); });
            if (jobs_.empty()) return; // stop_ and drained
            std::vector<uint8_t> data = std::move(jobs_.front());
            jobs_.pop_front();
            l.unlock();
            maybeBackup();
            bool ok = writeAtomically(file_, data);
            l.lock();
            if (ok) lastSram_ = std::move(data); else queuedSram_.clear(); // failed: retry next flush
            ++completed_;
            done_.notify_all();
        }
    }

    void maybeBackup() {
        std::error_code ec;
        auto now = std::chrono::steady_clock::now();
        if (!fs::exists(file_, ec) || fs::file_size(file_, ec) == 0) return;
        if (haveBackup_ && now - lastBackupAt_ < std::chrono::minutes(5)) return;
        if (copyFile(file_, backupOf(file_))) { lastBackupAt_ = now; haveBackup_ = true; }
    }

    fs::path file_;
    std::mutex m_;
    std::condition_variable cv_, done_;
    std::deque<std::vector<uint8_t>> jobs_;
    std::vector<uint8_t> lastSram_, queuedSram_;
    uint64_t submitted_ = 0, completed_ = 0;
    bool stop_ = false;
    bool haveBackup_ = false;                       // worker thread only
    std::chrono::steady_clock::time_point lastBackupAt_;
    std::thread worker_;                            // declared last: starts after the rest exists
};

} // namespace tonemu