// Ningning-live-esp32 core adapter.
//
// Based on the board-facing framework of openai/ningning-live-esp32
// (Apache-2.0; see LICENSE and NOTICE), with the OpenAI Live WebRTC
// transport replaced by a WebSocket client for Alibaba Cloud Bailian
// Qwen Omni Realtime. The public live_esp32_* API and the 24 kHz PCM
// audio callbacks are unchanged, so the board examples keep working.
//
// Protocol notes (Bailian Qwen-Omni-Realtime, WebSocket):
//   wss://<host>/api-ws/v1/realtime?model=<model>, Authorization: Bearer.
//   Client: session.update, input_audio_buffer.append (base64 PCM16
//   16 kHz mono), response.cancel, conversation.item.create,
//   response.create.
//   Server: session.created/updated, input_audio_buffer.speech_started/
//   speech_stopped/committed, response.created, response.audio.delta
//   (base64 PCM16 24 kHz mono), response.audio_transcript.delta,
//   response.done, error.
// Barge-in (local playout flush + response.cancel) and the function-call
// event mapping follow the documented event names but have not yet been
// verified on hardware against a live Bailian account; treat them as
// experimental until a board-level test passes.
#include "live_esp32.h"
#include "qwen_protocol.hpp"
#include "transcript.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

namespace {
constexpr char TAG[] = "ningning_live";
constexpr char kDefaultModel[] = "qwen3.8-omni-flash-realtime";
// Legacy DashScope endpoint. Bailian Beijing-region workspaces use
// wss://<WorkspaceId>.cn-beijing.maas.aliyuncs.com/api-ws/v1/realtime;
// set config.endpoint (NINGNING_ENDPOINT) to that URL in that case.
constexpr char kDefaultEndpoint[] =
    "wss://dashscope.aliyuncs.com/api-ws/v1/realtime";
constexpr char kDefaultVoice[] = "Tina";
constexpr char kDefaultInstructions[] =
    "你是一个友好的中文语音助手。回答简短、口语化，默认三句话以内。";
constexpr size_t kMicFrame24k = 480;   // 20 ms at 24 kHz
constexpr size_t kMicFrame16k = 320;   // 20 ms at 16 kHz
constexpr size_t kPlayChunkMax = 8192; // samples per queued chunk

struct PlayChunk {
  int16_t *pcm;
  size_t samples;
  uint32_t generation;
};
struct ToolCall {
  char name[64];
  char call_id[128];
  char arguments[512];
};

struct Controller {
  const live_esp32_config_t *cfg = nullptr;
  SemaphoreHandle_t mutex = nullptr;
  QueueHandle_t play_queue = nullptr;
  QueueHandle_t tool_queue = nullptr;
  TaskHandle_t mic_task = nullptr;
  TaskHandle_t play_task = nullptr;
  TaskHandle_t tool_task = nullptr;
  esp_websocket_client_handle_t ws = nullptr;
  std::atomic<bool> running{false};
  std::atomic<bool> muted{false};
  std::atomic<bool> session_ready{false};
  std::atomic<bool> responding{false};
  std::atomic<uint32_t> play_generation{0};
  std::atomic<bool> playout_enabled{true};
  // Samples waiting in play_queue (not counting the chunk being written to
  // I2S). Used for real prefill instead of a fixed sleep.
  std::atomic<int32_t> queued_samples{0};
  bool network_available = true;
  bool preconnect_enabled = false;
  int64_t session_start_us = 0;
  int64_t last_activity_us = 0;
  bool greeting_sent = false;
  bool first_audio_logged = false;
  std::string rx_accum; // fragmented WebSocket message assembly
  live_esp32_status_t status{};
  live_transcript_t transcripts{};
};

Controller &ctl() {
  static Controller c;
  return c;
}
uint32_t now_ms() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}
void set_status(const char *text) {
  auto &c = ctl();
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  snprintf(c.status.status, sizeof(c.status.status), "%s", text);
  xSemaphoreGive(c.mutex);
}
void mark_startup(live_startup_stage_t stage) {
  auto &c = ctl();
  if (!c.session_start_us)
    return;
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  c.status.startup_available = true;
  if (c.status.startup_ms[stage] == UINT32_MAX)
    c.status.startup_ms[stage] =
        static_cast<uint32_t>((esp_timer_get_time() - c.session_start_us) /
                              1000);
  xSemaphoreGive(c.mutex);
}
std::string b64_encode(const uint8_t *data, size_t len) {
  size_t out_len = 0;
  mbedtls_base64_encode(nullptr, 0, &out_len, data, len);
  std::string out(out_len, '\0');
  if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(out.data()),
                            out.size(), &out_len, data, len) != 0)
    return {};
  out.resize(out_len);
  return out;
}
bool b64_decode(const char *text, std::vector<uint8_t> &out) {
  size_t out_len = 0;
  mbedtls_base64_decode(nullptr, 0, &out_len,
                        reinterpret_cast<const unsigned char *>(text),
                        strlen(text));
  out.resize(out_len);
  return mbedtls_base64_decode(out.data(), out.size(), &out_len,
                               reinterpret_cast<const unsigned char *>(text),
                               strlen(text)) == 0 &&
         (out.resize(out_len), true);
}
bool ws_send_json(cJSON *root) {
  auto &c = ctl();
  char *text = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!text || !c.ws || !esp_websocket_client_is_connected(c.ws)) {
    free(text);
    return false;
  }
  const size_t len = strlen(text);
  const int64_t send_begin = esp_timer_get_time();
  int sent =
      esp_websocket_client_send_text(c.ws, text, len, pdMS_TO_TICKS(2000));
  const int64_t send_us = esp_timer_get_time() - send_begin;
  free(text);
  if (sent < 0) {
    xSemaphoreTake(c.mutex, portMAX_DELAY);
    ++c.status.send_errors;
    xSemaphoreGive(c.mutex);
    ESP_LOGW(TAG,
             "ws send failed after %lld ms (len=%u): internal=%u dma=%u "
             "dma_largest=%u",
             static_cast<long long>(send_us / 1000), static_cast<unsigned>(len),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_DMA)));
    return false;
  }
  return true;
}
void send_session_update() {
  auto &c = ctl();
  const auto *cfg = c.cfg;
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "type", "session.update");
  cJSON *session = cJSON_AddObjectToObject(root, "session");
  cJSON *modalities = cJSON_AddArrayToObject(session, "modalities");
  cJSON_AddItemToArray(modalities, cJSON_CreateString("text"));
  cJSON_AddItemToArray(modalities, cJSON_CreateString("audio"));
  cJSON_AddStringToObject(session, "voice",
                          cfg->voice ? cfg->voice : kDefaultVoice);
  cJSON_AddStringToObject(session, "input_audio_format", "pcm16");
  cJSON_AddStringToObject(
      session, "output_audio_format",
      cfg->output_audio_format ? cfg->output_audio_format : "pcm16");
  cJSON_AddStringToObject(
      session, "instructions",
      cfg->instructions ? cfg->instructions : kDefaultInstructions);
  cJSON *turn = cJSON_AddObjectToObject(session, "turn_detection");
  cJSON_AddStringToObject(turn, "type", "semantic_vad");
  // Board function tools: tools_json is a JSON array in the upstream
  // framework's shape; pass it through as the session tool list. The
  // exact Bailian tool schema should be confirmed against the live
  // account (experimental, not yet hardware-verified).
  if (cfg->tools_json && cfg->execute_tool) {
    cJSON *tools = cJSON_Parse(cfg->tools_json);
    if (tools && cJSON_IsArray(tools))
      cJSON_AddItemToObject(session, "tools", tools);
    else
      cJSON_Delete(tools);
  }
  ws_send_json(root);
}
void send_greeting() {
  auto &c = ctl();
  if (c.greeting_sent || !c.cfg->greeting)
    return;
  c.greeting_sent = true;
  // Ask the model to speak the greeting. Experimental mapping; the
  // upstream frontend-commentary event has no direct Bailian twin.
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "type", "response.create");
  cJSON *response = cJSON_AddObjectToObject(root, "response");
  std::string instruction = "请用一句话向用户打招呼，内容参考：";
  instruction += c.cfg->greeting;
  cJSON_AddStringToObject(response, "instructions", instruction.c_str());
  ws_send_json(root);
}
void flush_playout() {
  auto &c = ctl();
  c.play_generation.fetch_add(1);
  PlayChunk chunk{};
  while (xQueueReceive(c.play_queue, &chunk, 0) == pdTRUE)
    free(chunk.pcm);
  c.queued_samples.store(0);
}
void barge_in() {
  auto &c = ctl();
  flush_playout();
  if (c.responding.load()) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "response.cancel");
    ws_send_json(root);
    c.responding = false;
  }
}
void append_transcript(live_speaker_t speaker, const char *text) {
  auto &c = ctl();
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  live_captions::append(c.transcripts, speaker, text, now_ms(), now_ms());
  c.status.transcript_revision = c.transcripts.revision;
  c.status.transcript_has_text = c.transcripts.count > 0;
  c.status.transcript_speaker = speaker;
  xSemaphoreGive(c.mutex);
}
void queue_playback(const uint8_t *bytes, size_t len) {
  auto &c = ctl();
  size_t samples = len / sizeof(int16_t);
  size_t offset = 0;
  while (offset < samples) {
    size_t n = std::min(kPlayChunkMax, samples - offset);
    auto *pcm = static_cast<int16_t *>(malloc(n * sizeof(int16_t)));
    if (!pcm)
      return;
    memcpy(pcm, bytes + offset * sizeof(int16_t), n * sizeof(int16_t));
    PlayChunk chunk{pcm, n, c.play_generation.load()};
    if (xQueueSend(c.play_queue, &chunk, 0) != pdTRUE) {
      free(pcm);
      xSemaphoreTake(c.mutex, portMAX_DELAY);
      ++c.status.rx_queue_drops;
      ++c.status.dropped_packets;
      xSemaphoreGive(c.mutex);
      return;
    }
    c.queued_samples.fetch_add(static_cast<int32_t>(n));
    offset += n;
  }
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  ++c.status.received_packets;
  xSemaphoreGive(c.mutex);
  mark_startup(LIVE_STARTUP_FIRST_AUDIO_RX);
}
// PCM sink passed to a compressed-audio decoder: decoded blocks go straight
// into the same play queue the raw PCM16 path uses. context counts samples.
void decoded_pcm_sink(void *context, const int16_t *pcm, size_t samples) {
  if (context)
    *static_cast<size_t *>(context) += samples;
  if (pcm && samples)
    queue_playback(reinterpret_cast<const uint8_t *>(pcm),
                   samples * sizeof(int16_t));
}
void drop_queued(int32_t samples) {
  auto &c = ctl();
  int32_t before = c.queued_samples.fetch_sub(samples);
  if (before < samples)
    c.queued_samples.store(0);
}
void handle_usage(cJSON *response) {
  auto &c = ctl();
  cJSON *usage = cJSON_GetObjectItemCaseSensitive(response, "usage");
  if (!usage)
    return;
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  auto &u = c.status.usage;
  u.started = true;
  u.tokens_available = true;
  auto add = [&](const char *key, uint64_t &field) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(usage, key);
    if (cJSON_IsNumber(v))
      field += static_cast<uint64_t>(v->valuedouble);
  };
  add("input_tokens", u.input_tokens);
  add("output_tokens", u.output_tokens);
  add("total_tokens", u.total_tokens);
  ++u.responses;
  xSemaphoreGive(c.mutex);
}
void handle_event(const char *text) {
  auto &c = ctl();
  cJSON *root = cJSON_Parse(text);
  if (!root)
    return;
  const char *type =
      cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "type"));
  if (!type) {
    cJSON_Delete(root);
    return;
  }
  c.last_activity_us = esp_timer_get_time();
  if (strcmp(type, "session.created") == 0) {
    cJSON *session = cJSON_GetObjectItemCaseSensitive(root, "session");
    const char *id = session ? cJSON_GetStringValue(
                                   cJSON_GetObjectItemCaseSensitive(session, "id"))
                             : nullptr;
    xSemaphoreTake(c.mutex, portMAX_DELAY);
    if (id)
      snprintf(c.status.session_id, sizeof(c.status.session_id), "%s", id);
    xSemaphoreGive(c.mutex);
    mark_startup(LIVE_STARTUP_SESSION_STARTED);
    ESP_LOGI(TAG, "session.created id=%s", id ? id : "(none)");
    send_session_update();
  } else if (strcmp(type, "session.updated") == 0) {
    c.session_ready = true;
    set_status("已连接，开始说话吧");
    ESP_LOGI(TAG, "session.updated; ready to talk");
    send_greeting();
  } else if (strcmp(type, "input_audio_buffer.speech_started") == 0) {
    ESP_LOGI(TAG, "speech_started (barge-in, responding=%d)",
             c.responding.load() ? 1 : 0);
    barge_in();
    set_status("聆听中");
  } else if (strcmp(type, "input_audio_buffer.speech_stopped") == 0 ||
             strcmp(type, "input_audio_buffer.committed") == 0) {
    ESP_LOGI(TAG, "%s", type);
    set_status("思考中");
  } else if (strcmp(type, "response.created") == 0) {
    c.responding = true;
    ESP_LOGI(TAG, "response.created");
  } else if (strcmp(type, "response.audio.delta") == 0) {
    const char *delta =
        cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "delta"));
    if (delta) {
      std::vector<uint8_t> bytes;
      if (b64_decode(delta, bytes) && !bytes.empty()) {
        if (!c.first_audio_logged) {
          c.first_audio_logged = true;
          ESP_LOGI(TAG, "first response.audio.delta bytes=%u",
                   static_cast<unsigned>(bytes.size()));
        }
        const char *format = c.cfg->output_audio_format;
        const bool compressed =
            format && strcmp(format, "pcm16") != 0 && strcmp(format, "pcm") != 0;
        if (compressed) {
          if (c.cfg->decode_audio) {
            size_t decoded_samples = 0;
            const int64_t begin = esp_timer_get_time();
            const esp_err_t decoded = c.cfg->decode_audio(
                c.cfg->context, bytes.data(), bytes.size(), &decoded_pcm_sink,
                &decoded_samples);
            const int64_t decode_ms = (esp_timer_get_time() - begin) / 1000;
            ESP_LOGI(TAG,
                     "audio delta %u B -> %u samples (%lu ms audio) in %lld ms",
                     static_cast<unsigned>(bytes.size()),
                     static_cast<unsigned>(decoded_samples),
                     static_cast<unsigned long>(decoded_samples / 24),
                     static_cast<long long>(decode_ms));
            if (decoded != ESP_OK)
              ESP_LOGW(TAG, "audio decode failed for %s: %s", format,
                       esp_err_to_name(decoded));
          } else {
            ESP_LOGW(TAG, "no decoder configured for output format %s", format);
          }
        } else {
          queue_playback(bytes.data(), bytes.size());
        }
      }
    }
  } else if (strcmp(type, "response.audio_transcript.delta") == 0) {
    const char *delta =
        cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "delta"));
    if (delta)
      append_transcript(LIVE_SPEAKER_ASSISTANT, delta);
  } else if (strcmp(type,
                    "conversation.item.input_audio_transcription.delta") ==
                 0 ||
             strcmp(type,
                    "conversation.item.input_audio_transcription.completed") ==
                 0) {
    const char *delta = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(root, "transcript"));
    if (!delta)
      delta =
          cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "delta"));
    if (delta)
      append_transcript(LIVE_SPEAKER_USER, delta);
  } else if (strcmp(type, "response.function_call_arguments.done") == 0) {
    // Minimal Qwen function-calling mapping (experimental).
    ToolCall call{};
    const char *name =
        cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "name"));
    const char *call_id =
        cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "call_id"));
    const char *args = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(root, "arguments"));
    snprintf(call.name, sizeof(call.name), "%s", name ? name : "");
    snprintf(call.call_id, sizeof(call.call_id), "%s", call_id ? call_id : "");
    snprintf(call.arguments, sizeof(call.arguments), "%s", args ? args : "{}");
    if (xQueueSend(c.tool_queue, &call, 0) != pdTRUE)
      ESP_LOGW(TAG, "tool queue full, dropped %s", call.name);
  } else if (strcmp(type, "response.done") == 0) {
    c.responding = false;
    handle_usage(cJSON_GetObjectItemCaseSensitive(root, "response"));
    ESP_LOGI(TAG, "response.done (total tokens=%llu input=%llu output=%llu)",
             (unsigned long long)c.status.usage.total_tokens,
             (unsigned long long)c.status.usage.input_tokens,
             (unsigned long long)c.status.usage.output_tokens);
    set_status("已连接，开始说话吧");
  } else if (strcmp(type, "error") == 0) {
    cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    const char *message = error ? cJSON_GetStringValue(
                                      cJSON_GetObjectItemCaseSensitive(error, "message"))
                                : nullptr;
    ESP_LOGE(TAG, "server error: %s", message ? message : text);
    set_status(message ? message : "服务端错误");
  }
  cJSON_Delete(root);
}
void ws_event_handler(void *, esp_event_base_t, int32_t event_id,
                      void *event_data) {
  auto &c = ctl();
  auto *data = static_cast<esp_websocket_event_data_t *>(event_data);
  switch (event_id) {
  case WEBSOCKET_EVENT_CONNECTED:
    mark_startup(LIVE_STARTUP_DATA_CHANNEL_OPEN);
    ESP_LOGI(TAG, "websocket connected");
    set_status("已连接，等待会话");
    break;
  case WEBSOCKET_EVENT_DATA:
    if (data->op_code == 0x01 || data->op_code == 0x00) {
      if (data->payload_offset == 0)
        c.rx_accum.clear();
      c.rx_accum.append(data->data_ptr, data->data_len);
      if (data->payload_offset + data->data_len >= data->payload_len) {
        handle_event(c.rx_accum.c_str());
        c.rx_accum.clear();
      }
    }
    break;
  case WEBSOCKET_EVENT_DISCONNECTED:
  case WEBSOCKET_EVENT_CLOSED:
    c.session_ready = false;
    // A drop mid-response must not leave the half-duplex gate latched shut:
    // clear the responding flag and drop any queued audio so the microphone
    // resumes after the reconnect.
    c.responding = false;
    flush_playout();
    ESP_LOGW(TAG, "websocket %s",
             event_id == WEBSOCKET_EVENT_DISCONNECTED ? "disconnected" : "closed");
    if (c.running.load())
      set_status("连接断开");
    break;
  case WEBSOCKET_EVENT_ERROR:
    ESP_LOGE(TAG, "websocket error");
    set_status("连接错误");
    break;
  default:
    break;
  }
}
// Worker tasks run 8 KB stacks. With PSRAM they live there, leaving internal
// RAM for the TLS stack's DMA-capable buffers (hardware AES needs a contiguous
// internal block per record, and an in-session audio decoder also uses
// internal heap). A task created with capabilities must be deleted through
// vTaskDeleteWithCaps().
#if CONFIG_SPIRAM && (CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM || CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY)
constexpr bool kWorkerStacksInPsram = true;
#else
constexpr bool kWorkerStacksInPsram = false;
#endif
BaseType_t spawn_worker(TaskFunction_t fn, const char *name, UBaseType_t prio,
                        TaskHandle_t *handle) {
  if (kWorkerStacksInPsram)
    return xTaskCreatePinnedToCoreWithCaps(
        fn, name, 8192, nullptr, prio, handle, tskNO_AFFINITY,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return xTaskCreate(fn, name, 8192, nullptr, prio, handle);
}
void delete_worker_task() {
  if (kWorkerStacksInPsram)
    vTaskDeleteWithCaps(nullptr);
  else
    vTaskDelete(nullptr);
}
void mic_task(void *) {
  auto &c = ctl();
  // 20 ms frames are batched into one 100 ms upload message. Sending every
  // 20 ms made the websocket client's single lock contend with large audio
  // frames coming down, which stalled reception; fewer, larger messages
  // cut the number of lock acquisitions by 5x while keeping mbedtls
  // single-threaded (the separate-TX-lock option allows concurrent TLS
  // read/write on the same mbedtls context, which is not thread-safe).
  constexpr size_t kBatchFrames = 5;
  const size_t batch_samples = kMicFrame16k * kBatchFrames;
  std::vector<int16_t> frame24(kMicFrame24k);
  std::vector<int16_t> frame16(kMicFrame16k);
  std::vector<int16_t> batch;
  batch.reserve(batch_samples);
  // Half-duplex gating (no AEC on this board): while the assistant is
  // responding or its audio is still queued in the speaker path, the
  // microphone would otherwise pick up the speaker and feed the model's own
  // voice back, making it answer itself in an endless loop. Drop mic audio
  // during that window plus a short tail for room reverb.
  int64_t gate_until_us = 0;
  while (c.running.load()) {
    if (c.cfg->read(c.cfg->context, frame24.data(), frame24.size()) !=
        ESP_OK) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    int32_t peak = 0;
    for (auto s : frame24)
      peak = std::max(peak, std::abs(static_cast<int32_t>(s)));
    xSemaphoreTake(c.mutex, portMAX_DELAY);
    c.status.mic_peak = static_cast<uint32_t>(peak);
    xSemaphoreGive(c.mutex);
    if (!c.session_ready.load() || c.muted.load()) {
      batch.clear();
      continue;
    }
    const int64_t now_us = esp_timer_get_time();
    if (c.responding.load() || c.queued_samples.load() > 0) {
      gate_until_us = now_us + 400000;
      batch.clear();
      continue;
    }
    if (now_us < gate_until_us) {
      batch.clear();
      continue;
    }
    ningning::downsample_24k_to_16k(frame24.data(), frame24.size(),
                                    frame16.data());
    batch.insert(batch.end(), frame16.begin(), frame16.end());
    if (batch.size() < batch_samples)
      continue;
    std::string encoded = b64_encode(
        reinterpret_cast<const uint8_t *>(batch.data()),
        batch.size() * sizeof(int16_t));
    batch.clear();
    if (encoded.empty())
      continue;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "input_audio_buffer.append");
    cJSON_AddStringToObject(root, "audio", encoded.c_str());
    if (ws_send_json(root)) {
      xSemaphoreTake(c.mutex, portMAX_DELAY);
      ++c.status.sent_packets;
      xSemaphoreGive(c.mutex);
    } else {
      // The message was lost (e.g. transient lock timeout). Count it so a
      // test can tell drops from healthy uploads.
      xSemaphoreTake(c.mutex, portMAX_DELAY);
      ++c.status.dropped_packets;
      xSemaphoreGive(c.mutex);
    }
  }
  c.mic_task = nullptr;
  delete_worker_task();
}
void play_task(void *) {
  auto &c = ctl();
  uint32_t reserve_ms = c.cfg->playout_buffer_ms ? c.cfg->playout_buffer_ms
                                                 : 480;
  const int32_t reserve_samples = static_cast<int32_t>(reserve_ms * 24);
  bool primed = false;
  bool underrun_logged = false;
  while (c.running.load()) {
    PlayChunk chunk{};
    if (xQueueReceive(c.play_queue, &chunk, pdMS_TO_TICKS(100)) != pdTRUE) {
      if (primed && c.responding.load()) {
        xSemaphoreTake(c.mutex, portMAX_DELAY);
        ++c.status.playout_rebuffers;
        xSemaphoreGive(c.mutex);
        if (!underrun_logged) {
          underrun_logged = true;
          ESP_LOGW(TAG, "playout ran dry mid-response");
        }
      }
      primed = false;
      continue;
    }
    drop_queued(static_cast<int32_t>(chunk.samples));
    if (chunk.generation != c.play_generation.load()) {
      free(chunk.pcm);
      continue;
    }
    if (!primed && c.playout_enabled.load()) {
      // True prefill: wait until reserve_ms of audio is actually queued (or
      // 1.5 s passes) before starting I2S playback, so bursts are absorbed
      // instead of played out chunk-by-chunk with underruns.
      const uint32_t waited_from = now_ms();
      while (c.running.load() &&
             c.queued_samples.load() + static_cast<int32_t>(chunk.samples) <
                 reserve_samples &&
             now_ms() - waited_from < 3000) {
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      primed = true;
      underrun_logged = false;
    }
    mark_startup(LIVE_STARTUP_FIRST_PLAYBACK);
    int64_t begin = esp_timer_get_time();
    c.cfg->write(c.cfg->context, chunk.pcm, chunk.samples);
    xSemaphoreTake(c.mutex, portMAX_DELAY);
    c.status.played_samples += chunk.samples;
    c.status.speaker_write_max_us = std::max<uint32_t>(
        c.status.speaker_write_max_us,
        static_cast<uint32_t>(esp_timer_get_time() - begin));
    c.status.playout_target_ms = reserve_ms;
    xSemaphoreGive(c.mutex);
    free(chunk.pcm);
  }
  c.play_task = nullptr;
  delete_worker_task();
}
bool tool_cancelled(void *) { return !ctl().running.load(); }
void tool_task(void *) {
  auto &c = ctl();
  ToolCall call{};
  while (c.running.load()) {
    if (xQueueReceive(c.tool_queue, &call, pdMS_TO_TICKS(200)) != pdTRUE)
      continue;
    char result[512] = {};
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    if (c.cfg->execute_tool)
      err = c.cfg->execute_tool(c.cfg->context, call.name, call.arguments,
                                result, sizeof(result), tool_cancelled,
                                nullptr);
    xSemaphoreTake(c.mutex, portMAX_DELAY);
    ++c.status.tool_calls;
    if (err != ESP_OK)
      ++c.status.tool_errors;
    xSemaphoreGive(c.mutex);
    if (!result[0])
      snprintf(result, sizeof(result), "%s",
               err == ESP_OK ? "ok" : "tool failed");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "conversation.item.create");
    cJSON *item = cJSON_AddObjectToObject(root, "item");
    cJSON_AddStringToObject(item, "type", "function_call_output");
    cJSON_AddStringToObject(item, "call_id", call.call_id);
    cJSON_AddStringToObject(item, "output", result);
    ws_send_json(root);
    cJSON *create = cJSON_CreateObject();
    cJSON_AddStringToObject(create, "type", "response.create");
    ws_send_json(create);
  }
  c.tool_task = nullptr;
  delete_worker_task();
}
void stop_session() {
  auto &c = ctl();
  c.running = false;
  c.session_ready = false;
  c.responding = false;
  // Workers poll `running` and may be inside a WebSocket send (bounded by its
  // 2 s timeout). Let them leave before closing and destroying `c.ws`,
  // otherwise a send races the destroy and crashes the device.
  for (int i = 0; i < 300 && (c.mic_task || c.play_task || c.tool_task); ++i)
    vTaskDelay(pdMS_TO_TICKS(20));
  if (c.ws) {
    esp_websocket_client_stop(c.ws);
    esp_websocket_client_destroy(c.ws);
    c.ws = nullptr;
  }
  flush_playout();
  if (c.cfg && c.cfg->audio_close)
    c.cfg->audio_close(c.cfg->context);
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  c.status.busy = false;
  c.status.active = false;
  c.status.finalized = true;
  c.status.network_required = false;
  if (c.session_start_us) {
    c.status.usage.seconds =
        (esp_timer_get_time() - c.session_start_us) / 1e6;
    c.status.usage.seconds_available = true;
    c.status.usage.seconds_final = true;
  }
  xSemaphoreGive(c.mutex);
  set_status("已停止");
}
} // namespace

