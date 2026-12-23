# iot-claw

iot-claw 是一个用 C 实现的精简版 IoT AI 助手：终端 TUI 交互、OpenAI 兼容模型、JSONL 会话记忆、基于 `SKILL.md` 的天气技能，以及可选的 Lua 工具扩展。

## 模块结构

```
main.c                 命令行参数解析
claw.c/.h              配置装配、mongoose 事件循环、生命周期
agent.c/.h             agent 状态机与工具调用循环
config.c/.h            配置加载与校验
secret.c/.h            API Key 解析与脱敏
extension/
  memory.c/.h          JSONL 会话历史（append-only）、双水位摘要压缩与应急截断
  skills.c/.h          SKILL.md 扫描与提示构建
  shell.c/.h           受控 shell 子进程执行（白名单环境、超时强杀、deny_patterns）
  tools.c/.h           工具注册表、OpenAI schema、内置 read_file/write_file 与 Lua 工具
  cron.c/.h            持久化定时任务（at_sec / every_sec，落盘至 cron/jobs.json）
  tool_worker.c/.h     工具子线程 + mongoose mg_wakeup 结果回传
provider/
  openai.c/.h          OpenAI 兼容 Chat Completions
channel/
  channel.c/.h         channel 抽象
  tui.c/.h             终端行式交互（事件驱动）
  mqtt.c/.h            MQTT 客户端通道（重连、保活、订阅/发布）
  wechat.c/.h          微信 iLink Bot 通道（getupdates 长轮询 + sendmessage）
  wecom.c/.h           企业微信 AI Bot WebSocket 长连接通道（aibot_subscribe + 流式回复）
utils/
  cJSON.c/.h           JSON 库
  mongoose.c/.h        网络/事件/TLS（默认 wolfSSL，支持 TLS=wolfssl|mbedtls|openssl|builtin）
  http_client.c/.h     异步 HTTP(S) 客户端
  fs_util.c/.h         目录创建工具
workspace/
  AGENT.md               系统提示词（不存在时回退内置默认提示词）
  SOUL.md                助手人格与原则（可选，自动拼入系统提示词）
  USER.md                用户信息与偏好（可选，自动拼入系统提示词）
  memory/MEMORY.md       跨会话长期记忆（可选，上限 2 KB，超限时保留最新内容，支持热加载；也兼容 workspace/MEMORY.md）
  skills/weather/SKILL.md
  tools/text_stats.lua
```

## 系统架构与业务时序

### 系统模块图

```mermaid
flowchart TD
    Main["main.c (CLI 参数解析)"] --> Claw["claw.c (装配与 mg_mgr 主事件循环)"]
    Claw --> Config["config.c (配置加载与校验)"]
    Claw --> Secret["secret.c (密钥解析、环境擦除与脱敏)"]

    subgraph Channels["通道层 (channel/)"]
        TUI["tui.c (stdin 读线程 + socketpair + SSE 流式输出)"]
        MQTT["mqtt.c (MQTT v5 客户端 + reply_topic 路由)"]
        WeChat["wechat.c (iLink 长轮询 + typing 状态 + 发送重试队列)"]
        WeCom["wecom.c (企业微信 WebSocket 长连接 + 流式回复)"]
    end

    Claw --> Channels
    Channels <-->|"channel_ops / on_message / bind_turn / unbind_turn"| Agent["agent.c (agent_core + 提示词热加载 + 每通道状态机)"]

    subgraph Extensions["扩展层 (extension/)"]
        Memory["memory.c (按 peer 隔离的 JSONL 持久化、双水位摘要与应急降级)"]
        Skills["skills.c (SKILL.md 解析与系统提示构建)"]
        Tools["tools.c (工具注册表 + 沙箱 read_file/write_file + OpenAI Schema)"]
        Shell["shell.c (进程组隔离 + 白名单环境 + deny_patterns + 超时/取消)"]
        Lua["lua_tool.c (受限 Lua 沙箱 + 内存/指令/深度限制)"]
        Cron["cron.c (持久化定时任务 + 1s 调度器)"]
        Worker["tool_worker.c (按启用通道数自适应工作池 + mg_wakeup 通知)"]
    end

    Claw -->|"1s 定时触发"| Cron
    Cron -.->|"空闲时派发提示"| Agent
    Agent --> Memory
    Agent --> Skills
    Agent --> Worker
    Worker --> Tools
    Tools --> Shell
    Tools --> Lua
    Tools --> Cron

    subgraph ProviderNet["模型与网络层 (provider/ & utils/)"]
        OpenAI["openai.c (Chat Completions + SSE 增量解析 + 429/5xx 退避重试)"]
        HTTP["http_client.c (异步 HTTP/HTTPS + Chunked SSE + 系统 DNS)"]
        Mongoose["mongoose.c (事件循环 + mbedTLS + MQTT + WebSocket)"]
    end

    Agent <-->|"provider_chat / stream / cancel"| OpenAI
    OpenAI --> HTTP
    WeChat --> HTTP
    HTTP --> Mongoose
    MQTT --> Mongoose
    WeCom --> Mongoose
    Worker -.->|"mg_wakeup 回传主线程"| Mongoose
```

