# iot-claw 第一版设计文档

## 目标与背景

iot-claw 是一个用 C 实现的精简版 PicoClaw 风格 IoT AI Agent，运行在 Linux 终端。
目标是先跑通一条可用的端到端链路：**TUI 输入 → OpenAI 兼容模型 → 工具调用 → 天气查询 → TUI 输出**，同时保留可扩展到 WeChat、MQTT 等渠道和更多工具的结构。

为什么做这个：
- PicoClaw 功能完整但用 Go 实现，依赖和体积对 IoT 场景偏重。
- 现有 `iot-http`、`iot-rpcd` 已经确立了本项目的技术风格：C + mongoose 单线程事件循环 + cJSON，业务扩展通过 Lua 脚本完成。
- 第一版需要证明这个方向能跑通，而不是一次性复刻 PicoClaw 的全部能力。

## 范围

### 第一版必须做到

- 用仓库内 `utils/mongoose`（7.24）和 `utils/cJSON` 作为网络与 JSON 基础库。
- `main` 解析命令行参数并启动应用；核心网络通信采用主线程 mongoose 单线程事件循环，模块初始化/运行/退出风格参考 `iot-http`。
- 并发模型：**每个 channel 同时只跑一个任务**；channel 提示词触发的工具调用放到**子线程**执行；网络通信（provider、channel 等）全部在**主线程 mongoose 事件循环**中完成。
- `provider/openai` 调用 OpenAI 兼容的 `POST .../chat/completions`，支持 function calling，非流式响应。
- `channel/tui` 提供无额外依赖的终端行式交互：提示符、输入、显示回复、处理错误；支持 `/help`、`/clear`、`/exit`（`/quit` 同义）。
- `extension/skills` 扫描 `workspace/skills/*/SKILL.md`，解析 frontmatter 中的 `name`、`description`，把技能目录和说明内容注入系统提示词。
- 天气 skill 按方案 C 工作：`workspace/skills/weather/SKILL.md` 直接采用 PicoClaw 风格的 `curl` 查询说明（`wttr.in` / Open-Meteo），模型通过内置 `shell` 工具执行 `curl` 命令并整理结果。
- `extension/tools` 提供内置的 `shell` 工具，并支持 Lua 工具扩展：扫描 `workspace/tools/*.lua`，把 Lua 声明的工具注册给模型。
- `extension/memory` 按会话使用 JSONL 持久化对话历史，重启后能加载；默认会话 `tui`，可通过配置或命令行指定会话 key。
- `extension/secret` 负责解析敏感配置（如 API Key），环境变量优先于配置文件，日志中脱敏。
- `provider/openai` 的 HTTP 请求支持 HTTPS，使用 mongoose 内置 TLS 并校验证书。
- `channel/wechat`、`channel/mqtt` 提供模块占位和与 TUI 一致的 channel 接口，不接入真实协议。
- 提供示例配置、README、可执行构建和自动化测试。

### 第一版不做

- 不实现真实微信/WeCom/WeChat 和 MQTT 渠道。
- 不做流式输出、Markdown 渲染、全屏 TUI 或 ncurses。
- 不做 MCP、子代理、cron、语音/图片、Web UI、OAuth、多模型路由、skill 搜索/安装市场。
- 不做长期语义记忆、历史摘要压缩；只保留最近若干完整轮次历史。
- 不做 Lua 工具的热重载界面；技能和工具元数据在启动时加载。
- 不支持除 OpenAI 兼容 Chat Completions 之外的 provider 协议。
- 不在子线程里发起或管理 mongoose 网络连接，不引入 libuv 或额外线程池框架。

### 反目标

- 不能让模型绕过 `shell` 工具的控制直接执行命令；不能把 API Key 等敏感值暴露给子进程环境、日志或错误信息。
- 不能因为缺少 API Key、网络错误、命令失败或模型返回异常而崩溃或破坏本地会话文件。
- 不修改、删除用户已有的 `requirement.md`、`iot-claw.png`。

## 约束

