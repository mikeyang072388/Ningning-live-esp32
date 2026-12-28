#include "Board.hpp"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "ningning_secrets.h"
#include "nvs_flash.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/time.h>

namespace {
constexpr const char *TAG = "Lcd4bLive";
void command(const char *line) {
  esp_err_t result = ESP_OK;
  if (!strcmp(line, "live start"))
    result = board::wifi_ready() ? live_esp32_start() : ESP_ERR_INVALID_STATE;
  else if (!strcmp(line, "live stop"))
    live_esp32_stop();
  else if (!strcmp(line, "live mute"))
    live_esp32_mute(true);
  else if (!strcmp(line, "live unmute"))
    live_esp32_mute(false);
  else if (!strncmp(line, "live ask ", 9))
    result = live_esp32_ask(line + 9);
  else if (!strcmp(line, "live audio-test"))
    result = live_esp32_audio_test();
  else if (!strcmp(line, "live jitter-test"))
    result = live_esp32_jitter_test();
  else if (!strcmp(line, "live burst-test"))
    result = live_esp32_burst_test();
  else if (!strcmp(line, "live peer-test"))
    result = live_esp32_peer_test();
  else if (!strcmp(line, "live timing"))
    live_esp32_log_startup();
  else if (!strcmp(line, "live diagnostics"))
    live_esp32_log_diagnostics();
  else if (!strcmp(line, "live screenshot"))
    result = board::view_snapshot();
  else if (!strcmp(line, "live wifi-next"))
    board::wifi_next();
  else if (!strcmp(line, "live transcripts")) {
    live_transcript_t snapshot{};
    live_esp32_transcripts(&snapshot);
    ESP_LOGI(TAG, "transcripts count=%u generation=%u", snapshot.count,
             snapshot.generation);
    for (unsigned i = 0; i < snapshot.count; ++i) {
      const auto &block = snapshot.blocks[i];
      ESP_LOGI(TAG, "[%u] %s id=%u: %s", i,
               block.speaker == LIVE_SPEAKER_USER ? "user" : "assistant",
               (unsigned)block.id, block.text);
    }
  } else if (!strcmp(line, "live usage")) {
    live_esp32_status_t state{};
    live_esp32_status(&state);
    const auto &u = state.usage;
    ESP_LOGI(TAG,
             "usage started=%d voice=%.1fs final=%d tokens=%d partial=%d "
             "total=%llu input=%llu output=%llu responses=%u frontend=%s "
             "backend=%s",
             u.started ? 1 : 0, u.seconds, u.seconds_final ? 1 : 0,
             u.tokens_available ? 1 : 0, u.tokens_partial ? 1 : 0,
             (unsigned long long)u.total_tokens,
             (unsigned long long)u.input_tokens,
             (unsigned long long)u.output_tokens, (unsigned)u.responses,
             u.frontend_model, u.backend_model);
  } else if (!strcmp(line, "live status")) {
    live_esp32_status_t state{};
    live_esp32_status(&state);
    ESP_LOGI(TAG,
             "busy=%d active=%d status=%s session=%s tx=%lu rx=%lu mic=%lu "
             "played=%lu txdrop=%lu rxdrop=%lu starvation=%lu rebuffer=%lu",
             state.busy, state.active, state.status, state.session_id,
             (unsigned long)state.sent_packets,
             (unsigned long)state.received_packets,
             (unsigned long)state.mic_peak, (unsigned long)state.played_samples,
             (unsigned long)state.tx_queue_drops,
             (unsigned long)state.rx_queue_drops,
             (unsigned long)state.speaker_dma_empty_events,
             (unsigned long)state.playout_rebuffers);
    board::wifi_status();
  } else {
    ESP_LOGW(TAG, "Unknown command");
    return;
  }
  if (result != ESP_OK)
    ESP_LOGW(TAG, "Command failed: %s", esp_err_to_name(result));
}
} // namespace
extern "C" void app_main() {
  auto result = nvs_flash_init();
  if (result == ESP_ERR_NVS_NO_FREE_PAGES ||
      result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    result = nvs_flash_init();
  }
  ESP_ERROR_CHECK(result);
  // Seed TLS time conservatively from this build, then refine it with SNTP.
  // Certificate chain, hostname, and validity checks remain enabled.
  setenv("TZ", "UTC0", 1);
  tzset();
  struct tm built{};
  char timestamp[64];
  const auto *description = esp_app_get_description();
  snprintf(timestamp, sizeof(timestamp), "%s %s", description->date,
           description->time);
  if (strptime(timestamp, "%b %d %Y %H:%M:%S", &built)) {
    const time_t lower_bound = mktime(&built);
    if (time(nullptr) < lower_bound) {
      timeval now{lower_bound, 0};
      settimeofday(&now, nullptr);
    }
  }
  board::audio_init();
  static live_esp32_config_t config{};
  config.api_key = NINGNING_API_KEY;
  config.model = NINGNING_MODEL;
  config.endpoint = NINGNING_ENDPOINT;
  config.voice = NINGNING_VOICE;
  config.wake_on_speech = true;
  config.idle_timeout_s = 30;
  config.audio_open = board::audio_open;
  config.audio_close = board::audio_close;
  config.read = board::audio_read;
  config.write = board::audio_write;
  config.output_starvations = board::audio_starvations;
  ESP_ERROR_CHECK(live_esp32_init(&config));
  board::view_init();
  board::wifi_init();
  // Prefer 20 MHz on the crowded 2.4 GHz band instead of the 40 MHz (40D)
  // association; measured slightly fewer playback underruns on a busy AP.
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  live_esp32_preconnect(true);
  // The board's USB-C port is a CH343 USB-UART bridge on UART0, so command
  // lines arrive on the same UART as the log console.
  ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 512, 0, 0, nullptr, 0));
  gpio_config_t button{};
  button.pin_bit_mask = 1ULL << GPIO_NUM_0;
  button.mode = GPIO_MODE_INPUT;
  button.pull_up_en = GPIO_PULLUP_ENABLE;
  ESP_ERROR_CHECK(gpio_config(&button));
  ESP_LOGI(TAG, "Waveshare ESP32-S3-Touch-LCD-4B Live Voice ready; UART "
                "live status/start/stop/audio-test/jitter-test/diagnostics");
  char line[96];
  size_t used = 0;
  bool discard = false;
  bool button_down = false;
  int64_t button_changed = 0;
  for (;;) {
    char input[64];
    const int n = uart_read_bytes(UART_NUM_0, input, sizeof(input),
                                  pdMS_TO_TICKS(20));
    for (int i = 0; i < n; ++i) {
      if (input[i] == '\r')
        continue;
      if (input[i] == '\n') {
        line[used] = 0;
        if (!discard && used)
          command(line);
        used = 0;
        discard = false;
      } else if (used + 1 < sizeof(line) && !discard) {
        line[used++] = input[i];
      } else {
        discard = true;
      }
    }
    // BOOT button (GPIO0) toggles a voice session with a simple debounce.
    const bool pressed = gpio_get_level(GPIO_NUM_0) == 0;
    const int64_t now = esp_timer_get_time() / 1000;
    if (pressed != button_down && now - button_changed > 30) {
      button_down = pressed;
      button_changed = now;
      if (button_down) {
        live_esp32_status_t state{};
        live_esp32_status(&state);
        if (state.busy)
          live_esp32_stop();
        else if (board::wifi_ready())
          live_esp32_start();
      }
    }
  }
}
