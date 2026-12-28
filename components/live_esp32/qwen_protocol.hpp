#pragma once
// Pure helpers for the Bailian Qwen Omni Realtime transport, kept free of
// ESP-IDF headers so host tests can cover them.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace ningning {
inline std::string build_realtime_uri(const char *endpoint,
                                      const char *model) {
  std::string uri = endpoint ? endpoint : "";
  uri += (uri.find('?') == std::string::npos ? "?model=" : "&model=");
  uri += model ? model : "";
  return uri;
}
// 24 kHz -> 16 kHz (3:2) linear interpolation. in_samples must be a
// multiple of 3; writes in_samples * 2 / 3 samples.
inline void downsample_24k_to_16k(const int16_t *in, size_t in_samples,
                                  int16_t *out) {
  size_t out_samples = in_samples * 2 / 3;
  for (size_t i = 0; i < out_samples; ++i) {
    size_t pos = i * 3;
    int32_t a = in[pos / 2];
    int32_t b = in[std::min(pos / 2 + 1, in_samples - 1)];
    out[i] = static_cast<int16_t>(a + (b - a) * static_cast<int32_t>(pos % 2) / 2);
  }
}
} // namespace ningning