- 语言为标准 C（GCC 可编译），沿用 `iot-http` / `iot-rpcd` 的直接 Makefile 构建方式，不引入额外 C 框架。
- 基础库使用 `utils/mongoose`、`utils/cJSON`、系统 Lua 库（`-llua`，参考 `iot-rpcd` 的 include/链接方式）和 POSIX pthread（`-lpthread`）。
- 主线程：mongoose 事件循环、全部网络连接与 TLS、定时器、TUI 输入、agent 状态机、memory、channel 输出、工具结果汇总。主线程不执行耗时阻塞的工具逻辑。
- 子线程：仅执行单次工具调用（内置 `shell` 或 Lua 工具），不直接访问 mongoose、channel、memory 或全局可变状态；通过线程安全的结果队列保存完整结果，并用 mongoose 线程安全唤醒 API（`mg_wakeup` → 主线程 `MG_EV_WAKEUP`）通知主线程取回。
- 多线程实现参考 mongoose 官方示例：https://github.com/cesanta/mongoose/blob/master/tutorials/core/multi-threaded/main.c
- 代码结构和文件命名可参考 `iot-http` 的 `.c/.h` 分离、option 结构体、`xxx_init/run/exit/main` 模式，并按架构图分模块目录。
- 当前环境有 `/usr/include/lua.h` 等 Lua 头文件和系统 `liblua`，可用 `-llua` 链接；mongoose 7.24 内置 TLS（`MG_TLS_BUILTIN`）可用于 HTTPS，不依赖 libiot。
- 天气 skill 依赖系统 `curl`，README 中说明该前置条件。

## 方案选择

### 天气 skill

考虑过三种方案：

- A. `SKILL.md` + 受限 `http_get` 工具：保留 skill 说明，但新增工具需要 C 改动或 Lua 扩展；URL 白名单会限制后续 skill。
- B. 原生 `weather(city)` C 工具：最稳定、省 token，但 skill 退化为装饰，新增能力都要改 C 代码。
- **C. `SKILL.md` + shell 执行工具（选用）**：直接复用 PicoClaw 原版 weather skill（通过 `curl` 查询 `wttr.in` / Open-Meteo），与其他 PicoClaw shell 类 skill 兼容，模型可以按 skill 说明灵活组合命令；风险通过超时、输出限制、工作目录、环境隔离和子线程执行来控制。

选 C 的原因：用户明确选择与 PicoClaw 原版 skill 语义一致、扩展最直接的方案。文档和 README 中需明确 `shell` 工具会把命令执行能力交给模型，部署前应了解该风险。

### C + Lua 扩展位置

参考 `iot-rpcd`：C 负责事件循环、协议和基础能力；Lua 脚本按调用传入 JSON/参数并返回结果，不需要重新编译即可扩展。

- **Lua 放 `tools` 层（选用）**：`workspace/tools/*.lua` 声明工具元数据（名称、描述、参数 Schema）和同步处理函数；C 在工具子线程中加载执行。
- Lua 直接实现 skill 处理逻辑：会和 `SKILL.md` 的职责重叠，不采用。
- Lua 实现 channel：第一版不需要，保留 C channel 接口即可。

### 核心并发与执行模型

- **主线程 mongoose 事件循环 + 工具子线程（选用）**：
  - 每个 channel 维护自己的任务状态，同一时刻最多一个进行中的任务（`busy`）。
  - 网络请求（provider 的 HTTPS/HTTP）以及渠道收发全部在主线程通过 mongoose 事件循环完成。
  - 模型返回工具调用时，主线程只负责选择工具和构造参数，把实际执行交给子线程；子线程完成后通知主线程，由主线程追加 tool 结果并继续下一轮 provider 请求。
- 同步在事件循环里直接执行工具（会阻塞网络/TUI）：不采用。
- 每个工具调用独立网络线程或线程池：第一版不需要，且网络必须维持在 mongoose 主线程事件循环中。

## 总体结构

按架构图组织模块，沿用 `iot-http` 的扁平 C 文件风格与初始化约定：

