#include "AudioFormat.hpp"
#include "Board.hpp"
#include "bsp/esp32_s3_touch_lcd_4b.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <algorithm>

namespace board {
namespace {
constexpr int RATE = 24000;
constexpr size_t CHUNK = 480;
i2s_chan_handle_t tx = nullptr, rx = nullptr;
esp_codec_dev_handle_t speaker = nullptr, microphone = nullptr;
bool speaker_open = false, microphone_open = false;
int volume = 100;
SemaphoreHandle_t volume_lock = nullptr;
uint32_t sent_blocks = 0, zero_blocks = 0, queue_overflows = 0;
portMUX_TYPE counter_lock = portMUX_INITIALIZER_UNLOCKED;
// on_sent fires for every DMA buffer that finishes transmitting. The buffer
// still holds the samples that were sent (auto_clear_after_cb clears it after
// the callback), so a buffer that is all zeros was sent without fresh data:
// that is an actual silent gap in the speaker output.
bool IRAM_ATTR tx_sent(i2s_chan_handle_t, i2s_event_data_t *event, void *) {
  const auto *samples = static_cast<const int16_t *>(event->dma_buf);
  const size_t count = event->size / sizeof(int16_t);
  bool any = false;
  for (size_t i = 0; i < count; i += 8) {
    if (samples[i] != 0) {
      any = true;
      break;
    }
  }
  portENTER_CRITICAL_ISR(&counter_lock);
  ++sent_blocks;
  if (!any)
    ++zero_blocks;
  portEXIT_CRITICAL_ISR(&counter_lock);
  return false;
}
bool IRAM_ATTR tx_queue_overflow(i2s_chan_handle_t, i2s_event_data_t *,
                                 void *) {
  portENTER_CRITICAL_ISR(&counter_lock);
  ++queue_overflows;
  portEXIT_CRITICAL_ISR(&counter_lock);
  return false;
}
} // namespace

void audio_init() {
  ESP_ERROR_CHECK(bsp_i2c_init());
  ESP_ERROR_CHECK(bsp_io_expander_init() ? ESP_OK : ESP_FAIL);
  // The speaker power amplifier is enabled through TCA9554 EXIO3 (BSP_POWER_AMP_IO).
  ESP_ERROR_CHECK(
      esp_io_expander_set_dir(bsp_io_expander_init(), BSP_POWER_AMP_IO,
                              IO_EXPANDER_OUTPUT));
  ESP_ERROR_CHECK(
      esp_io_expander_set_level(bsp_io_expander_init(), BSP_POWER_AMP_IO, 1));
  i2s_chan_config_t channels =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  channels.dma_desc_num = 6;
  // One 20 ms packet per descriptor; keep the SDK's full 120 ms reserve in
  // hardware instead of consuming half of it while the first write blocks.
  channels.dma_frame_num = CHUNK;
  channels.auto_clear = true;
  ESP_ERROR_CHECK(i2s_new_channel(&channels, &tx, &rx));
  i2s_std_config_t format{};
  format.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE);
  format.slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO);
  // Both codecs share I2S clocks. Select the two front microphones only, so
  // the ES7210 runs stereo I2S instead of the four-slot AEC profile.
  format.gpio_cfg.mclk = BSP_I2S_MCLK;
  format.gpio_cfg.bclk = BSP_I2S_SCLK;
  format.gpio_cfg.ws = BSP_I2S_LCLK;
  format.gpio_cfg.dout = BSP_I2S_DOUT;
  format.gpio_cfg.din = BSP_I2S_DSIN;
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &format));
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &format));
  i2s_event_callbacks_t callbacks{};
  callbacks.on_sent = tx_sent;
  callbacks.on_send_q_ovf = tx_queue_overflow;
  ESP_ERROR_CHECK(i2s_channel_register_event_callback(tx, &callbacks, nullptr));
  audio_codec_i2s_cfg_t bus{};
  bus.port = I2S_NUM_0;
  bus.tx_handle = tx;
  bus.rx_handle = rx;
  const auto *data = audio_codec_new_i2s_data(&bus);
  ESP_ERROR_CHECK((data) ? ESP_OK : ESP_ERR_NO_MEM);
  audio_codec_i2c_cfg_t ctrl{};
  ctrl.port = BSP_I2C_NUM;
  ctrl.bus_handle = bsp_i2c_get_handle();
  ctrl.addr = ES8311_CODEC_DEFAULT_ADDR;
  const auto *speaker_ctrl = audio_codec_new_i2c_ctrl(&ctrl);
  ESP_ERROR_CHECK((speaker_ctrl) ? ESP_OK : ESP_ERR_NO_MEM);
  es8311_codec_cfg_t dac{};
  dac.ctrl_if = speaker_ctrl;
  dac.gpio_if = audio_codec_new_gpio();
  ESP_ERROR_CHECK(dac.gpio_if ? ESP_OK : ESP_ERR_NO_MEM);
  dac.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
  dac.pa_pin = GPIO_NUM_NC;
  dac.use_mclk = true;
  dac.hw_gain.pa_voltage = 5.0;
  dac.hw_gain.codec_dac_voltage = 3.3;
  const auto *speaker_codec = es8311_codec_new(&dac);
  ESP_ERROR_CHECK((speaker_codec) ? ESP_OK : ESP_ERR_NO_MEM);
  esp_codec_dev_cfg_t device{};
  device.data_if = data;
  device.codec_if = speaker_codec;
  device.dev_type = ESP_CODEC_DEV_TYPE_OUT;
  speaker = esp_codec_dev_new(&device);
  ctrl.addr = ES7210_CODEC_DEFAULT_ADDR;
  const auto *mic_ctrl = audio_codec_new_i2c_ctrl(&ctrl);
  ESP_ERROR_CHECK((mic_ctrl) ? ESP_OK : ESP_ERR_NO_MEM);
  es7210_codec_cfg_t es{};
  es.ctrl_if = mic_ctrl;
  es.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2;
  const auto *mic_codec = es7210_codec_new(&es);
  ESP_ERROR_CHECK((mic_codec) ? ESP_OK : ESP_ERR_NO_MEM);
  device.codec_if = mic_codec;
  device.dev_type = ESP_CODEC_DEV_TYPE_IN;
  microphone = esp_codec_dev_new(&device);
  ESP_ERROR_CHECK((speaker && microphone) ? ESP_OK : ESP_ERR_NO_MEM);
  volume_lock = xSemaphoreCreateMutex();
  ESP_ERROR_CHECK(volume_lock ? ESP_OK : ESP_ERR_NO_MEM);
  // These board resources live for the firmware lifetime. A reconnect opens
  // and closes the codecs, never allocates another I2S channel or codec.
  ESP_LOGI("Lcd4bAudio",
           "24 kHz duplex: mic GPIO15, speaker GPIO6, MCLK GPIO5, BCLK GPIO16, WS GPIO7");
}

