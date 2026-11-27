#pragma once

#include "config/config.hpp"

namespace dxmt {

/**
 * \brief DXGI options
 *
 * Per-app options that control the
 * behaviour of some DXGI classes.
 */
struct DxgiOptions {
  DxgiOptions(const Config &config);

  /// Override PCI vendor and device IDs reported to the
  /// application. This may make apps think they are running
  /// on a different GPU than they do and behave differently.
  int32_t customVendorId;
  int32_t customDeviceId;
  std::string customDeviceDesc;
  bool forceSDR;

  /// Caps in bytes on the memory reported to the application, as DXVK's
  /// dxgi.maxDeviceMemory, dxgi.maxSharedMemory and dxgi.maxVideoMemoryBudget
  /// (given in MB; 0 means no cap).
  uint64_t maxDeviceMemory;
  uint64_t maxSharedMemory;
  uint64_t maxVideoMemoryBudget;
};

} // namespace dxmt