```
main.c                     命令行解析、默认选项、调用 claw_main
claw.c / claw.h            配置加载、模块装配、mg_mgr 事件循环、统一入口
agent.c / agent.h          agent 状态机：系统提示 + 历史 + LLM + 工具循环
config.c / config.h        JSON 配置读取、默认值、校验
extension/
  memory.c / memory.h      JSONL 会话历史读写（仅主线程访问）
  secret.c / secret.h      环境变量/配置中的敏感值解析与脱敏
  skills.c / skills.h      扫描和解析 SKILL.md，构建技能提示
  tools.c / tools.h        工具注册表、内置 shell 工具元数据、Lua 工具加载与调度
  tool_worker.c / .h       子线程调度：参数深拷贝、detached 线程执行单次工具、结果队列与 mg_wakeup 回传主线程
  shell.c / shell.h        在工具子线程内执行 shell 子进程（超时/输出限制/环境隔离）
provider/
  openai.c / openai.h      OpenAI Chat Completions 请求构建与响应解析（主线程）
channel/
  channel.h                channel 抽象接口与消息回调（每 channel 单任务状态）
  tui.c / tui.h            终端行式交互 channel
  wechat.c / wechat.h      占位，不启用
  mqtt.c / mqtt.h          占位，不启用
utils/
  cJSON.c / cJSON.h        已有 JSON 库
  mongoose.c / mongoose.h  已有网络/事件库
  http_client.c / .h       基于 mongoose 的异步 HTTP 客户端封装（仅主线程使用）
workspace/
  skills/weather/SKILL.md  天气技能说明（PicoClaw 风格，使用 curl）
  tools/<example>.lua      一个最小 Lua 示例工具，验证扩展链路
config.example.json        示例配置
Makefile                   直接编译目标 iot-claw
tests/                     自动化测试脚本和 mock 服务
```

说明：`claw.c` 承担类似 `iot-http/http.c` 的总运行时职责；`agent.c` 是独立的状态机，避免 `main.c` 膨胀。架构图没有画出 agent 文件，但它是 `main` 装配 extension/provider/channel 的协调层。

## 关键设计决定

### 配置与命令行

沿用 `iot-http` 的 `struct ..._option` + `-x` 参数解析风格，建议参数：

- `-c PATH`：配置文件路径，默认 `./config.json`（不存在时使用默认值并允许环境变量提供 Key）。
- `-w DIR`：workspace 目录，默认 `./workspace`。
- `-s KEY`：会话 key，默认 `tui`。
- `-v LEVEL`：调试日志级别，传给 `mg_log_set`，默认 `MG_LL_INFO`。
- `-h`：打印用法并退出。

配置文件为 JSON，字段与默认值：

- `model`：默认 `gpt-4o-mini`（必须可被配置覆盖）。
- `api_base`：默认 `https://api.openai.com/v1`；请求路径为 `api_base` 去掉末尾 `/` 后拼接 `/chat/completions`（若已经以 `/chat/completions` 结尾则不再拼接）。
- `api_key`：可为空，推荐用环境变量 `IOT_CLAW_API_KEY`；环境变量优先。
- `session`：默认 `tui`，命令行 `-s` 优先。
- `max_tool_iterations`：默认 8，限制单次用户请求内的工具调用轮数。
- `max_history_messages`：默认 40，按 OpenAI 单条消息计数（包含 assistant 的 `tool_calls` 消息和对应 `tool` 消息）；裁剪只发生在内存/请求视图中，以完整用户轮次为单位，不拆分 assistant `tool_calls` 与其对应的所有 `tool` 结果，保留的历史必须从 `user` 消息开始。
- `request_timeout_sec`：LLM HTTP 请求超时，默认 60（给多轮工具调用留余量）。
- `tls_ca_file`：HTTPS CA 文件路径，默认 `/etc/ssl/certs/ca-certificates.crt`；配置加载时不因文件缺失直接失败，仅在实际发起 HTTPS 请求时读取并校验，读取失败或校验失败时返回清晰请求错误（若 `api_base` 是 HTTPS，启动时可打印警告）。HTTP-only 配置和本地 mock 测试不依赖该文件存在。
- `shell` 子对象（对应内置 `shell` 工具）：
  - `enabled`：默认 `true`；天气 skill 需要它，关闭后不向模型暴露 `shell` 工具。
  - `timeout_sec`：默认 15，可配置；超时后杀死整个子进程组。
  - `max_output_bytes`：默认 65536，stdout+stderr 总输出上限，超出截断并标记。
  - `cwd`：默认使用 workspace 目录；配置可覆盖，但只接受存在的目录。
