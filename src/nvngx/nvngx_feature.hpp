#pragma once
#include "nvngx.hpp"
#include <cstdint>

namespace dxmt {

struct CommonFeature {
  unsigned int handle;
  NVNGX_FEATURE feature;
};

struct DLSSGFeature : CommonFeature {
  uint32_t width;
  uint32_t height;
  long long last_counter;
};

struct DLSSFeature : CommonFeature {
  uint32_t width;
  uint32_t height;
  uint32_t target_width;
  uint32_t target_height;
  int quality;
  int flag;
  int enable_output_subrects;
  bool evaluated = false; /* a new feature starts without history, whatever the cached scaler still holds */
};

struct DLSSDFeature : CommonFeature {
  uint32_t width;
  uint32_t height;
  uint32_t target_width;
  uint32_t target_height;
  int quality;
  int flag;
};

}