# Core integration（核心集成）

Ningning-live-esp32 的核心是 `components/live_esp32`：它实现上游
openai-live-esp32 的 `live_esp32_*` API，内部是阿里云百炼
Qwen Omni Realtime 的 WebSocket 客户端。板级代码只提供音频回调
和联网，不感知后端协议。

## 接入你的板子

把 `components/live_esp32` 加入 ESP-IDF 工程的
`EXTRA_COMPONENT_DIRS`，在 `main` 组件的 `REQUIRES` 里加
`live_esp32`。组件依赖 `espressif/esp_websocket_client`
（见 `components/live_esp32/idf_component.yml`，由组件管理器拉取）、
`json`、`mbedtls`、`esp_timer`。

音频回调交换 24kHz、16bit、单声道 PCM；核心内部把麦克风音频
降采样到 16kHz 上行，模型返回的 24kHz 音频经播放缓冲后回调
`write`。回调运行在独立任务上，必须在一秒内返回。

```c
static live_esp32_config_t config = {
    .api_key = NINGNING_API_KEY,       // 百炼 API Key（secrets 头文件）
    .model = NINGNING_MODEL,           // 默认 qwen3.8-omni-flash-realtime
    .endpoint = NINGNING_ENDPOINT,     // wss 基地址，不带 ?model=
    .voice = NINGNING_VOICE,
    .instructions = "你是一个友好的中文语音助手，回答简短。",
    .audio_open = board_audio_open,
    .audio_close = board_audio_close,
    .read = board_audio_read,          // 24kHz PCM 输入
    .write = board_audio_write,        // 24kHz PCM 输出
};
ESP_ERROR_CHECK(live_esp32_init(&config));
// Wi-Fi 拿到 IP 后：
live_esp32_start();
```

`endpoint` 为 NULL 时使用旧版 DashScope 端点
`wss://dashscope.aliyuncs.com/api-ws/v1/realtime`；百炼北京地域
业务空间请填
`wss://<WorkspaceId>.cn-beijing.maas.aliyuncs.com/api-ws/v1/realtime`。
核心会自动拼上 `?model=<model>` 并带 `Authorization: Bearer` 头。

## 协议映射

| 方向 | 事件 | 说明 |
| --- | --- | --- |
| 出 | `session.update` | 模态、音色、PCM16 格式、semantic VAD、提示词、工具 |
| 出 | `input_audio_buffer.append` | base64 PCM16 16kHz 麦克风音频 |
| 出 | `response.cancel` | 插话打断（本地同时停播；待真机实测） |
| 出 | `conversation.item.create` + `response.create` | 工具结果回传 |
| 入 | `session.created/updated` | 会话就绪 |
| 入 | `input_audio_buffer.speech_started` | 触发本地停播与打断 |
| 入 | `response.audio.delta` | base64 PCM16 24kHz 模型音频 |
| 入 | `response.audio_transcript.delta` | 助手字幕 |
| 入 | `response.done` | 本轮结束，含 token 用量 |
| 入 | `error` | 服务端错误，写入 status |

纯协议小工具（URI 拼接、24k→16k 降采样）在
`components/live_esp32/qwen_protocol.hpp`，有主机侧单元测试
`tests/test_qwen_protocol.cpp`。

## 不支持的上游能力

`capture_video`、`exchange_sdp`、`instant_connect`、`capture_photo`
以及 `responses_*` 委托字段是 OpenAI 专属，保留字段仅为 API 兼容，
本传输层忽略或返回 `ESP_ERR_NOT_SUPPORTED`。jitter/burst/peer/photo
诊断同样返回不支持；`live_esp32_audio_test` 是本地麦克风→喇叭
回环测试，可用。

## 安全

示例把 Key 编进固件仅供调试。生产环境请自建网关持有百炼 Key，
设备只带设备令牌连接网关。secrets 头文件、固件、flash 备份
不要外传。