### 业务时序图

```mermaid
sequenceDiagram
    participant User as 用户 (TUI / MQTT / 微信 / 企业微信)
    participant Ch as Channel (tui / mqtt / wechat / wecom)
    participant Agent as Agent 状态机 (agent.c)
    participant Mem as Memory (memory.c)
    participant LLM as OpenAI Provider + HTTP
    participant Worker as Tool Worker (自适应工作池)

    User->>Ch: 发送消息或命令
    Ch->>Agent: on_message(ch, text)

    alt 空闲只读命令 (/help, /skills, /tools, /stop)
        Agent->>Ch: 直接回复命令结果 (不占用 peer 槽位)
        Ch-->>User: 返回结果
    else 任务运行中收到 /stop
        alt 同一个 peer (或 TUI)
            Agent->>LLM: provider_cancel()
            Agent->>Worker: tool_executor_cancel()
            Agent->>Ch: channel_unbind_turn() + 发送 stopped 并重置轮次
            Ch-->>User: stopped
        else 其他 peer
            Agent->>Ch: 发送 busy (不中断当前任务)
            Ch-->>User: busy
        end
    else 普通对话消息 (或 /compact)
        Agent->>Mem: select_peer_memory(peer) (LRU 隔离会话)
        Agent->>Ch: channel_bind_turn() (绑定回复目标 / 开启 typing 或开流)
        opt 历史达到条数或字节高水位 (或 /compact)
            Agent->>LLM: 摘要压缩旧轮次 (AGENT_WAIT_COMPACT)
            LLM-->>Agent: summary
            Agent->>Mem: memory_apply_compaction() (写摘要对并落盘)
        end
        Agent->>Agent: 热检查 AGENT/SOUL/USER/MEMORY.md, 状态 -> AGENT_WAIT_LLM
        Agent->>LLM: provider_chat_stream_async / provider_chat_async

        opt 流式输出 (TUI / 企业微信 SSE)
            LLM-->>Agent: on_llm_delta(chunk)
            Agent-->>Ch: channel_send_delta(chunk)
            Ch-->>User: 实时推送增量内容
        end

        LLM-->>Agent: on_llm_result(assistant_msg)

        loop 存在 tool_calls (上限 max_tool_iterations / 512 次)
            Agent->>Agent: 暂存 assistant tool_calls, 状态 -> AGENT_WAIT_TOOL
            Agent->>Worker: tool_executor_run_ex(name, args)
            Worker->>Worker: 子线程执行 shell 或 Lua 沙箱工具
            Worker-->>Agent: mg_wakeup -> on_tool_done(result)
            Agent->>Agent: 追加 tool 结果至 staged
            Agent->>LLM: 携历史与工具结果再次请求模型
            LLM-->>Agent: on_llm_result(next_msg)
        end

        Agent->>Mem: memory_append_turn(staged) (写 JSONL)
        Agent->>Ch: channel_send(reply) / channel_send_end() + channel_unbind_turn()
        Ch-->>User: 返回最终回复
        Agent->>Agent: 清理 staged, 状态 -> AGENT_IDLE
    end
```

