#pragma once
/* Debug counters, printed every ~5 s from Present when DXMT_DEBUG_PSO_FILE is set. */
#include <atomic>
#include <cstdint>
namespace dxmt::dbgstats {
inline std::atomic<int64_t> residency_live{0}, residency_commits{0};
inline std::atomic<int64_t> encoders{0}, render_passes{0}, compute_passes{0}, blit_passes{0}, exec_lists{0}, merged_clears{0};
inline std::atomic<int64_t> icbs{0}, native_indirect{0}, pso_variants{0}, textures_live{0}, buffers_live{0};
inline std::atomic<int64_t> draws{0}, dispatches{0}, views_created{0};
inline std::atomic<int64_t> timestamp_samples{0}, timestamp_resolves{0}, timestamp_splits{0};
} // namespace dxmt::dbgstats
