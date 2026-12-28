// Streaming decoder for the realtime server's Ogg Opus output.
//
// The 24 kHz PCM16 path costs ~64 KB/s on the wire after base64, which exceeds
// what this board's 2.4 GHz link sustains. The server also accepts
// output_audio_format "opus": every response is a self-contained Ogg Opus
// stream (BOS/OpusHead page, OpusTags page, then 100 ms Opus packets at
// ~15 kbps). This file demuxes the Ogg pages itself and decodes each Opus
// packet straight to 24 kHz mono PCM16 for the existing playout path.
//
// Why not esp_audio_codec's Ogg simple decoder: its parser allocated ~44 KB
// of internal RAM when opened, which starved the TLS stack's hardware-AES DMA
// buffers and dropped the WebSocket. The direct Opus decoder keeps its state
// in PSRAM and leaves the internal heap almost untouched.
#include "Board.hpp"
#include "esp_audio_dec.h"
#include "esp_log.h"
#include "esp_opus_dec.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace board {
namespace {
constexpr const char *TAG = "Lcd4bOpus";
constexpr int kRate = 24000;
constexpr int kChannels = 1;
// 100 ms Opus frames are 2400 samples at 24 kHz. Encode the playout sink in
// 8192-sample blocks: the play queue's 128 entries then hold ~44 s of audio,
// enough for a burst-delivered response instead of only the old 6 s.
constexpr size_t kSinkBlock = 8192;
constexpr size_t kFrameBytesMax = 8192;

void *opus = nullptr;
bool decoder_open = false;
std::vector<uint8_t> pending; // Ogg bytes not yet forming a complete page
std::vector<uint8_t> packet;  // Ogg packet split over several segments/pages
std::vector<int16_t> pcm;     // decoded samples accumulated within one delta
uint8_t *frame_buffer = nullptr;
uint32_t packet_count = 0;
uint32_t stream_count = 0;

bool open_decoder() {
  if (decoder_open)
    return true;
  esp_opus_dec_cfg_t cfg = ESP_OPUS_DEC_CONFIG_DEFAULT();
  cfg.sample_rate = kRate;
  cfg.channel = kChannels;
  // Server packets carry 100 ms of audio (granule step 4800 at 48 kHz).
  cfg.frame_duration = ESP_OPUS_DEC_FRAME_DURATION_100_MS;
  cfg.self_delimited = false;
  cfg.enable_plc = true;
  if (esp_opus_dec_open(&cfg, sizeof(cfg), &opus) != ESP_AUDIO_ERR_OK ||
      !opus) {
    ESP_LOGE(TAG, "Opus decoder open failed");
    opus = nullptr;
    return false;
  }
  frame_buffer = static_cast<uint8_t *>(malloc(kFrameBytesMax));
  if (!frame_buffer) {
    ESP_LOGE(TAG, "no memory for decode frame");
    esp_opus_dec_close(opus);
    opus = nullptr;
    return false;
  }
  decoder_open = true;
  ESP_LOGI(TAG, "Opus decoder opened: %d Hz, %d ch, 100 ms frames", kRate,
           kChannels);
  return true;
}

void decode_packet(const uint8_t *data, size_t length) {
  if (!open_decoder())
    return;
  esp_audio_dec_in_raw_t raw{};
  raw.buffer = const_cast<uint8_t *>(data);
  raw.len = static_cast<uint32_t>(length);
  raw.consumed = 0;
  esp_audio_dec_out_frame_t frame{};
  frame.buffer = frame_buffer;
  frame.len = kFrameBytesMax;
  frame.needed_size = 0;
  esp_audio_dec_info_t info{};
  const esp_audio_err_t ret = esp_opus_dec_decode(opus, &raw, &frame, &info);
  if (ret != ESP_AUDIO_ERR_OK) {
    ESP_LOGW(TAG, "Opus decode failed: %d (packet %u bytes)", (int)ret,
             static_cast<unsigned>(length));
    return;
  }
  if (frame.decoded_size) {
    const auto *samples = reinterpret_cast<const int16_t *>(frame.buffer);
    pcm.insert(pcm.end(), samples, samples + frame.decoded_size / 2);
    ++packet_count;
  }
}

// Handle one completed Ogg packet (OpusHead, OpusTags, or an Opus audio frame).
void handle_packet(const uint8_t *data, size_t length) {
  if (length >= 8 && memcmp(data, "OpusHead", 8) == 0) {
    const unsigned channels = length > 9 ? data[9] : 0;
    const unsigned pre_skip =
        length > 11 ? static_cast<unsigned>(data[10] | (data[11] << 8)) : 0;
    ++stream_count;
    if (opus)
      esp_opus_dec_reset(opus);
    pcm.clear();
    ESP_LOGI(TAG, "Opus stream #%lu: channels=%u pre_skip=%u",
             (unsigned long)stream_count, channels, pre_skip);
    return;
  }
  if (length >= 8 && memcmp(data, "OpusTags", 8) == 0)
    return;
  decode_packet(data, length);
}

void process_page(const uint8_t *page, size_t page_len) {
  const uint8_t segments = page[26];
  const uint8_t *lacing = page + 27;
  const uint8_t *body = lacing + segments;
  const size_t body_len = page_len - 27 - segments;
  if ((page[5] & 0x02) != 0) { // BOS: new logical stream
    packet.clear();
  }
  size_t offset = 0;
  for (unsigned i = 0; i < segments; ++i) {
    const size_t part = lacing[i];
    if (offset + part > body_len)
      break;
    packet.insert(packet.end(), body + offset, body + offset + part);
    offset += part;
    if (part < 255) { // packet ends here
      handle_packet(packet.data(), packet.size());
      packet.clear();
    }
  }
}
} // namespace

esp_err_t audio_decode_opus(void *, const uint8_t *data, size_t length,
                            void (*sink)(void *, const int16_t *, size_t),
                            void *sink_context) {
  if (!data || !length || !sink)
    return ESP_ERR_INVALID_ARG;
  pending.insert(pending.end(), data, data + length);
  size_t offset = 0;
  while (pending.size() - offset >= 27) {
    const uint8_t *page = pending.data() + offset;
    if (memcmp(page, "OggS", 4) != 0) {
      // Lost page sync: scan for the next capture pattern.
      const auto begin = pending.begin() + static_cast<ptrdiff_t>(offset + 1);
      const auto found = std::search(begin, pending.end(), "OggS", "OggS" + 4);
      if (found == pending.end()) {
        offset = pending.size();
        break;
      }
      offset = static_cast<size_t>(found - pending.begin());
      continue;
    }
    const size_t segments = page[26];
    const size_t header = 27 + segments;
    if (pending.size() - offset < header)
      break;
    size_t body = 0;
    for (size_t i = 0; i < segments; ++i)
      body += page[27 + i];
    if (pending.size() - offset < header + body)
      break;
    process_page(page, header + body);
    offset += header + body;
  }
  if (offset)
    pending.erase(pending.begin(),
                  pending.begin() + static_cast<ptrdiff_t>(offset));
  // Hand decoded PCM to the playout queue in large blocks.
  size_t sent = 0;
  while (pcm.size() - sent >= kSinkBlock) {
    sink(sink_context, pcm.data() + sent, kSinkBlock);
    sent += kSinkBlock;
  }
  if (sent)
    pcm.erase(pcm.begin(), pcm.begin() + static_cast<ptrdiff_t>(sent));
  if (!pcm.empty()) {
    sink(sink_context, pcm.data(), pcm.size());
    pcm.clear();
  }
  return ESP_OK;
}
} // namespace board
