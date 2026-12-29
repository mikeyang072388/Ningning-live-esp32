#pragma once
#include "StandaloneWifi.hpp"
#include "live_esp32.h"

namespace board {
void audio_init();
esp_err_t audio_open(void *);
// Open only the ES8311 speaker path, without enabling the ES7210/I2S RX side.
esp_err_t audio_open_output_only(void);
void audio_close(void *);
esp_err_t audio_read(void *, int16_t *, size_t);
esp_err_t audio_write(void *, const int16_t *, size_t);
// Streaming decoder for the server's "opus" (Ogg Opus) response audio.
esp_err_t audio_decode_opus(void *context, const uint8_t *data, size_t length,
                            void (*sink)(void *, const int16_t *, size_t),
                            void *sink_context);
uint32_t audio_starvations(void *);
// Speaker volume, 0..100. Applied immediately when the codec is open and
// reused by the next audio_open; survives across replies, not across reboot.
int audio_get_volume();
esp_err_t audio_set_volume(int percent);
struct AudioDmaCounters {
  uint32_t sent_blocks;
  uint32_t zero_blocks;
  uint32_t queue_overflows;
};
AudioDmaCounters audio_dma_counters();
void view_init();
esp_err_t view_snapshot();
} // namespace board