## 依赖与构建

需要：

- C 编译器（GCC，gnu11）与 `make`
- Lua 5.1 开发头文件和库（可选，默认 `ENABLE_LUA=0` 关闭；如需启用 Lua 工具，可通过 `make ENABLE_LUA=1` 开启，Makefile 自动通过 `pkg-config` 检测 `lua5.1` / `-llua5.1`）
- TLS 后端（通过 `TLS=` 选择，默认 `wolfssl`）：
  - `TLS=wolfssl`（默认）：wolfSSL 开发库（需启用 `--enable-opensslextra` 兼容层，自动通过 `pkg-config` 获取并补充 `-I<includedir>/wolfssl -include wolfssl/options.h`）
  - `TLS=mbedtls`：mbedTLS 开发库（`mbedtls` / `mbedx509` / `mbedcrypto`）
  - `TLS=openssl`：OpenSSL 开发库（`libssl` / `libcrypto`）
  - `TLS=builtin`：mongoose 内置 TLS（无外部 TLS 库依赖）
- `curl`（天气 skill 执行查询用）

```bash
make                        # 默认 TLS=wolfssl, ENABLE_LUA=0（不依赖 liblua5.1）
make ENABLE_LUA=1           # 开启 Lua 工具（需要 liblua5.1）
make TLS=mbedtls test       # 使用 mbedTLS 后端构建并测试
make TLS=builtin test       # 使用内置 TLS 后端构建并测试
make test-unit
make test-integration
make test
make test-faults            # 本机故障注入回归，需要链接器支持 --wrap，使用普通用户运行
```

交叉编译示例（传入 `CROSS_COMPILE` / `STAGING_DIR` / `PKG_CONFIG_SYSROOT_DIR` 时自动禁用宿主机 `/usr/include` 与 `/usr/local` 路径探测）：

```bash
STAGING_DIR=/path/to/staging_dir \
PKG_CONFIG_SYSROOT_DIR=/path/to/staging_dir/target-xxx \
PKG_CONFIG_LIBDIR=/path/to/staging_dir/target-xxx/usr/lib/pkgconfig \
make CROSS_COMPILE=/path/to/toolchain/bin/aarch64-openwrt-linux-musl- TLS=wolfssl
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
  "sessions_dir": "",
  "max_tool_iterations": 128,
  "max_history_messages": 128,
  "max_history_bytes": 65536,
  "request_timeout_sec": 60,
  "shell": {
    "enabled": true,
    "timeout_sec": 600,
    "max_output_bytes": 65536,
    "cwd": "",
    "deny_patterns": ["rm -rf", "rm -fr", "mkfs", "dd if=", "/dev/sd", "shutdown", "reboot"]
  },
  "tui": {
    "enabled": true,
    "session": "tui"
  }
}
```

