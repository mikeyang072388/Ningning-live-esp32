#include "qwen_protocol.hpp"
#include <cassert>
#include <cstring>
#include <iostream>

int main() {
  assert(ningning::build_realtime_uri(
             "wss://dashscope.aliyuncs.com/api-ws/v1/realtime",
             "qwen3.8-omni-flash-realtime") ==
         "wss://dashscope.aliyuncs.com/api-ws/v1/realtime?model="
         "qwen3.8-omni-flash-realtime");
  assert(ningning::build_realtime_uri("wss://example.test/ws?x=1", "m") ==
         "wss://example.test/ws?x=1&model=m");
  // Constant signal survives downsampling unchanged.
  int16_t in[480];
  int16_t out[320];
  for (auto &s : in)
    s = 1234;
  ningning::downsample_24k_to_16k(in, 480, out);
  for (auto s : out)
    assert(s == 1234);
  // Ramp: endpoints and monotonicity preserved.
  for (size_t i = 0; i < 480; ++i)
    in[i] = static_cast<int16_t>(i);
  ningning::downsample_24k_to_16k(in, 480, out);
  assert(out[0] == 0);
  for (size_t i = 1; i < 320; ++i)
    assert(out[i] >= out[i - 1]);
  std::cout << "qwen_protocol tests pass\n";
  return 0;
}