- `tools_dir` 可选，默认 `<workspace>/tools`；第一版使用默认即可。

`secret` 模块通过 `IOT_CLAW_API_KEY` 环境变量或配置 `api_key` 解析密钥；若最终为空，启动时给出清晰错误并退出。日志/错误中不得出现完整 Key。

### 并发模型细节

多线程实现参考 mongoose 官方示例 `tutorials/core/multi-threaded/main.c`：主线程初始化 `mg_wakeup_init(&mgr)`，子线程执行完成后调用线程安全的 `mg_wakeup(mgr, target_conn_id, data, len)`；主线程事件循环在指定连接上收到 `MG_EV_WAKEUP` 事件（`ev_data` 为 `struct mg_str *`），并在主线程中继续处理结果。

**主线程职责与所有权**

- 主线程拥有 `mg_mgr`、所有网络连接与 TLS、mongoose 定时器、channel 输入输出、agent 状态机、会话 memory、cJSON 请求/响应对象和配置。
- 网络通信（provider HTTP/HTTPS、未来的 MQTT/WeChat 连接）只在主线程的 mongoose 事件循环里创建、读写和销毁；子线程除了线程安全的 `mg_wakeup` 外不得调用 mongoose API。
- 主线程只负责创建工具线程和接收完成事件，不执行耗时阻塞的工具逻辑。`mg_wakeup` 的 socketpair 可正常唤醒 `mg_mgr_poll`，不需要靠高频轮询检测工具完成。
- 启动时调用 `mg_wakeup_init(&mgr)`，失败则明确报错退出。主线程还需要一个稳定的**控制连接**作为 wakeup 目标（可通过 `mg_wrapfd` 包装一对管道/socketpair 的读端，写端保持打开；保存其 `c->id`）。该连接只处理 `MG_EV_WAKEUP`，不参与业务网络。`mg_wakeup` 只传小通知，避免大的工具结果超过 socketpair 缓冲。

**每 channel 单任务**

- 每个 channel 有独立的任务状态（空闲 / 进行中）；一个 channel 同时最多运行一个 agent 任务。
- TUI 在任务进行中收到普通输入时，不启动第二个任务，不覆盖当前请求；直接输出忙碌提示（例如 `busy: current task is still running`）。具体允许先缓存还是直接拒绝由本设计定为**直接提示忙碌、丢弃该行输入**，`/exit`、`/quit` 和 EOF 仍按退出流程处理（有任务时等待任务结束再退出）。
- 未来 MQTT/WeChat channel 复用同一约束：每个 channel 单任务，不并发处理同一 channel 的两条消息。
- 一个任务内部的多轮工具调用按模型返回的 `tool_calls` 顺序**串行**执行，同一时刻每个任务最多一个工具子线程；简化状态管理并保证 tool result 顺序。

**工具子线程执行与回传**

- 当 agent 在主线程解析出一次工具调用时：
  1. 主线程深拷贝必要数据：工具名、cJSON 参数转成的字符串/Lua table 输入、只读配置副本（如 shell 的 cwd/timeout/max_output_bytes）；不把主线程可变对象指针交给子线程。为本次调用分配任务 id。
  2. 参考官方示例创建一个 detached pthread（`PTHREAD_CREATE_DETACHED`），在子线程中执行该工具：`shell` 工具通过 `fork`/`exec` 运行 `/bin/sh -c` 子进程并等待/读取/超时杀死；Lua 工具创建独立 `lua_State` 加载脚本并调用 handler。
  3. 子线程把完整结果（结果字符串、错误状态，以及 task id / 回调信息）放入由互斥锁保护的**完成队列**（线程安全，主线程持有消费者职权），维护进行中的 worker 计数；随后调用 `mg_wakeup(mgr, control_conn_id, &task_id, sizeof(task_id))`，只传递很小的通知数据，然后释放自己持有的输入副本并退出。
  4. 主线程事件循环在控制连接的 `MG_EV_WAKEUP` 回调中把完成队列里所有已就绪的结果按顺序取出（每项只消费一次，结果内存所有权转交主线程；即使多次唤醒在 socketpair 中被合并，也只把唤醒当作“队列有结果”的通知），逐项调用 agent 的工具完成回调，追加 tool 消息并继续后续逻辑，最后释放结果内存。