- daemon 和 TUI 的配置文件路径最长为 511 字节。配置文件读写上限为 1 MiB，包含 JSON 格式化产生的空白和末尾换行。保存超限时保留原文件。
- API Key 推荐通过环境变量 `IOT_CLAW_API_KEY` 提供，环境变量优先于配置文件中的 `api_key`；不要把真实 Key 提交到仓库。
- `api_base` 指向 OpenAI 兼容服务（默认 `https://api.openai.com/v1`，请求自动拼接 `/chat/completions`）；TUI 与企业微信通道默认开启 SSE 流式输出（若服务端返回普通 JSON 则自动兼容），MQTT/微信通道使用整段回复。对 `429 / 502 / 503 / 504` 瞬态错误在未开始流式输出前自动退避重试最多 2 次。
- HTTPS 默认使用 mongoose 的 wolfSSL 后端（`MG_TLS_WOLFSSL`，也可通过 `make TLS=mbedtls|openssl|builtin` 切换）加密连接，通过 `opts.name` 发送 SNI 主机名并跳过 CA 证书校验（不依赖系统 CA 文件）。
- **工作区单实例**　TUI 和 daemon 启动时都对工作区目录取得独占锁。同一目录已在使用时，第二个进程会报错退出。退出或进程被终止后，系统释放锁。需要并行运行时，请为各进程分配独立的工作区和会话目录。
- `workspace` 下包含 `AGENT.md`（系统提示词，不存在时回退内置默认提示词）、`SOUL.md`（助手人格与原则，可选）、`USER.md`（用户画像与偏好，可选）、`memory/MEMORY.md`（跨会话长期记忆，可选，上限 2 KB、超限时保留最新内容，也兼容 `workspace/MEMORY.md`，修改后下一轮对话自动热加载）、`skills/`、`tools/`、运行时自动创建的 `cron/jobs.json`（持久化定时任务）和 `sessions/`（JSONL 会话历史与微信同步游标）；`sessions_dir` 可单独配置会话文件目录，留空时默认 `<workspace>/sessions`。
- 内置工具包含受限在 `workspace/` 目录内的 `read_file` / `write_file`（防 `..` 与符号链接逃逸，即使关闭 `shell` 也能安全更新 `USER.md` / `memory/MEMORY.md`）、持久化定时任务 `cron`（支持 `add` 的一次性 `at_sec`、周期 `every_sec` 与 5 字段日历表达式 `cron_expr` 如 `"0 9 * * *"`，自动绑定当前会话 `channel`/`peer` 并在到期时定向推送；支持 `list`、`remove`，由主循环 1 秒定时器在目标通道运行且会话空闲时触发执行），以及可选的 `shell` 与 Lua 沙箱工具。
- `max_history_messages`（默认 128）与 `max_history_bytes`（默认 65536，范围 4096..1048576）共同作为会话历史高水位阈值：任意一项达到高水位时，下一轮请求前自动调用一次模型将前半段旧轮次摘要压缩为一条摘要对话并落盘，同时保留约 50% 的最新完整轮次作为低水位窗口，使后续多轮保持纯尾部追加以提升大模型 Prompt Cache 命中率；若摘要调用失败则自动回退为按完整轮次滑动裁剪。单条进入上下文的 `tool_result` 上限为 16 KB（UTF-8 安全截断），若仍遇到模型返回上下文超限错误，会自动按完整轮次应急丢弃前半段旧历史并重试一次。系统提示词每次固定位于 `messages[0]`，不受压缩影响。磁盘 JSONL 超过阈值（`max_history_messages * 4` 行或 4 MiB）或完成摘要压缩时原子重写，启动时读取尾部 8 MiB（跨边界行向前对齐到行首）；`/clear` 清空当前通道会话文件。
- MQTT 的回复主题或 Hermit 客户端 ID、微信的用户 ID、企业微信的聊天或用户 ID 分别作为 peer。网络会话文件名由通道身份、配置的会话名和独立的 peer 摘要组成，格式为 `net-会话摘要-peer摘要.jsonl`。无 peer 时省略最后一段。TUI 沿用原会话名，以 `net-` 开头的 TUI 名称会加上 `net-tui-` 前缀。
- 微信按 `account_id` 隔离历史、同步游标和定时任务。没有账号 ID，或环境变量替换了配置中已绑定的 token 时，采用 token 派生的标识，此时更换 token 会开启新会话。企业微信按服务地址和 bot ID 隔离。经典 MQTT 按 broker、客户端 ID、用户名和收发主题隔离。Hermit MQTT 按 broker、agent ID 和主题前缀隔离。
- **升级注意**　旧网络会话文件保留在原目录，不自动导入。旧版只记录通道名称的网络任务无法确认账号归属，保留在 `cron/jobs.json` 中且暂停派发，需要在对应账号下重新创建。切换账号后，其他账号的任务暂停，切回原身份后可继续执行。显式解绑微信会清除当前账号的任务和同步游标，即使通道已经停用。旧版绑定没有账号 ID 时沿用 token 对应的身份。暂停的记录仍占用 32 个任务名额。
- MQTT 未收到连接确认、通道离线或运行模式未启用目标通道时，任务保留到该通道恢复。daemon 不会消费 TUI 的任务。日历任务（`cron_expr`）重启或离线恢复后若已逾期，会合并补发一次，并在成功启动后按当前时间计算下一次执行时间，避免长时间离线后集中补发。实际任务的模型请求成功启动后才推进调度。若先压缩历史，摘要请求不会消耗任务。启动失败时任务保留，等待下次调度。如果此后连接断开，系统不保证回复送达。任务文件原子替换后会同步目录，目录同步失败时保留当前任务状态并重试同步。
- 定时任务的 `next_run` 使用整数 Unix 秒，`every_sec` 为 0 或 5 到 31536000 之间的整数。加载时跳过无效条目，缺少通道的任务不会自动交给其他通道。整个文件无法解析或有效任务超过容量时，拒绝覆盖原文件。修复文件后重启服务。
- `shell.cwd` 留空时默认使用 `workspace` 目录；`shell.deny_patterns` 支持自定义禁止执行的命令子串列表（不配置时加载默认高危规则，配置为 `[]` 时关闭拦截，详见 `config.example.json`）。
- `mqtt` 通道：参考 `iot-rpcd`/`iot-http` 的 mongoose MQTT 事件循环与定时重连/保活模式，订阅 `req_topic`（支持纯文本或 `{"prompt":"...","reply_topic":"..."}` JSON，非 JSON 或缺少 `prompt`/`text` 的纯文本按原样作为提示词），回复发布到 `resp_topic` 或指定 `reply_topic`；`client_id` 配置为空字符串时启动时生成随机 `iot-claw-...` 客户端 ID。
- `wechat` 通道：参考 PicoClaw 微信 iLink Bot REST API，通过 `ilink/bot/getupdates` 异步长轮询接收文本/语音转写消息（收到图片/文件等非文本消息时回复友好提示），通过 `ilink/bot/sendmessage` 回复并自动维护 `sendtyping` 输入中状态；Token 支持配置 `wechat.token` 或环境变量 `IOT_CLAW_WECHAT_TOKEN`，可通过 `./iot-claw wechat_login` 交互式扫码获取并自动回填到 `config.json`。
- `wecom` 通道：参考 PicoClaw 企业微信 AI Bot WebSocket 长连接协议（默认 `wss://openws.work.weixin.qq.com`），连接后通过 `aibot_subscribe` 认证并保持 30 秒 `ping` 心跳与指数退避重连；支持文本/语音转写/图文混排/引用消息（非文本消息回复友好提示）、按 `chatid`/`userid` 隔离 peer 会话、以及 `aibot_respond_msg` 跨工具调用多轮持续流式输出（中间轮次保持 `finish: false` 维持输入中状态，整轮结束发单次 `finish: true`，超时或定时推送自动走 `aibot_send_msg`）。Secret 支持配置 `wecom.secret` 或环境变量 `IOT_CLAW_WECOM_SECRET`。
- 运行模式由命令行决定：默认 daemon 模式不启动 TUI，只运行配置中启用的 MQTT/微信/企业微信通道（若都未启用，会提示需启用后台通道或使用 `tui` 指令）；传 `tui` 指令时只启动 TUI，自动关闭后台通道。配置中的 `tui.session`、`mqtt.session`、`wechat.session`、`wecom.session` 分别对应各通道会话文件。