esp_err_t audio_open_output_only(void) {
  esp_codec_dev_sample_info_t format{};
  format.sample_rate = RATE;
  format.bits_per_sample = 16;
  format.channel = 2;
  speaker_open = esp_codec_dev_open(speaker, &format) == 0;
  if (!speaker_open)
    return ESP_FAIL;
  if (esp_codec_dev_set_out_vol(speaker, volume) != 0) {
    audio_close(nullptr);
    return ESP_FAIL;
  }
  return ESP_OK;
}

esp_err_t audio_open(void *) {
  esp_codec_dev_sample_info_t format{};
  format.sample_rate = RATE;
  format.bits_per_sample = 16;
  format.channel = 2;
  speaker_open = esp_codec_dev_open(speaker, &format) == 0;
  if (!speaker_open)
    return ESP_FAIL;
  microphone_open = esp_codec_dev_open(microphone, &format) == 0;
  if (!microphone_open) {
    audio_close(nullptr);
    return ESP_FAIL;
  }
  if (esp_codec_dev_set_out_vol(speaker, volume) != 0 ||
      esp_codec_dev_set_in_gain(microphone, 24) != 0) {
    audio_close(nullptr);
    return ESP_FAIL;
  }
  return ESP_OK;
}

void audio_close(void *) {
  if (microphone_open)
    esp_codec_dev_close(microphone);
  if (speaker_open)
    esp_codec_dev_close(speaker);
  microphone_open = speaker_open = false;
}

esp_err_t audio_read(void *, int16_t *pcm, size_t samples) {
  if (!microphone_open || samples > CHUNK)
    return ESP_ERR_INVALID_STATE;
  int16_t stereo[CHUNK * 2];
  size_t read = 0;
  const size_t bytes = samples * 2 * sizeof(int16_t);
  const auto result = i2s_channel_read(rx, stereo, bytes, &read, 250);
  if (result != ESP_OK || read != bytes)
    return result == ESP_OK ? ESP_FAIL : result;
  microphone_mono(stereo, pcm, samples);
  return ESP_OK;
}

esp_err_t audio_write(void *, const int16_t *pcm, size_t samples) {
  if (!speaker_open)
    return ESP_ERR_INVALID_STATE;
  int16_t stereo[CHUNK * 2];
  const int64_t deadline = esp_timer_get_time() + 500000;
  while (samples) {
    const auto count = std::min(samples, CHUNK);
    speaker_stereo(pcm, stereo, count);
    const int64_t left_ms = (deadline - esp_timer_get_time()) / 1000;
    if (left_ms <= 0)
      return ESP_ERR_TIMEOUT;
    size_t written = 0;
    const size_t bytes = count * 2 * sizeof(int16_t);
    const auto result = i2s_channel_write(tx, stereo, bytes, &written, left_ms);
    if (result != ESP_OK || written != bytes)
      return result == ESP_OK ? ESP_FAIL : result;
    pcm += count;
    samples -= count;
  }
  return ESP_OK;
}

uint32_t audio_starvations(void *) {
  portENTER_CRITICAL(&counter_lock);
  const uint32_t value = queue_overflows;
  portEXIT_CRITICAL(&counter_lock);
  return value;
}

AudioDmaCounters audio_dma_counters() {
  portENTER_CRITICAL(&counter_lock);
  AudioDmaCounters value{sent_blocks, zero_blocks, queue_overflows};
  portEXIT_CRITICAL(&counter_lock);
  return value;
}

int audio_get_volume() {
  if (!volume_lock)
    return volume;
  xSemaphoreTake(volume_lock, portMAX_DELAY);
  const int value = volume;
  xSemaphoreGive(volume_lock);
  return value;
}

esp_err_t audio_set_volume(int percent) {
  percent = std::clamp(percent, 0, 100);
  if (volume_lock)
    xSemaphoreTake(volume_lock, portMAX_DELAY);
  volume = percent;
  esp_err_t err = ESP_OK;
  if (speaker_open && speaker && esp_codec_dev_set_out_vol(speaker, percent) != 0)
    err = ESP_FAIL;
  if (volume_lock)
    xSemaphoreGive(volume_lock);
  return err;
}
} // namespace board