- 子线程不能访问 memory、channel、mongoose、agent 状态、配置可变部分或彼此共享的 Lua 状态；退出/失败时由子线程负责释放自己持有的输入内存，把结果所有权通过完成队列交给主线程。
- 主线程若在等待工具期间收到退出信号：停止接收新任务，等待当前 active worker 归零（shell 超时和 Lua 指令上限保证有界）并清理完成队列，再释放 `mg_mgr` 退出；关闭流程不得遗留无人回收的结果节点或僵尸子进程。
- Lua 工具应设置指令数/时间上限（如 `lua_sethook` 计数钩子）避免死循环永久占用子线程；超限返回错误 tool result。
- **核心网络规则**：`provider/openai` 和所有 channel 的协议网络通信在主线程 mongoose 事件循环实现；`shell` 工具中 `curl` 等外部命令的网络行为属于工具子进程内部，由子线程管理的子进程负责，不在主线程/mongoose 中操作。

### 模块接口

保持 C 风格、低耦合；具体函数签名由实现计划确定，但需满足以下行为边界：

- **channel 接口**：统一描述 `start`、`send`、`stop`、每 channel 的任务状态和入站消息回调。TUI 实现该接口；wechat/mqtt 文件提供不发起的占位实现，编译通过但不启用。agent 只通过 channel 接口输出最终回复。
- **skill 接口**：加载 workspace 下所有技能，返回名称/描述/路径/正文；构建技能提示块。技能提示包含可用技能目录，并包含技能正文，使模型无需额外文件读取工具也能遵循天气技能说明。提示内容有总长度上限，超出时截断并保留清晰标记。
- **memory 接口**：仅主线程访问；按 `workspace/sessions/<sanitized_session_key>.jsonl` 管理 JSON 消息数组；每行一个 OpenAI 格式消息对象（`user` / `assistant` / `tool`，助手带 `tool_calls`）。文件保持追加式（append-only），历史裁剪只是内存/请求视图的裁剪，不回写压缩磁盘文件；`/clear` 才会清空文件。启动时读入有效行并跳过损坏行（记录警告），忽略尾部不完整的 assistant `tool_calls` 组（缺少全部匹配 `tool` 结果的部分）而不修改原文件；裁剪按 `max_history_messages` 单条消息计数，以完整用户轮次为最小单位，从 `user` 消息开始，不拆分 tool-call 组。
- **provider 接口**：仅在主线程运行；输入消息数组、模型名、工具 Schema；异步返回解析后的助手消息或错误。请求头包含 `Authorization: Bearer <key>` 和 `Content-Type: application/json`。响应必须做 HTTP 状态与 JSON 结构校验；支持 `choices[0].message` 中的字符串 `content` 与 `tool_calls` 数组。非 200 或解析失败时返回可读错误摘要（截断 body，不能泄露密钥）。
- **tools 接口**：注册内置工具（`shell`）；生成 OpenAI `tools` 数组；按名称调度工具执行并回调结果。对外回调只在主线程发生且只调用一次。未知工具、参数不是合法 JSON 或缺少必填字段时返回错误文本作为 tool result，而不是让进程失败。Lua 工具元数据在启动时加载，执行在子线程。
- **http_client 封装**：仅在主线程使用，基于 `mg_http_connect` 和 mongoose 事件回调，支持 http/https、POST body、请求头、超时、响应大小上限、CA 校验证书和 hostname；HTTPS 在 `MG_EV_CONNECT` 事件用 `mg_tls_init` 设置 CA 和主机名校验。请求结束/错误/超时都必须只回调一次并清理资源。

### 内置 `shell` 工具