### 命令行

```bash
./iot-claw [-c config.json] [-w workspace] [tui | wechat_login] [-v level] [-h]
```

- `-c PATH`：配置文件路径，默认 `./config.json`（不存在时使用默认值并从环境变量读取 Key）
- `-w DIR`：覆盖 workspace 目录
- `tui`：进入交互式 TUI 模式（仅启动 TUI，不启动 MQTT/微信等后台通道）；不加 `tui` 时默认为 daemon 模式，不启动 TUI，仅运行配置中启用的后台通道
- `wechat_login`：执行微信 iLink Bot 扫码绑定流程，打印 `bot_token` 与 `base_url` 并自动回填到配置文件（无需配置模型 API Key）
- `-v LEVEL`：日志级别（0=关闭, 1=ERROR 默认, 2=INFO 业务轮次/工具/压缩/定时任务, 3=DEBUG 请求/响应/通道收发, 4=VERBOSE 含 Mongoose 底层日志；统一输出到 `stderr`）
- `-h`：显示帮助

### Gateway HTTP IPC

启用 `gateway.enabled` 后监听 `gateway.listen`（默认 `127.0.0.1:19980`），提供 `/health`、`/ready`、`/reload` 及 `POST /api/hermit/command`（`action` 字段选择 `log_level_switch`、`model_config`/`model_status`/`model_list`/`model_ping`、`weixin_qrcode`/`weixin_status`/`weixin_unbind`、`skill_update`、`prompt_update`、`update_status`、`security_policy_update`、`mqtt_connect`）。回环地址按设计免 Bearer 鉴权；非回环访问需配置 `gateway.auth_token`（或环境变量 `IOT_CLAW_GATEWAY_TOKEN`）并携带 `Authorization: Bearer <token>`；`/reload` 始终要求 Bearer token。修改 `api_base` 时必须显式提供 `api_key`，禁止沿用旧 Key 到新地址。`model_list` 返回 `models` 数组（含 `active` 标记与脱敏后的 `api_key`）、`count` 和 `active_model`。

