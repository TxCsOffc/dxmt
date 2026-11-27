#pragma once
/* Settings that can change while the game runs, for A/B comparisons without restarting it: C:\highball\live.txt,
   "key value" per line, re-read at most every half second. Unknown keys and a missing file give the defaults. */
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace dxmt {

class LiveConfig {
public:
  static LiveConfig &
  get() {
    static LiveConfig instance;
    return instance;
  }

  float
  value(const char *key, float def) {
    poll();
    std::lock_guard<std::mutex> lock(mu_);
    auto it = values_.find(key);
    return it == values_.end() ? def : it->second;
  }

private:
  void
  poll() {
    uint64_t now = GetTickCount64(), last = last_.load(std::memory_order_relaxed);
    if (now - last < 500 || !last_.compare_exchange_strong(last, now))
      return;
    WIN32_FILE_ATTRIBUTE_DATA attr;
    std::map<std::string, float> v;
    if (GetFileAttributesExA("C:\\highball\\live.txt", GetFileExInfoStandard, &attr)) {
      uint64_t stamp = (uint64_t(attr.ftLastWriteTime.dwHighDateTime) << 32) | attr.ftLastWriteTime.dwLowDateTime;
      if (stamp == stamp_)
        return;
      stamp_ = stamp;
      if (FILE *f = fopen("C:\\highball\\live.txt", "r")) {
        char line[256], key[128];
        float val;
        while (fgets(line, sizeof(line), f))
          if (sscanf(line, "%127s %f", key, &val) == 2 && key[0] != '#')
            v[key] = val;
        fclose(f);
      }
    } else if (stamp_ == 0) {
      return;
    } else {
      stamp_ = 0;
    }
    std::lock_guard<std::mutex> lock(mu_);
    values_.swap(v);
  }

  std::mutex mu_;
  std::map<std::string, float> values_;
  std::atomic<uint64_t> last_{0};
  uint64_t stamp_ = 0;
};

} // namespace dxmt
