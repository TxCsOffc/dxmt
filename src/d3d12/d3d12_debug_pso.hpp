#pragma once

/* Debug aid: number graphics PSOs and skip draws of chosen ones at runtime.
 *
 * DXMT_DEBUG_PSO_FILE=C:\path\skip.txt enables it. Every PSO gets a sequential id that is
 * logged with its state at creation. The file is re-read (by mtime) at most twice a second;
 * each line is "N" or "A-B" (inclusive). Draws whose PSO id falls in a range are skipped.
 * DXMT_DEBUG_PSO_DUMP=C:\dir\ also writes each PSO's VS/PS bytecode as pso<id>_<stage>.bin. */

#include "log/log.hpp"
#include "util_env.hpp"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

namespace dxmt {

class DebugPsoFilter {
public:
  static DebugPsoFilter &
  get() {
    static DebugPsoFilter instance;
    return instance;
  }

  bool
  enabled() const {
    return !path_.empty();
  }

  uint32_t
  nextId() {
    return next_id_.fetch_add(1) + 1;
  }

  const std::string &
  dumpDir() const {
    return dump_dir_;
  }

  /* "tN" lines: log draws of PSO N (rate limited) */
  bool
  trace(uint32_t id) {
    if (!enabled() || !id)
      return false;
    auto *t = traces_.load(std::memory_order_acquire);
    if (!t)
      return false;
    for (auto v : *t)
      if (v == id) {
        uint32_t n = trace_count_.fetch_add(1);
        return n < 60 || (n % 2000) == 0;
      }
    return false;
  }

  /* "!icbbarrier", "!novariants", "!noindirect" lines toggle experiments at runtime */
  enum Flag : uint32_t { kIcbBarrier = 1, kNoVariants = 2, kNoNativeIndirect = 4 };
  bool
  flag(Flag f) const {
    return enabled() && (flags_.load(std::memory_order_relaxed) & f);
  }

  bool
  skip(uint32_t id) {
    if (!enabled() || !id)
      return false;
    poll();
    auto *ranges = ranges_.load(std::memory_order_acquire);
    if (!ranges)
      return false;
    for (auto &[a, b] : *ranges)
      if (id >= a && id <= b)
        return true;
    return false;
  }

private:
  DebugPsoFilter() {
    path_ = env::getEnvVar("DXMT_DEBUG_PSO_FILE");
    dump_dir_ = env::getEnvVar("DXMT_DEBUG_PSO_DUMP");
    if (!path_.empty())
      WARN("DebugPsoFilter: skip list ", path_);
  }

  void
  poll() {
    uint64_t now = GetTickCount64();
    uint64_t last = last_poll_.load(std::memory_order_relaxed);
    if (now - last < 500)
      return;
    if (!last_poll_.compare_exchange_strong(last, now))
      return;
    WIN32_FILE_ATTRIBUTE_DATA attr;
    if (!GetFileAttributesExA(path_.c_str(), GetFileExInfoStandard, &attr)) {
      if (ranges_.load())
        ranges_.store(nullptr, std::memory_order_release); // file removed: draw everything
      flags_.store(0);
      last_mtime_ = 0;
      return;
    }
    uint64_t mtime = (uint64_t(attr.ftLastWriteTime.dwHighDateTime) << 32) | attr.ftLastWriteTime.dwLowDateTime;
    if (mtime == last_mtime_)
      return;
    last_mtime_ = mtime;
    auto *list = new std::vector<std::pair<uint32_t, uint32_t>>(); // old lists are leaked on purpose
    auto *tlist = new std::vector<uint32_t>();
    uint32_t new_flags = 0;
    if (FILE *f = fopen(path_.c_str(), "r")) {
      char line[128];
      while (fgets(line, sizeof(line), f)) {
        unsigned a = 0, b = 0;
        if (line[0] == '!') {
          if (!strncmp(line + 1, "icbbarrier", 10))
            new_flags |= kIcbBarrier;
          else if (!strncmp(line + 1, "novariants", 10))
            new_flags |= kNoVariants;
          else if (!strncmp(line + 1, "noindirect", 10))
            new_flags |= kNoNativeIndirect;
          continue;
        }
        if (line[0] == 't') {
          if (sscanf(line + 1, "%u", &a) == 1)
            tlist->push_back(a);
          continue;
        }
        int n = sscanf(line, "%u-%u", &a, &b);
        if (n == 1)
          list->emplace_back(a, a);
        else if (n == 2)
          list->emplace_back(a, b);
      }
      fclose(f);
    }
    WARN("DebugPsoFilter: ", list->size(), " ranges, ", tlist->size(), " traces, flags ", new_flags);
    flags_.store(new_flags);
    trace_count_.store(0);
    traces_.store(tlist, std::memory_order_release);
    ranges_.store(list, std::memory_order_release);
  }

  std::string path_;
  std::string dump_dir_;
  std::atomic<uint32_t> next_id_{0};
  std::atomic<uint64_t> last_poll_{0};
  uint64_t last_mtime_ = 0;
  std::atomic<std::vector<std::pair<uint32_t, uint32_t>> *> ranges_{nullptr};
  std::atomic<std::vector<uint32_t> *> traces_{nullptr};
  std::atomic<uint32_t> trace_count_{0};
  std::atomic<uint32_t> flags_{0};
};

} // namespace dxmt