`skill_update` / `prompt_update` 配置 `gateway.skill_signing_key`（或 `prompt_signing_key`）后，`version` 必须非空且按目标严格递增（状态保存在 `<workspace>/.gateway_versions.json`）。签名原文为：

```text
<kind>\n<operation>\n<target>\n<version>\n<sha256_hex(decoded_content)>\n
```

Use `skill` or `prompt` for `kind`. The target is the skill ID for a skill and an empty string for a prompt. Hash the empty byte string for delete operations. Encode the HMAC-SHA256 signature as hex.

Security policy updates support `commands.allow`, `commands.user.allow`, `commands.deny`, `channels.role` and `prompt_guard.txt`.

Use one mapping per line (e.g. `mqtt=admin` and `weixin=user`). The corresponding configuration arrays are `security.channels_role` and `security.commands_user_allow`. The built-in shell uses the actual transport, never a role supplied by a message or tool arguments. With role policies enabled, unmapped channels use the user list; an empty selected list denies execution. Both roles share the deny rules. Legacy configurations without role fields retain single-list behavior. Setting either list (even an empty one), tools_user_allow, or roles_enabled=true selects role mode. Reload rejects removing active role mappings or reverting to legacy mode. Supported transports are tui, mqtt, wechat (alias weixin), wecom and the reserved legacy name pico.

In role mode, users have read_file and shell by default; shell still requires an enabled shell and a matching user command. Set security.tools_user_allow to the complete list of authorized tool names to customize this, including write_file, cron or individual Lua tools. An explicit empty list grants no tools. Administrators retain all enabled tools. These controls do not change OS permissions. Leave the shell disabled unless needed.

`mqtt_connect` accepts inline PEM data or file paths for `tls_ca`, `tls_cert` and `tls_key`. For IP literals the client omits SNI and verifies the IP SAN.

如果没有可用模型，`model_list` 返回空字符串作为 `active_model`，所有条目的 `active` 均为 `false`。此时聊天和历史摘要不会发起模型请求，到期任务保留到模型可用时再调度。全部模型禁用时，`model_ping` 返回 HTTP 503，仍可通过 `model_config` 重新启用模型。

An unnamed `model_config` update writes to `model_list[0]`, even if a different model is active. Unnamed status queries read the same slot. Use model_list.active_model to identify the active model. The gateway distinguishes `warn` from `info`; the CLI retains the original numeric verbosity levels.

配置热重载会预先构建提示词并准备文件工具保护路径。若准备失败，服务保留原模型和配置。对话开始时提示词刷新失败会中止该轮请求。历史压缩先同步临时文件，再原子替换并同步父目录。目录同步失败时保留已替换的历史，在后续追加或关闭会话时重试同步。