- 工具名 `shell`，参数 Schema 限定为 `{"command": string}`；`command` 必须非空。
- 执行位置在工具子线程内：`fork` + `exec` 运行 `/bin/sh -c <command>`，子进程放入独立进程组（`setsid`），工作目录为配置的 `cwd`（默认 workspace），stdin 接 `/dev/null`，stdout/stderr 通过管道读取。
- 子线程内可用阻塞 `poll`/`read`/`waitpid` 实现子进程读取与超时监控（因为不占用主线程事件循环）；超时后向子进程组发送 `SIGKILL` 并回收，避免僵尸进程和遗留子进程。
- 限制与安全：
  - 超时默认 15 秒，超时返回 `timed_out: true` 及已收集输出。
  - 输出上限默认 64 KiB（stdout 与 stderr 合计或分别有上限，结果中需能看出截断；具体按实现计划确定），超出后丢弃多余数据并标记 `truncated`。
  - 环境变量使用白名单构造隔离环境，只保留运行所需变量（如 `PATH`、`HOME`、`LANG`、`LC_ALL`、`TERM`、`TMPDIR`、`USER`、`SSL_CERT_FILE`、`SSL_CERT_DIR` 以及代理变量）；**绝不传递 `IOT_CLAW_API_KEY` 或配置中的 API Key，也不继承名称含 `KEY`/`SECRET`/`TOKEN` 的变量**。
  - `shell.enabled=false` 时不注册/不暴露该工具；启动日志和 README 明确提示该工具允许模型执行 shell 命令。
- 返回给模型的 tool result 是 JSON 字符串，至少包含 `exit_code`、`stdout`、`stderr`、`timed_out`、`truncated`；命令失败或超时以正常 tool result 返回，不使进程崩溃。

### 天气 skill

- 新增 `workspace/skills/weather/SKILL.md`，基本沿用 PicoClaw 的 `workspace/skills/weather/SKILL.md`：
  - 保留位置准确性规则（复述匹配位置、核对 geocoding、中文城市优先用 `wttr.in` 原生名称查询、必要时确认假设）。
  - 保留 `wttr.in` 当前天气快捷查询和 Open-Meteo 结构化预报的 `curl` 示例，并说明通过 `shell` 工具执行命令。
- skill 解析支持标准 frontmatter（`---` 包裹，简单解析 `name`、`description` 行），无 frontmatter 时回退到目录名和首段描述；去除 frontmatter 后的 Markdown 正文注入提示词。

### Lua 工具扩展

参考 `iot-rpcd` 的 C + Lua 模式，放到 `workspace/tools/*.lua`：

- 每个 `.lua` 文件声明一个工具，脚本返回一个 table，包含：
  - `name`：工具名（字符串，需满足 OpenAI function name 约束，建议 `[A-Za-z0-9_-]+`）。
  - `description`：工具描述。
  - `parameters`：JSON Schema 形式的参数定义（可转换为 Lua table）。
  - `handler`：函数，接收从 JSON 参数解码的 Lua table（或空 table），返回字符串、数字/布尔或 Lua table；C 将其转换为字符串结果作为 tool result。
- 启动时在主线程扫描并加载元数据；注册失败（语法错误、缺字段、重名）时记录警告并跳过该脚本，不阻止主程序启动。
- 每次调用在工具子线程中创建独立 `lua_State`，按 `iot-rpcd` 的方式加载脚本并调用 handler；调用失败或返回非法结果时把错误文本返回给模型，`lua_State` 正确关闭避免泄漏；设置指令上限防死循环。
- 安全边界：只打开必要的标准库（base/table/string/math/utf8 等），不默认开放 `io`、`os`、`package`、`debug`，不自动给 Lua 暴露密钥或任意网络/命令执行能力；Lua 工具是同步函数，第一版不要求发网络请求或执行命令。
- 提供一个最小示例 Lua 工具用于验证和测试。

### Agent 主流程

1. TUI 收到非空用户输入；如果该 channel 有进行中的任务，直接输出忙碌提示并忽略该行；否则标记 channel 为进行中。命令在空闲时处理；`/exit`、`/quit`、EOF 在任务中则等待当前任务结束后退出。
2. 开始一个待提交的对话轮次：在内存暂存 user 消息；构建请求：系统提示（身份说明 + 技能提示）+ 已提交历史 + 暂存区消息 + 工具 Schema。
3. 在主线程异步调用 provider（mongoose 事件循环）。收到回复后：
   - 若有 `tool_calls`：把助手消息（含 `tool_calls`）放入暂存区；按顺序逐个把工具调用派发给工具子线程（见并发模型）；子线程完成后主线程将匹配 `tool_call_id` 的 `tool` 消息放入暂存区，所有调用结果到齐且轮数未超过 `max_tool_iterations` 时带着暂存区再次发起 provider 请求。
   - 若无工具调用：把最终助手消息放入暂存区，整轮成功，将本轮的 user、assistant（含中间 tool_calls）和 tool 消息按顺序一次性追加到 memory 内存与 JSONL，然后通过当前 channel 发送最终回复给用户，解除 channel 忙碌状态。
