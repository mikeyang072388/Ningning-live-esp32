# Ningning-live-esp32

> **实验性开源项目。** 专为 ESP32 开发的实时语音对话 SDK：国内模型直连、
> 中文优先、能打断、便宜。尚未完成逐板硬件验证，接口可能变化。

**插上板子，烧上固件，你的 ESP32 就开始说话。**

不用海外账号，不用梯子，不用把语音识别、大模型、语音合成三段自己拼起来。
Ningning-live-esp32 把一块 ESP32-S3 开发板直接连上阿里云百炼的
Qwen Omni Realtime 实时语音大模型：你开口，它边听边想边说；你插话，
它立刻停下来听你说。一分钟对话的模型成本在分币量级（以百炼控制台
当前价格为准）。

本项目基于 [openai/openai-live-esp32](https://github.com/openai/openai-live-esp32)
的板级框架改写（Apache-2.0，保留上游归属，见 LICENSE 与 NOTICE），
与 OpenAI 无隶属关系。原项目的板级示例、字幕 UI、音频回调和配置结构
原样保留，只把底层的 OpenAI Live WebRTC 传输层换成了国内模型的
WebSocket 客户端——所以上游支持的板子，这里都有现成的示例工程。

## 特性

- **国内模型直连**：阿里云百炼 Qwen Omni Realtime（默认
  `qwen3.8-omni-flash-realtime`），WebSocket 一条连接，国内网络直接通。
- **端到端语音**：听说一体，不是 ASR→LLM→TTS 三段拼接；服务端
  semantic VAD 判断轮次，支持插话打断（本地停播 + `response.cancel`，
  待硬件实测）。
- **中文优先**：默认中文系统提示词与音色，字幕 UI 沿用上游的中日文
  字幕渲染。
- **板级示例齐全**：Waveshare ESP32-S3-Touch-AMOLED-1.8 V2 / 1.75、
  Waveshare ESP32-S3-Touch-LCD-4B、M5Stack CoreS3 LITE、StackChan、
  ESP-Mosaico、Sonatino 无屏耳机板
  （改写后尚未逐板验证，见下方状态说明）。
- **工具调用**：板端函数工具回调接口保留，映射到通义 function
  calling（实验性，待实测）。
- **便宜**：实时语音按 token 计费，公开实测约一分钱一分钟量级；
  没有待机费，空会话不计费。正式价格以百炼控制台为准。

## 架构

```
┌────────────── ESP32-S3 板子 ──────────────┐
│ 麦克风 → 24kHz PCM → 降采样 16kHz ──┐     │
│ 喇叭  ← 24kHz PCM ← 播放缓冲 ──────┐│     │
│ 字幕 UI / 触摸 / 板端工具回调       ││     │
│ components/live_esp32（本项目核心）  ││     │
└────────────────────────────────────││─────┘
                          WSS 长连接 ││ base64 PCM16
┌────────────────────────────────────▼▼─────┐
│ 阿里云百炼 Qwen Omni Realtime             │
│ 听说一体大模型：VAD / 理解 / 生成 / 合成  │
└───────────────────────────────────────────┘
```

核心只有一层：`components/live_esp32` 实现上游的 `live_esp32_*` API
（音频回调进出 24kHz 16bit 单声道 PCM），内部完成 WebSocket 建连、
`session.update` 会话配置、麦克风音频上行、模型音频下行播放、
字幕与用量统计。板级示例只依赖这个 API，不感知后端是谁。

## 快速开始

1. **开百炼**：在阿里云百炼控制台开通 Qwen Omni Realtime，拿到
   API Key。北京地域业务空间的端点形如
   `wss://<WorkspaceId>.cn-beijing.maas.aliyuncs.com/api-ws/v1/realtime`；
   旧版 DashScope 端点 `wss://dashscope.aliyuncs.com/api-ws/v1/realtime`
   作为默认备选。Key 与地域必须一致。
2. **准备配置**：以 Sonatino 为例（其他板换对应 `prepare_*.py`）：

   ```bash
   export DASHSCOPE_API_KEY=<你的百炼 API Key>
   export NINGNING_ENDPOINT=wss://<WorkspaceId>.cn-beijing.maas.aliyuncs.com/api-ws/v1/realtime
   python3 tools/prepare_sonatino.py --wifi-file wifi.json
   ```

   脚本把 Key、模型、端点、音色和 Wi-Fi 写入仓库外的私有目录
   `ningning_secrets.h`（权限 600，已被 .gitignore 覆盖），
   **Key 不进仓库**。
3. **编译烧录**（ESP-IDF 5.5.x）：

   ```bash
   cd examples/sonatino
   idf.py set-target esp32s3
   idf.py build
   idf.py -p <串口> flash monitor
   ```

4. 上电连上 Wi-Fi，按板子说明启动会话（触摸 Start / 按键），
   开口说话。

## 配置

通过准备脚本的环境变量或 `live_esp32_config_t` 字段配置：

| 配置 | 环境变量 | 默认 |
| --- | --- | --- |
| API Key | `DASHSCOPE_API_KEY` | 必填 |
| 模型 | `NINGNING_MODEL` | `qwen3.8-omni-flash-realtime` |
| 端点 | `NINGNING_ENDPOINT` | DashScope 旧端点（北京地域请改业务空间端点） |
| 音色 | `NINGNING_VOICE` | `Tina` |
| 系统提示词 | `config.instructions` | 中文简短助手 |
| 播放缓冲 | `config.playout_buffer_ms` | 120ms |

## 安全说明

示例固件会把 API Key 编进固件，只适合个人开发调试。**生产环境请
自建网关**：设备用设备令牌连你的网关，网关持有百炼 Key 并转发
音频——Key 不进固件，还能限流、记用量、切换模型。不要把生成的
secrets 头文件、固件或 flash 备份发给任何人。

## 与小智 / OpenAI 版的区别

| | Ningning-live-esp32 | 小智 | openai-live-esp32 |
| --- | --- | --- | --- |
| 后端 | 百炼通义实时模型 | 自建服务端拼 ASR+LLM+TTS | OpenAI Live |
| 国内直连 | ✅ | ✅ | ❌ 需海外出口 |
| 对话方式 | 端到端、可打断 | 三段式流水线 | 端到端、可打断 |
| 离线唤醒词 | ❌（路线图中） | ✅ ESP-SR | ❌ |
| 换模型 | 通义实时系列 | 任意 ASR/LLM/TTS | 仅 OpenAI |
| 成本 | 约分币/分钟量级 | 服务器+各 API | $0.05/分钟起 |

## 当前状态与路线图

已完成：核心传输层改写（WebSocket + 通义协议）、示例与工具脚本
命名同步、主机侧协议单元测试。**未完成/待实测**：ESP-IDF 完整
编译、逐板硬件对话验证、打断与工具调用的真机行为、延迟实测。
上游的摄像头视频轨、Instant Connect、拍照工具等 OpenAI 专属能力
在本项目中明确不支持（接口保留，调用返回不支持或被忽略）；
StackChan Cinema 的离线素材准备工具因依赖 OpenAI 已移除，
该示例的语音部分仍可按普通 StackChan 方式准备。

路线图：ESP-SR 离线唤醒词、AEC 回声消除、豆包 SeedDuplex 后端、
自建网关参考实现、更多板卡验证。

## 许可证与致谢

Apache License 2.0。基于 openai/openai-live-esp32 改写，保留其
LICENSE、NOTICE 与第三方声明；个别板级组件有乐鑫/厂商限制条款，
量产前请逐项核对 THIRD_PARTY_NOTICES.md。本项目与 OpenAI、
阿里云均无隶属关系，模型服务条款以各厂商官方页面为准。
