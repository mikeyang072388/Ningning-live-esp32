# Waveshare ESP32-S3-Touch-LCD-4B Live Voice

Standalone Live Voice example for the **Waveshare ESP32-S3-Touch-LCD-4B**:
ESP32-S3, 16 MB flash, 8 MB octal PSRAM, 480 × 480 ST7701 RGB LCD, GT911
touch, ES8311 speaker codec and ES7210 microphone ADC, TCA9554 IO expander,
AXP2101 PMIC.

It is a different board from the rectangular 1.8 V2 in
[`examples/waveshare`](../waveshare) and from the round 1.75 in
[`examples/waveshare_round`](../waveshare_round). Firmware images are not
interchangeable.

This example reuses the standalone board abstraction of the round-board
example and depends on the Waveshare BSP component
`waveshare/esp32_s3_touch_lcd_4b` for display, touch, I2C, IO expander and
the ES8311/ES7210 path. Audio is 24 kHz stereo I2S with the front microphone
pair selected in the ES7210; the speaker power amplifier is enabled through
TCA9554 EXIO3.

## Build and flash (ESP-IDF 5.5.6)

Keep credentials outside the checkout:

- `api-key`: your Aliyun Bailian API key on one line.
- `wifi.json`: `{"networks":[{"ssid":"YOUR_SSID","password":"YOUR_PASSWORD"}]}`.

```sh
python tools/prepare_waveshare_lcd4b.py \
  --key-file "$HOME/.config/ningning-live-esp32/api-key" \
  --wifi-file "$HOME/.config/ningning-live-esp32/wifi.json"
export NINGNING_PRIVATE_DIR="$HOME/.cache/ningning-live-waveshare-lcd4b/private"
idf.py -C examples/waveshare_lcd4b set-target esp32s3
idf.py -C examples/waveshare_lcd4b build
idf.py -C examples/waveshare_lcd4b -p YOUR_PORT flash monitor
```

The board's USB-C port is a CH343 USB-UART bridge on UART0. The console and
the `live ...` command lines both use UART0 at 115200 baud. BOOT (GPIO0)
toggles a voice session; the touchscreen Start/Stop button works too.

## Commands

| UART command | Action |
| --- | --- |
| `live start`, `live stop` | Start or stop a real Live voice session |
| `live mute`, `live unmute` | Control microphone transmission |
| `live volume [0..100]` | Query or set the speaker volume (also `-`/`+` on screen and the `set_volume` voice tool) |
| `live ask <text>` | Send a typed user turn and request a reply (audio receive test) |
| `live status` | Session, audio, packet, and Wi-Fi counters |
| `live timing` | Startup stage timing |
| `live diagnostics` | Heap counters (total/internal/DMA/PSRAM) and queued audio |
| `live audio-test` | Opus speaker test, measured by the microphones |
| `live jitter-test` | Deterministic local playout test |
| `live burst-test` | Local arrival stalls/bursts; no API session |
| `live peer-test` | Transport create/destroy cycles |
| `live wifi-next` | Try another saved Wi-Fi profile after the call |
| `live screenshot` | Capture the current screen while idle |
| `live tone` | Play a local 5 s 523 Hz tone without network or microphone |
| `live tone-loop` | Play the tone while recording it with the onboard mics |
| `live http <url>` | Stream an HTTP URL and log receive throughput/stalls |

Audio transport notes:

- Speaker volume is adjustable: touchscreen `-`/`+` buttons (bottom corners,
  10% per tap, value shown top-right), the `set_volume` function tool (the
  model calls it on "声音大一点/调到 50", schema verified against the Bailian
  realtime endpoint), or the UART `live volume` command.

- The session requests `output_audio_format: "opus"` (Ogg Opus, measured
  ~15 kbps / 1.9 KB/s) and decodes it with `espressif/esp_audio_codec`.
  Raw PCM16 would need 48 KB/s; this board's 2.4 GHz link only sustained
  about 40–50 KB/s with multi-hundred-millisecond to multi-second stalls.
- Playback prefills `playout_buffer_ms` (set to 1.5 s in this example, with
  a 3 s maximum wait) of decoded audio before the first I2S write, so the
  periodic receive stalls do not starve the speaker.
- Microphone PCM is uploaded in 100 ms batches (five 20 ms frames per
  `input_audio_buffer.append` message) to cut WebSocket lock contention.
- `esp_websocket_client` keeps its default single lock. The
  `ESP_WS_CLIENT_SEPARATE_TX_LOCK` option lets two tasks touch the same
  mbedtls connection concurrently, which is not thread-safe and caused
  `esp-aes: Failed to allocate memory` disconnects in testing.
- Forcing 802.11b/g-only did not fix the stalls on this AP (it made the
  association `phy: bg` and playback underran more), so the example keeps
  802.11bgn with 20 MHz bandwidth.
- The WebSocket task stack is 32 KB and lives in PSRAM
  (`CONFIG_ESP_WS_CLIENT_TASK_STACK_IN_EXT_RAM`); mic/play/tool worker
  stacks also use PSRAM, leaving internal RAM for the TLS DMA buffers.

Acoustic echo cancellation is not implemented. Speaker audio will be picked
up by the microphones unless volume is low or the device is acoustically
isolated.

## Pinout (from the BSP)

- I2C: SDA GPIO47, SCL GPIO48
- I2S: MCLK GPIO5, BCLK GPIO16, WS GPIO7, DOUT GPIO6, DIN GPIO15
- RGB LCD: PCLK GPIO9, VSYNC GPIO3, HSYNC GPIO46, DE GPIO17, data GPIO40/41/42/2/1/21/8/18/45/38/39/10/11/12/13/14
- Backlight: GPIO4 (LEDC); LCD init 3-wire SPI through TCA9554 EXIO0/1/2
- Speaker power amplifier enable: TCA9554 EXIO3
- Touch: GT911 on I2C (BSP), BOOT button GPIO0

## License

Same license and third-party notices as the repository. The Waveshare BSP
component has its own license (`Waveshare-ESP32-components`); check
`THIRD_PARTY_NOTICES.md` before redistributing firmware.
