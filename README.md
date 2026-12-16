# iot-claw

iot-claw 是一个用 C 实现的精简版 PicoClaw 风格 IoT AI 助手：终端 TUI 交互、OpenAI 兼容模型、JSONL 会话记忆、基于 `SKILL.md` 的天气技能，以及可选的 Lua 工具扩展。

## 模块结构

```
main.c                 命令行参数解析
claw.c/.h              配置装配、mongoose 事件循环、生命周期
agent.c/.h             agent 状态机与工具调用循环
config.c/.h            配置加载与校验
secret.c/.h            API Key 解析与脱敏
extension/
  memory.c/.h          JSONL 会话历史（append-only）
  skills.c/.h          SKILL.md 扫描与提示构建
  shell.c/.h           受控 shell 子进程执行
  tools.c/.h           工具注册表、OpenAI schema、Lua 工具
  tool_worker.c/.h     工具子线程 + mongoose mg_wakeup 结果回传
provider/
  openai.c/.h          OpenAI 兼容 Chat Completions
channel/
  channel.c/.h         channel 抽象
  tui.c/.h             终端行式交互（事件驱动）
  mqtt.c/.h            MQTT 客户端通道（重连、保活、订阅/发布）
  wechat.c/.h          微信 iLink Bot 通道（getupdates 长轮询 + sendmessage）
utils/
  cJSON.c/.h           JSON 库
  mongoose.c/.h        网络/事件/内置 TLS（MG_TLS_BUILTIN）
  http_client.c/.h     异步 HTTP(S) 客户端
  fs_util.c/.h         目录创建工具
workspace/
  skills/weather/SKILL.md
  tools/text_stats.lua
```

## 依赖与构建

需要：

- C 编译器（GCC，gnu11）与 `make`
- Lua 开发头文件和库（`-llua`，参考 iot-rpcd）
- `curl`（天气 skill 执行查询用）

```bash
make
make test-unit
make test-integration
make test
```

> 仓库中的 `utils/cJSON.*` 与 `utils/mongoose.*` 是随项目提供的基础库源码，构建直接编译它们，不依赖 libiot。

## 配置

复制 `config.example.json` 为 `config.json`（已被 `.gitignore` 忽略）并按需修改：

```json
{
  "model": "gpt-4o-mini",
  "api_base": "https://api.openai.com/v1",
  "api_key": "",
  "workspace": "./workspace",
  "session": "tui",
  "max_tool_iterations": 8,
  "max_history_messages": 40,
  "request_timeout_sec": 60,
  "shell": {
    "enabled": true,
    "timeout_sec": 15,
    "max_output_bytes": 65536,
    "cwd": ""
  }
}
```

- API Key 推荐通过环境变量 `IOT_CLAW_API_KEY` 提供，环境变量优先于配置文件中的 `api_key`；不要把真实 Key 提交到仓库。
- `api_base` 指向 OpenAI 兼容服务（默认 `https://api.openai.com/v1`，请求自动拼接 `/chat/completions`）。
- HTTPS 使用 mongoose 内置 TLS（`MG_TLS_BUILTIN`）加密连接，通过 `opts.name` 发送 SNI 主机名并跳过证书校验（`skip_verification = true`），不依赖 OpenSSL 或系统 CA 文件。
- `workspace` 下包含 `skills/`、`tools/` 和运行时自动创建的 `sessions/`（JSONL 会话历史）。
- `max_history_messages` 按 OpenAI 单条消息计数，仅在内存/请求中按完整用户轮次裁剪；磁盘 JSONL 保持追加式，`/clear` 才会清空。
- `shell.cwd` 留空时默认使用 `workspace` 目录。
- `mqtt` 通道：参考 `iot-rpcd`/`iot-http` 的 mongoose MQTT 事件循环与定时重连/保活模式，订阅 `req_topic`（支持纯文本或 `{"prompt":"...","reply_topic":"..."}` JSON），回复发布到 `resp_topic` 或指定 `reply_topic`。
- `wechat` 通道：参考 PicoClaw 微信 iLink Bot REST API，通过 `ilink/bot/getupdates` 异步长轮询接收文本/语音转写消息，通过 `ilink/bot/sendmessage` 回复；Token 支持配置 `wechat.token` 或环境变量 `IOT_CLAW_WECHAT_TOKEN`。
- 设置 `"tui_enabled": false` 时可无终端后台运行（仅启用 MQTT/微信通道）。

### 命令行

```bash
./iot-claw [-c config.json] [-w workspace] [-s session] [-v level] [-h]
```

- `-c PATH`：配置文件路径，默认 `./config.json`（不存在时使用默认值并从环境变量读取 Key）
- `-w DIR`：覆盖 workspace 目录
- `-s KEY`：覆盖会话 key，默认 `tui`
- `-v LEVEL`：mongoose 日志级别（0..4）
- `-h`：显示帮助

