#include "Board.hpp"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "ningning_secrets.h"
#include "nvs_flash.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/time.h>

namespace {
constexpr const char *TAG = "Lcd4bLive";
// Local tone generator: exercises audio open/write/close without any network
// traffic, so the speaker path can be judged independently of Wi-Fi.
void tone_test() {
  if (board::audio_open(nullptr) != ESP_OK) {
    ESP_LOGE(TAG, "tone: audio open failed");
    return;
  }
  constexpr int kRate = 24000;
  constexpr double kPi = 3.14159265358979323846;
  int16_t block[480];
  bool ok = true;
  for (int n = 0; n < kRate * 5 && ok; n += 480) {
    for (int i = 0; i < 480; ++i) {
      const double phase =
          2.0 * kPi * 523.25 * static_cast<double>(n + i) / kRate;
      block[i] = static_cast<int16_t>(6000.0 * sin(phase));
    }
    ok = board::audio_write(nullptr, block, 480) == ESP_OK;
  }
  board::audio_close(nullptr);
  ESP_LOGI(TAG, "tone: %s", ok ? "done" : "write failed");
}
// Acoustic loopback: play the same 523.25 Hz tone from a dedicated writer
// task (like the live play_task) while this task records the board's own
// microphones. A continuous tone gives a steady RMS every 20 ms; gaps in the
// speaker output show up as low-RMS blocks, without relying on the ear.
volatile bool tone_writer_done;
volatile int tone_write_failures;
static void tone_writer_task(void *) {
  constexpr int kRate = 24000;
  constexpr double kPi = 3.14159265358979323846;
  int16_t block[480];
  for (int n = 0; n < kRate * 5; n += 480) {
    for (int i = 0; i < 480; ++i) {
      const double phase =
          2.0 * kPi * 523.25 * static_cast<double>(n + i) / kRate;
      block[i] = static_cast<int16_t>(6000.0 * sin(phase));
    }
    if (board::audio_write(nullptr, block, 480) != ESP_OK) {
      ++tone_write_failures;
      break;
    }
  }
  tone_writer_done = true;
  vTaskDelete(nullptr);
}
void tone_loop_test() {
  if (board::audio_open(nullptr) != ESP_OK) {
    ESP_LOGE(TAG, "tone-loop: audio open failed");
    return;
  }
  tone_writer_done = false;
  tone_write_failures = 0;
  const int64_t begin = esp_timer_get_time();
  if (xTaskCreate(tone_writer_task, "tone_wr", 8192, nullptr, 5, nullptr) !=
      pdPASS) {
    board::audio_close(nullptr);
    ESP_LOGE(TAG, "tone-loop: no writer task");
    return;
  }
  int16_t captured[480];
  int blocks = 0, quiet = 0, read_fail = 0, tail = 0;
  int64_t crossings = 0;
  int32_t min_peak = INT_MAX, max_peak = 0;
  double min_rms = 1e9, max_rms = 0;
  int64_t samples_seen = 0;
  for (;;) {
    if (tone_writer_done) {
      if (tail >= 6)
        break;
      ++tail;
    }
    if (board::audio_read(nullptr, captured, 480) != ESP_OK) {
      ++read_fail;
      continue;
    }
    int32_t peak = 0;
    uint64_t sum_sq = 0;
    int32_t prev = 0;
    for (int i = 0; i < 480; ++i) {
      const int32_t v = captured[i];
      peak = std::max(peak, std::abs(v));
      sum_sq += static_cast<uint64_t>(v * v);
      if (i > 0 && ((prev < 0 && v >= 0) || (prev >= 0 && v < 0)))
        ++crossings;
      prev = v;
    }
    const double rms = std::sqrt(static_cast<double>(sum_sq) / 480.0);
    min_peak = std::min(min_peak, peak);
    max_peak = std::max(max_peak, peak);
    min_rms = std::min(min_rms, rms);
    max_rms = std::max(max_rms, rms);
    if (rms < 300.0)
      ++quiet;
    ++samples_seen;
    ESP_LOGI(TAG, "tone-loop b=%03d peak=%ld rms=%.0f", blocks, (long)peak,
             rms);
    ++blocks;
  }
  const int64_t elapsed = esp_timer_get_time() - begin;
  board::audio_close(nullptr);
  const double hz = samples_seen ? static_cast<double>(crossings) / 2.0 /
                                        (static_cast<double>(samples_seen) *
                                         480.0 / 24000.0)
                                 : 0.0;
  ESP_LOGI(TAG,
           "tone-loop: blocks=%d quiet=%lu read_fail=%lu write_fail=%d "
           "min_peak=%ld max_peak=%ld min_rms=%.0f max_rms=%.0f hz=%.0f "
           "elapsed_ms=%lld",
           blocks, (unsigned long)quiet, (unsigned long)read_fail,
           tone_write_failures, (long)min_peak, (long)max_peak, min_rms,
           max_rms, hz, (long long)(elapsed / 1000));
}
// Network diagnostic: stream an HTTP URL and log receive progress/stalls.
void http_test(const char *url) {
  esp_http_client_config_t cfg{};
  cfg.url = url;
  cfg.timeout_ms = 10000;
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (!client) {
    ESP_LOGE(TAG, "http: init failed");
    return;
  }
  const esp_err_t open_err = esp_http_client_open(client, 0);
  if (open_err != ESP_OK) {
    ESP_LOGE(TAG, "http: open failed: %s", esp_err_to_name(open_err));
    esp_http_client_cleanup(client);
    return;
  }
  esp_http_client_fetch_headers(client);
  const int64_t start = esp_timer_get_time();
  uint8_t buf[2048];
  size_t total = 0, last_report = 0;
  int last_n = 0;
  while (esp_timer_get_time() - start < 10000000) {
    last_n = esp_http_client_read(client, reinterpret_cast<char *>(buf),
                                  sizeof(buf));
    if (last_n <= 0)
      break;
    total += last_n;
    if (total - last_report >= 32768) {
      last_report = total;
      ESP_LOGI(TAG, "http: %u bytes at %lld ms", (unsigned)total,
               (long long)((esp_timer_get_time() - start) / 1000));
    }
  }
  const int64_t ms = (esp_timer_get_time() - start) / 1000;
  ESP_LOGI(TAG, "http: total %u bytes in %lld ms = %u B/s (last=%d)",
           (unsigned)total, (long long)ms,
           (unsigned)(ms ? total * 1000 / ms : 0), last_n);
  esp_http_client_cleanup(client);
}
// Voice-controlled speaker volume: the model calls set_volume (volume 0..100)
// when the user asks to change the volume. Schema verified against the
// Bailian realtime endpoint with probe_tool.py (response.function_call_arguments.done).
constexpr const char *kToolsJson =
    R"json([{"type":"function","function":{"name":"set_volume","description":"设置板载扬声器的音量。用户要求把声音调大、调小或设成某个百分比时调用。","parameters":{"type":"object","properties":{"volume":{"type":"integer","minimum":0,"maximum":100,"description":"音量百分比 0 到 100"}},"required":["volume"]}}}])json";

esp_err_t execute_tool(void *, const char *name, const char *arguments,
                       char *result, size_t capacity, bool (*)(void *),
                       void *) {
  if (strcmp(name, "set_volume") != 0) {
    snprintf(result, capacity, "unknown tool %s", name ? name : "");
    return ESP_ERR_NOT_SUPPORTED;
  }
  cJSON *root = cJSON_Parse(arguments && arguments[0] ? arguments : "{}");
  if (!root) {
    snprintf(result, capacity, "invalid JSON arguments");
    return ESP_ERR_INVALID_ARG;
  }
  cJSON *value = cJSON_GetObjectItemCaseSensitive(root, "volume");
  if (!cJSON_IsNumber(value)) {
    cJSON_Delete(root);
    snprintf(result, capacity, "missing integer volume");
    return ESP_ERR_INVALID_ARG;
  }
  const int percent = static_cast<int>(value->valuedouble);
  cJSON_Delete(root);
  if (board::audio_set_volume(percent) != ESP_OK) {
    snprintf(result, capacity, "failed to set volume");
    return ESP_FAIL;
  }
  snprintf(result, capacity, "volume set to %d", board::audio_get_volume());
  return ESP_OK;
}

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
  else if (!strncmp(line, "live volume", 11)) {
    const char *arg = line + 11;
    if (!*arg) {
      ESP_LOGI(TAG, "volume=%d", board::audio_get_volume());
    } else {
      result = board::audio_set_volume(atoi(arg));
      if (result == ESP_OK)
        ESP_LOGI(TAG, "volume=%d", board::audio_get_volume());
    }
  }
  else if (!strncmp(line, "live ask ", 9))
    result = live_esp32_ask(line + 9);
  else if (!strcmp(line, "live tone"))
    tone_test();
  else if (!strcmp(line, "live tone-loop"))
    tone_loop_test();
  else if (!strncmp(line, "live http ", 10))
    http_test(line + 10);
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
  // Ogg Opus output (~15 kbps) instead of raw PCM16 (~64 KB/s base64) so the
  // session fits the board's 2.4 GHz link.
  config.output_audio_format = "opus";
  config.decode_audio = board::audio_decode_opus;
  // This AP/2.4 GHz environment occasionally stalls a TCP flow for 2-3 s;
  // start playback with 3 s of decoded audio queued so those stalls do not
  // starve the speaker.
  config.playout_buffer_ms = 3000;
  config.wake_on_speech = true;
  config.idle_timeout_s = 30;
  config.audio_open = board::audio_open;
  config.audio_close = board::audio_close;
  config.read = board::audio_read;
  config.write = board::audio_write;
  config.output_starvations = board::audio_starvations;
  // Let the model adjust the speaker volume on request ("声音大一点" etc.).
  config.instructions =
      "你是一个友好的中文语音助手。回答简短、口语化，默认三句话以内。"
      "当用户要求把声音调大、调小或设成某个音量时，必须调用 set_volume 工具，"
      "volume 取 0 到 100 的整数。";
  config.tools_json = kToolsJson;
  config.execute_tool = execute_tool;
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
                "live status/start/stop/volume/audio-test/jitter-test/diagnostics");
  char line[256];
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
