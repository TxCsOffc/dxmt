#pragma once
/* debugging: after C:\\highball\\dump-sync.now appears, every queue and fence operation is logged for a short while, in
   the order of the game's calls, and then written to C:\\highball\\synctrace.txt (about 8 frames) */
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

namespace dxmt {

class SyncTrace {
public:
  static SyncTrace &
  get() {
    static SyncTrace instance;
    return instance;
  }

  bool
  active() const {
    return active_.load(std::memory_order_relaxed);
  }

  void
  line(const std::string &text) {
    if (!active())
      return;
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    std::lock_guard<std::mutex> lock(mu_);
    if (!active_)
      return;
    char head[48];
    snprintf(head, sizeof head, "%9.3f ms t%04lx ", double(now.QuadPart - start_) * 1e3 / double(f.QuadPart), GetCurrentThreadId());
    text_ += head + text + "\n";
  }

  /* called at every Present */
  void
  frame() {
    if (active()) {
      line("==== Present");
      std::lock_guard<std::mutex> lock(mu_);
      if (++frames_ < 8)
        return;
      active_ = false;
      if (FILE *f = fopen("C:\\highball\\synctrace.txt", "w")) {
        fputs(text_.c_str(), f);
        fclose(f);
      }
      text_.clear();
      return;
    }
    if ((++presents_ & 15) || GetFileAttributesA("C:\\highball\\dump-sync.now") == INVALID_FILE_ATTRIBUTES)
      return;
    DeleteFileA("C:\\highball\\dump-sync.now");
    std::lock_guard<std::mutex> lock(mu_);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    start_ = now.QuadPart;
    frames_ = 0;
    active_ = true;
  }

private:
  std::atomic<bool> active_{false};
  std::mutex mu_;
  std::string text_;
  int64_t start_ = 0;
  uint32_t frames_ = 0;
  std::atomic<uint32_t> presents_{0};
};

} // namespace dxmt
