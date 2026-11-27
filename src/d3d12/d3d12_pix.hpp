#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace dxmt {

/* Name of a PIX event or marker as passed to ID3D12GraphicsCommandList/ID3D12CommandQueue
 * SetMarker/BeginEvent:
 *  - Metadata 0 (WINPIX_EVENT_UNICODE_VERSION): a UTF-16 string
 *  - Metadata 1 (WINPIX_EVENT_ANSI_VERSION): an ANSI string
 *  - Metadata 2 (WINPIX_EVENT_PIX3BLOB_VERSION): PIX3 encoded event: 64-bit words
 *    [event info][color][string info] followed by the string, 8 bytes per word;
 *    the string info word says whether it is ANSI (bit 53) or UTF-16. */
inline std::string
DecodePixEventName(unsigned metadata, const void *data, unsigned size) {
  std::string out;
  if (!data || !size)
    return out;
  auto from_wide = [&](const uint16_t *w, size_t n) {
    for (size_t i = 0; i < n && w[i]; i++)
      out.push_back(w[i] < 0x80 ? char(w[i]) : '?');
  };
  auto from_ansi = [&](const char *a, size_t n) {
    for (size_t i = 0; i < n && a[i]; i++)
      out.push_back(a[i]);
  };
  if (metadata == 0) {
    from_wide(static_cast<const uint16_t *>(data), size / 2);
  } else if (metadata == 1) {
    from_ansi(static_cast<const char *>(data), size);
  } else if (metadata == 2 && size >= 3 * sizeof(uint64_t)) {
    auto words = static_cast<const uint64_t *>(data);
    uint64_t string_info = words[2];
    bool is_ansi = (string_info >> 53) & 1;
    auto str = reinterpret_cast<const char *>(words + 3);
    size_t n = size - 3 * sizeof(uint64_t);
    if (is_ansi)
      from_ansi(str, n);
    else
      from_wide(reinterpret_cast<const uint16_t *>(str), n / 2);
  }
  if (out.size() > 120)
    out.resize(120);
  return out;
}

} // namespace dxmt