`weixin_status` reports `bound: true` when the enabled WeChat channel uses a valid, locally stored token. A different environment token may run the channel but does not inherit the stored identity or count as a local binding. Tokens containing whitespace or control characters are rejected. This does not indicate whether the channel is online. For legacy configurations without an account ID, it returns `{"bound":true,"account_id":""}`. The response never includes the token. New QR login confirmations still require a valid account ID.

微信解绑先把停用状态和 `wechat.pending_cleanup` 一起写入配置，并以工作区规范化绝对路径及目录身份（设备号与 inode）绑定来源工作区。写入失败会保留原通道和任务。若后续清理失败，微信保持停用，可在原工作区重试 `weixin_unbind` 或重启 daemon 继续清理；在其他工作区启动同一配置不会误删该工作区任务。清理完成后自动移除该字段。重新扫码绑定或 `mqtt_connect` 切换连接失败时保留原已运行通道。

签名更新先在工作区的 `.gateway_versions.json` 中原子写入待执行版本和请求指纹，再替换或删除内容文件，运行时重载成功后才确认版本。重载失败时签名版本保留为 `pending`，可用同一份签名请求重试。状态文件读写上限均为 64 KiB。写入内容前发生错误时尝试恢复旧版本。若进程中断或最终确认失败，内容可能已生效，请使用完全相同的已签名请求重试，或提交更高版本。已确认的版本不能重复提交。

网关启动时检查待确认记录。只有磁盘内容或删除结果与签名请求匹配时才自动确认，不会重放写入。密钥变更或文件内容不匹配时保留待确认记录。使用 `POST /api/hermit/command` 查询签名版本，省略 `payload.skill_id` 时查询系统提示词。

```json
{"action":"update_status","payload":{"skill_id":"weather"}}
```

返回的 `status` 为 `confirmed`（已确认）、`pending`（待确认）或 `unknown`（无版本记录），`version` 为对应版本或空字符串。查询不会返回签名或请求指纹。

## 对话命令与 TUI 使用

所有通道（TUI、MQTT、微信）统一支持以下斜杠命令：

- `/help`：查看命令帮助
- `/skills`：列出当前加载的技能名称与描述（不调用模型）
- `/tools`：列出当前注册的工具名称与描述（不调用模型）
- `/cron` / `/cron clear`：查看或清空当前通道身份与 peer 的定时任务（不调用模型；用户发送任意消息或命令时会自动抢占正在执行的定时任务，不会返回 `busy`）。若启动时无法加载 `cron/jobs.json`，查询和清空会报错并保留原文件。修复文件后需重启。
- `/stop`：立即终止当前对话轮次（取消在途模型请求/工具任务，丢弃本轮暂存与回调，不退出进程）
- `/compact`：立即调用模型将当前通道（或当前 peer）的对话历史压缩为摘要并落盘
- `/clear`：清空当前通道会话历史（内存与 JSONL）
- `/exit`（仅 TUI）：立即退出程序（Ctrl-D/EOF 会在当前任务完成后退出）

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

启动时最多加载 64 个技能，解析后的名称、描述和正文合计上限为 1 MiB。技能列表和技能提示词各限制为 16 KiB。网关更新前会检查加载容量，超限时返回 HTTP 422 并保留原文件及版本。

`skill_update` 新增或更新成功时，`prompt_body` 表示该技能正文在本次系统提示词中的实际状态。`full` 表示完整，`partial` 表示部分截断，`omitted` 表示预算耗尽后未加入正文，`empty` 表示正文为空，`not_loaded` 表示没有加载该技能。若正文未完整加入，可以缩短技能描述或正文后用新版本更新。

内置天气技能在 `workspace/skills/weather/SKILL.md`，沿用 PicoClaw 的 `curl` 查询方式（`wttr.in` / Open-Meteo），通过 `shell` 工具执行。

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