## TUI 使用

启动后显示 `you> ` 提示符，输入内容回车发送。命令：

- `/help`：查看命令帮助
- `/stop`：立即终止当前正在进行的对话轮次（丢弃本轮暂存与在途回调，不退出进程）
- `/clear`：清空当前会话历史（内存与 JSONL）
- `/exit`：立即退出程序（Ctrl-D/EOF 会在当前任务完成后退出）

同一个 channel 同时只执行一个任务；任务进行中再输入普通提示会收到 `error> busy: current task is still running` 并忽略该行。失败/超时的轮次整体丢弃，不会污染历史。

## 技能（Skills）

技能位于 `workspace/skills/<name>/SKILL.md`，支持简单 YAML frontmatter：

```markdown
---
name: weather
description: Get current weather and forecasts.
---

# Weather
...
```

启动时加载所有技能名称、描述和正文并注入系统提示。内置天气技能在 `workspace/skills/weather/SKILL.md`，沿用 PicoClaw 的 `curl` 查询方式（`wttr.in` / Open-Meteo），通过 `shell` 工具执行。

## Lua 工具扩展

`workspace/tools/*.lua` 中每个脚本声明一个同步工具，返回包含 `name`、`description`、`parameters`（JSON Schema 形式的 Lua table）和 `handler` 的 table：

```lua
return {
  name = "text_stats",
  description = "Count words and characters in the given text.",
  parameters = {
    type = "object",
    properties = { text = { type = "string", description = "Text to analyze" } },
    required = { "text" }
  },
  handler = function(args)
    local s = tostring(args.text or "")
    local words = 0
    for _ in string.gmatch(s, "%S+") do words = words + 1 end
    return { words = words, chars = #s }
  end
}
```

- 每次调用使用独立 `lua_State`，只开放安全标准库（base/table/string/math/utf8），不开放 `io`、`os`、`package`、`debug`、`coroutine`，并屏蔽 `pcall`、`xpcall`、`load`、`dofile`、`loadfile`，使指令上限错误无法被 Lua 捕获；同时限制 Lua 内存（8 MiB）、指令数（100000）和结果大小（1 MiB）防止死循环或资源耗尽。
- 语法错误、缺字段、重名脚本会被跳过并记录警告。
- 示例文件见 `workspace/tools/text_stats.lua`。

## 并发模型

- **主线程**：mongoose 单线程事件循环；所有 provider/channel 网络通信与 TLS、TUI 输入、agent 状态机、memory、配置和工具结果回调都在主线程。
- **每个 channel 单任务**：同一 channel 同时最多一个进行中的任务；一个任务内的多轮工具调用按顺序串行执行。
- **工具子线程**：工具调用（`shell` 或 Lua 工具）通过 detached pthread 子线程执行；子线程把结果放入互斥保护的结果队列，并用 mongoose `mg_wakeup` 发送小通知；主线程在 `MG_EV_WAKEUP` 中排空队列、调用回调并继续 agent 流程。大结果不会经过唤醒 socketpair，避免被截断。
- **退出**：等待 active 工具线程结束后再释放资源。

## 安全警告

`shell` 工具会把命令执行能力交给模型（`/bin/sh -c`），**请只在可信环境和可信模型配置下使用**。已做的限制：

- 默认 15 秒超时，超时杀死整个子进程组；
- 输出上限默认 65536 字节，超出截断；
- 默认工作目录为 workspace；
- 子进程使用环境变量白名单，绝不传递 `IOT_CLAW_API_KEY` 或名称含 `KEY`/`SECRET`/`TOKEN` 的变量；
- API Key 日志与错误信息脱敏。

仍可通过配置 `"shell": {"enabled": false}` 关闭 `shell` 工具（天气技能将无法执行）。不要在不信任的输入或生产设备上开放无约束 shell。

## 手动验证天气查询

1. `cp config.example.json config.json`，设置 `model`、`api_base`，不要写入真实 Key。
2. `export IOT_CLAW_API_KEY=sk-...`
3. 构建并启动：`make && ./iot-claw -c config.json -w ./workspace`
4. 在 `you> ` 后输入：`成都今天天气怎么样`
5. 预期模型读取 `weather` 技能，通过 `shell` 工具执行 `curl` 访问 `wttr.in` 或 Open-Meteo，并返回包含匹配位置的天气结果；会话保存在 `workspace/sessions/tui.jsonl`。

## 测试

- 单元测试覆盖 config/secret、memory、skills、shell、tools/Lua、tool worker、HTTP/OpenAI provider。
- 集成测试（`tests/test_integration.py`）使用本地 mock OpenAI 与 mock 天气服务，覆盖 TUI 普通对话、持久化/清理、忙碌单任务与 EOF、错误/超时恢复、天气 shell curl 链路、Lua 工具和 max_tool_iterations 限制。
- 测试不依赖真实 API Key 或外网。