4. 超过工具轮数上限、HTTP 失败、超时或响应非法：向用户输出可读错误，整个暂存区丢弃（包括本轮 user 消息），不写入 JSONL；已提交历史不受影响，解除 channel 忙碌状态并恢复可输入。
5. 工具返回值始终是字符串形式的 tool result；`shell` 的 JSON 结果或 Lua 工具结果都按此传递。工具子线程的结果回调只在主线程消费。

系统提示词保持简短，说明身份、使用工具完成用户请求、依据技能说明行事；不塞入与任务无关的内容。

### TUI 行为

- 启动后显示简洁提示和 `you> ` 提示符；正常模式（非 raw 全屏）即可，利用终端自身回显，使用少量 ANSI 颜色区分用户/助手/错误，重定向到非 TTY 时输出保持可用。
- 用 `poll` / 非阻塞读取检测 stdin，可读时读取完整行；在事件循环定时器或回调中处理，不阻塞 mongoose。
- `/help` 显示可用命令；`/clear` 清空当前会话内存历史和磁盘 JSONL；`/exit`、`/quit`、Ctrl-D（EOF）退出。仅在空闲时执行 `/clear`；任务进行中收到 `/exit`、`/quit` 或 EOF 时等待任务结束后退出。
- 任务进行中显示简单的等待/忙碌状态，收到新的普通输入行时提示忙碌并忽略；助手回复完整打印后重新显示提示符；错误以明显但不干扰后续输入的方式输出。

## 验证方式

实现完成后至少验证：

- `make` 在仓库根目录无错误生成 `iot-claw`（允许 vendored 文件使用独立警告选项，但项目代码需干净通过）。
- 无真实 API Key 的自动化测试：
  - 启动本地 mock OpenAI 服务和 mock 天气 HTTP 服务（供 `curl` 访问），通过管道或伪终端驱动 TUI。
  - 普通对话：mock 返回纯文本，检查 TUI 输出和会话 JSONL 追加。
  - 天气链路（方案 C）：mock 模型返回 `shell` tool call，命令通过 `curl` 访问本地 mock 天气服务；检查请求体包含 weather 技能提示、`shell` 工具 Schema，且 tool result 中的天气响应进入下一轮请求，最终输出回复。
  - 并发约束：任务进行中向 TUI 输入第二行普通提示词，确认不会启动第二个任务并看到忙碌提示；工具执行发生在子线程（例如用长耗时命令验证主线程事件循环仍能处理定时器/信号或 mock 网络事件）；子线程结果通过 `mg_wakeup`/`MG_EV_WAKEUP` 在主线程回收，较大结果（超过唤醒通知缓冲区，完整内容放在互斥完成队列中）也不丢失。
  - `shell` 隔离与控制：验证命令在 workspace 下执行、超时会被终止、输出超限会截断、失败命令返回非零退出码、子进程环境不含 `IOT_CLAW_API_KEY` 等敏感变量。
  - Lua 工具：mock 模型调用示例 Lua 工具，验证返回值进入下一轮请求；脚本错误、死循环/超限不会崩溃。
  - 持久化：重启进程后 mock 服务收到的请求历史包含上次会话消息；`/clear` 后文件清空、历史不包含旧消息。
  - 失败路径：模型返回 500/非法 JSON/超时、工具异常时程序不崩溃、不留下悬空 tool_calls、能继续对话。
- 提供手动验证说明：配置真实 OpenAI 兼容 API Key 后，通过 TUI 询问“成都今天天气怎么样”，观察到模型调用 `shell` 执行 `curl` 并给出包含位置的天气结果。