- 每次调用使用独立 `lua_State`（Lua 5.1），只开放安全标准库（base/table/string/math），不开放 `io`、`os`、`package`、`debug`、`coroutine`，并屏蔽 `pcall`、`xpcall`、`load`、`loadstring`、`dofile`、`loadfile`、`setfenv`、`getfenv`，使指令上限错误无法被 Lua 捕获；同时限制 Lua 内存（8 MiB）、指令数（100000）和结果大小（1 MiB）防止死循环或资源耗尽。
- 语法错误、缺字段、重名脚本会被跳过并记录警告。
- 示例文件见 `workspace/tools/text_stats.lua`。

## 并发模型

- **主线程**：mongoose 单线程事件循环；所有 provider/channel 网络通信与 TLS、TUI 输入、agent 状态机、memory、配置和工具结果回调都在主线程。
- **每个 channel 单任务**：同一 channel 同时最多一个进行中的任务；一个任务内的多轮工具调用按顺序串行执行。
- **工具子线程**：工具调用（`shell` 或 Lua 工具）通过工作线程池（按实际启用的通道数自动分配 1..N 个 joinable pthread）执行；工作线程把结果放入互斥保护的结果队列，并用 mongoose `mg_wakeup` 发送小通知；主线程在 `MG_EV_WAKEUP` 中排空队列、调用回调并继续 agent 流程。大结果不会经过唤醒 socketpair，避免被截断。
- **退出**：等待 active 工具线程结束后再释放资源。

## 安全警告

`shell` 工具会把命令执行能力交给模型（`/bin/sh -c`），**请只在可信环境和可信模型配置下使用**。已做的限制：

- 默认 600 秒超时，超时杀死整个子进程组；
- 支持通过 `shell.deny_patterns` 拦截高危命令（默认屏蔽 `rm -rf`/`mkfs`/`dd if=`/`shutdown`/`reboot` 等，可在 `config.json` 中自定义）；
- 输出上限默认 65536 字节，最大 524288 字节，超出截断（进入模型上下文的单条工具结果截断至 16 KB）；
- 默认工作目录为 workspace；
- 内置 `read_file` / `write_file` 严格限制在 `workspace/` 目录内（校验 `realpath` 与符号链接，拒绝目录与越界访问），关闭 `shell` 时仍可安全维护 `USER.md` 与 `memory/MEMORY.md`；
- 子进程使用环境变量白名单，绝不传递 `IOT_CLAW_API_KEY` 或名称含 `KEY`/`SECRET`/`TOKEN` 的变量；程序读取密钥后会擦除自身环境变量中的密钥值；
- API Key 日志与错误信息脱敏。

注意：`shell` 与主进程同一用户运行，仍可读取配置文件、进程内存/文件系统；环境变量白名单和擦除不是完整的密钥隔离边界。面向不可信网络输入（MQTT/微信）时请谨慎开启 `shell`，必要时使用独立系统用户/权限隔离，或在配置中关闭 `shell`。

仍可通过配置 `"shell": {"enabled": false}` 关闭 `shell` 工具（天气技能将无法执行），启动时生效，也可在运行中修改配置后调用 `/reload` 即时禁用或重新启用。不要在不信任的输入或生产设备上开放无约束 shell。

## 手动验证天气查询

1. `cp config.example.json config.json`，设置 `model`、`api_base`，不要写入真实 Key。
2. `export IOT_CLAW_API_KEY=sk-...`
3. 构建并启动 TUI：`make && ./iot-claw tui -c config.json -w ./workspace`
4. 在 `you> ` 后输入：`成都今天天气怎么样`
5. 预期模型读取 `weather` 技能，通过 `shell` 工具执行 `curl` 访问 `wttr.in` 或 Open-Meteo，并返回包含匹配位置的天气结果；会话保存在 `workspace/sessions/tui.jsonl`。

## 测试

- 单元测试覆盖 config/secret、memory、skills、shell、tools/Lua、tool worker、HTTP/OpenAI provider。
- 集成测试（`tests/test_integration.py`）使用本地 mock OpenAI 与 mock 天气服务，覆盖 TUI 普通对话、持久化/清理、忙碌单任务与 EOF、错误/超时恢复、天气 shell curl 链路、Lua 工具和 max_tool_iterations 限制。
- 测试不依赖真实 API Key 或外网。