extern "C" {

esp_err_t live_esp32_init(const live_esp32_config_t *config) {
  auto &c = ctl();
  if (!config || !config->read || !config->write)
    return ESP_ERR_INVALID_ARG;
  if (!c.mutex) {
    c.mutex = xSemaphoreCreateMutex();
    // 128 entries of up to 8192 samples: a compressed (Opus) response can
    // arrive much faster than real time, so ~44 s of audio must be able to
    // wait while it plays.
    c.play_queue = xQueueCreate(128, sizeof(PlayChunk));
    c.tool_queue = xQueueCreate(4, sizeof(ToolCall));
    if (!c.mutex || !c.play_queue || !c.tool_queue)
      return ESP_ERR_NO_MEM;
  }
  c.cfg = config;
  if (config->capture_video || config->exchange_sdp ||
      config->instant_connect || config->capture_photo)
    ESP_LOGW(TAG,
             "capture_video/exchange_sdp/instant_connect/capture_photo are "
             "OpenAI-specific and unsupported in Ningning-live-esp32");
  set_status("就绪");
  return ESP_OK;
}

esp_err_t live_esp32_start(void) {
  auto &c = ctl();
  if (!c.cfg)
    return ESP_ERR_INVALID_STATE;
  if (c.running.load())
    return ESP_OK;
  if (!c.cfg->api_key || !*c.cfg->api_key) {
    set_status("缺少百炼 API Key");
    return ESP_ERR_INVALID_ARG;
  }
  if (c.cfg->audio_open &&
      c.cfg->audio_open(c.cfg->context) != ESP_OK) {
    set_status("音频打开失败");
    return ESP_FAIL;
  }
  const char *model = c.cfg->model ? c.cfg->model : kDefaultModel;
  const char *endpoint =
      c.cfg->endpoint ? c.cfg->endpoint : kDefaultEndpoint;
  std::string uri = ningning::build_realtime_uri(endpoint, model);
  std::string headers = "Authorization: Bearer ";
  headers += c.cfg->api_key;
  headers += "\r\n";
  esp_websocket_client_config_t ws_cfg{};
  ws_cfg.uri = uri.c_str();
  ws_cfg.headers = headers.c_str();
  ws_cfg.crt_bundle_attach = esp_crt_bundle_attach;
  ws_cfg.buffer_size = 16384;
  // Response events (and an optional decode_audio decoder) run on the
  // WebSocket task: the Ogg/libopus decoder needs well over 8 KB of stack.
  // The example enables CONFIG_ESP_WS_CLIENT_TASK_STACK_IN_EXT_RAM so this
  // stack lives in PSRAM instead of internal RAM.
  ws_cfg.task_stack = 32768;
  // The 2.4 GHz link can stall a segment for 20+ seconds (seen in the field:
  // 20.0 s of silence then an EAGAIN read timeout that killed the session).
  // A longer read timeout rides the stall out; a 1 s reconnect delay keeps
  // recovery fast if the connection really dies.
  ws_cfg.network_timeout_ms = 45000;
  ws_cfg.reconnect_timeout_ms = 1000;
  c.ws = esp_websocket_client_init(&ws_cfg);
  if (!c.ws) {
    if (c.cfg->audio_close)
      c.cfg->audio_close(c.cfg->context);
    return ESP_ERR_NO_MEM;
  }
  esp_websocket_register_events(c.ws, WEBSOCKET_EVENT_ANY, ws_event_handler,
                                nullptr);
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  c.status = {};
  for (auto &stage : c.status.startup_ms)
    stage = UINT32_MAX;
  c.status.busy = true;
  c.status.active = true;
  c.status.muted = c.muted.load();
  c.status.network_required = true;
  snprintf(c.status.usage.frontend_model,
           sizeof(c.status.usage.frontend_model), "%s", model);
  live_captions::clear(c.transcripts);
  xSemaphoreGive(c.mutex);
  c.session_start_us = esp_timer_get_time();
  c.last_activity_us = c.session_start_us;
  c.greeting_sent = false;
  c.first_audio_logged = false;
  c.running = true;
  mark_startup(LIVE_STARTUP_CONTROL);
  if (spawn_worker(mic_task, "ning_mic", 5, &c.mic_task) != pdPASS ||
      spawn_worker(play_task, "ning_play", 5, &c.play_task) != pdPASS ||
      spawn_worker(tool_task, "ning_tool", 4, &c.tool_task) != pdPASS) {
    stop_session();
    return ESP_ERR_NO_MEM;
  }
  esp_err_t err = esp_websocket_client_start(c.ws);
  if (err != ESP_OK) {
    stop_session();
    return err;
  }
  set_status("连接百炼中");
  return ESP_OK;
}

esp_err_t live_esp32_audio_test(void) {
  auto &c = ctl();
  if (!c.cfg || c.running.load())
    return ESP_ERR_INVALID_STATE;
  if (c.cfg->audio_open && c.cfg->audio_open(c.cfg->context) != ESP_OK)
    return ESP_FAIL;
  std::vector<int16_t> frame(kMicFrame24k);
  int64_t end = esp_timer_get_time() + 3000000;
  while (esp_timer_get_time() < end) {
    if (c.cfg->read(c.cfg->context, frame.data(), frame.size()) == ESP_OK)
      c.cfg->write(c.cfg->context, frame.data(), frame.size());
  }
  if (c.cfg->audio_close)
    c.cfg->audio_close(c.cfg->context);
  return ESP_OK;
}
// OpenAI-specific diagnostics from the upstream framework; not applicable
// to the WebSocket transport.
esp_err_t live_esp32_jitter_test(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t live_esp32_burst_test(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t live_esp32_peer_test(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t live_esp32_photo_test(void) { return ESP_ERR_NOT_SUPPORTED; }
void live_esp32_playout_buffer(bool enabled) {
  ctl().playout_enabled = enabled;
}
esp_err_t live_esp32_ask(const char *text) {
  auto &c = ctl();
  if (!text || !*text || !c.ws ||
      !esp_websocket_client_is_connected(c.ws))
    return ESP_ERR_INVALID_STATE;
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "type", "conversation.item.create");
  cJSON *item = cJSON_AddObjectToObject(root, "item");
  cJSON_AddStringToObject(item, "type", "message");
  cJSON_AddStringToObject(item, "role", "user");
  cJSON *content = cJSON_AddArrayToObject(item, "content");
  cJSON *part = cJSON_CreateObject();
  cJSON_AddStringToObject(part, "type", "input_text");
  cJSON_AddStringToObject(part, "text", text);
  cJSON_AddItemToArray(content, part);
  if (!ws_send_json(root))
    return ESP_FAIL;
  cJSON *create = cJSON_CreateObject();
  cJSON_AddStringToObject(create, "type", "response.create");
  return ws_send_json(create) ? ESP_OK : ESP_FAIL;
}
void live_esp32_stop(void) {
  if (ctl().running.load() || ctl().ws)
    stop_session();
}
void live_esp32_mute(bool muted) {
  auto &c = ctl();
  c.muted = muted;
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  c.status.muted = muted;
  xSemaphoreGive(c.mutex);
}
void live_esp32_preconnect(bool enabled) {
  // No TLS pre-warming in this transport yet; kept for API compatibility.
  ctl().preconnect_enabled = enabled;
}
void live_esp32_network_changed(bool available) {
  ctl().network_available = available;
}
void live_esp32_status(live_esp32_status_t *status) {
  auto &c = ctl();
  if (!status)
    return;
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  *status = c.status;
  xSemaphoreGive(c.mutex);
  status->active = c.running.load() && c.session_ready.load();
  status->standby = c.running.load() && !c.responding.load() &&
                    c.cfg && c.cfg->wake_on_speech &&
                    c.cfg->idle_timeout_s &&
                    esp_timer_get_time() - c.last_activity_us >
                        static_cast<int64_t>(c.cfg->idle_timeout_s) * 1000000;
}
void live_esp32_transcripts(live_transcript_t *transcripts) {
  auto &c = ctl();
  if (!transcripts)
    return;
  xSemaphoreTake(c.mutex, portMAX_DELAY);
  *transcripts = c.transcripts;
  xSemaphoreGive(c.mutex);
}
void live_esp32_log_startup(void) {
  live_esp32_status_t status{};
  live_esp32_status(&status);
  ESP_LOGI(TAG, "status=%s session=%s sent=%u received=%u played=%u",
           status.status, status.session_id, status.sent_packets,
           status.received_packets, status.played_samples);
}
void live_esp32_log_diagnostics(void) {
  ESP_LOGI(TAG,
           "free heap=%u internal=%u dma=%u dma_largest=%u psram=%u "
           "min_internal=%u queued=%d",
           static_cast<unsigned>(esp_get_free_heap_size()),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
           static_cast<unsigned>(
               heap_caps_get_largest_free_block(MALLOC_CAP_DMA)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
           static_cast<unsigned>(
               heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)),
           static_cast<int>(ctl().queued_samples.load()));
}

} // extern "C"
