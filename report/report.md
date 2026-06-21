# Project 2 实验报告

## 设计实现

### 1. 总体设计

本项目实现了一个运行在终端（TUI）中的 C 语言 coding agent。系统以 LLM 作为决策器，通过自建的 HTTP 库解析 JSON 与模型服务通信，并在每轮对话中根据模型返回的 tool call 执行本地工具，再把观察结果写回对话历史。最终系统支持多轮 ReAct、工具注册表、只读工具并行执行、上下文窗口管理、会话恢复，以及若干扩展能力。

主流程集中在 `agent/agent.c`：每次用户输入先写入 `Context` 和 `Session`，再在每轮 LLM 调用前执行 `ctx_reclaim`，随后根据模型返回决定是结束回复还是进入工具执行。工具执行、上下文压缩、会话记录、usage 统计都不直接写死在 prompt 里，而是由独立模块承担。

### 2. Agent 主循环与配置层

`agent_create` 负责构造 system prompt、创建 `Context`、注册 offload/summary 策略并打开 session。system prompt 会根据环境变量配置动态拼接 memory、subagent 和 skill 信息，其中 memory/subagent 只在对应功能开启时注入，skill 则只注入名称和简短描述，避免完整内容常驻上下文。

这个设计让扩展能力可以通过环境变量开关控制。`config.c` 中集中解析了模型、上下文窗口、summary/offload 阈值、session 模式、工具开关、子代理预算等参数。这样做使得核心代码不需要为测试、真实运行和子代理运行写多套入口。

在 `agent_chat` 中，LLM 调用预算和 token 预算检查被放在每次请求前后，而不是只在任务开始时检查。原因是一个用户任务可能触发很多轮工具调用，如果只检查一次，子代理或长 ReAct 链很容易超出预算后才被发现。

### 3. 工具系统与执行器

工具系统的实际实现已经超过指导文档中的基础要求。`tools/registry.c` 中根据配置注册工具：基础文件工具始终有 `read_file`，写入类工具在 read-only 模式下关闭，memory 写工具也会跟随 read-only 模式关闭，`spawn_subagent` 只在父 agent 中注册，`load_skill` 只有扫描到 skill 后才注册。

这一点对 subagent 扩展很重要。子代理默认以 `AGENT_READ_ONLY_TOOLS=1` 启动，所以它看到的工具集合天然更小，不需要在 subagent 内部再写一层权限判断。工具权限被前移到 registry 层，LLM client 也只会把实际注册的工具 schema 暴露给模型。

`tools/executor.c` 的并发策略实现得比较保守：只有所有 tool call 都存在且 `read_only=true` 时才创建 thread pool （lab1 中的实现）并行执行，否则回退串行。并发任务写入 `tasks[i].result`，最后仍然按原始 index 构造 tool message。这样做避免了完成顺序和模型请求顺序不一致的问题，对 agent 来说，历史顺序稳定比极限并发更重要。

我还补充了一批更适合 coding agent 的工具：

- `list_dir`、`glob_files`、`search_text` 用于低成本发现信息，避免一上来读取大文件；
- `replace_lines` 要求提供 `expected_old`，防止模型基于过期行号误改；
- `delete_path` 支持 `dry_run`，递归删除必须显式开启，并限制最多删除 1000 个路径，删除文件更安全;
- `read_file` 增加 `start_line`、`limit`、`show_line_numbers`，让模型可以分段读取文件。

这些工具的共同目标不是功能越多越好，而是让模型采取更小、更可验证的操作,减少直接生成 bash 命令的不稳定和危险性。

### 4. Workspace 安全边界

文件工具统一依赖 `tools/sandbox.c`。普通读写按照指导文档要求使用 `resolve_workspace_path`，通过 `realpath` 解析真实路径，阻止绝对路径、`..` 和 symlink 逃逸。对于删除工具，扩展使用 `resolve_workspace_path_no_follow`，只解析父目录，不跟随最后一级 symlink，这样删除 workspace 内的 symlink 时删除的是链接本身，而不是链接指向的外部目标。

sandbox中还额外添加了对`bash` 的安全处理，设计了一个简易的常见高危命令拦截的沙箱。它会对 shell 命令做轻量分词，识别 `rm -r`、删除绝对路径、删除 `../` 路径、glob 删除、`find -delete`、`mkfs`、`shutdown` 等危险模式，还会递归检查 `bash -c` 这类嵌套命令。这个设计不能替代真正的 OS sandbox，但对课程项目中的 LLM 误操作已经能降低很多风险。

这里体现出越是让模型拥有通用工具，越应该把保护逻辑做在工具运行时，而不能只靠 prompt 约束模型，runtime 必须有其它稳定工具来兜底。

### 5. Context 管理实现

`Context` 不只是一个消息数组，还维护每条消息的 token 估计和总量。指导文档中的 token 的估算方式为本地四字节一 token 的粗略计算，扩展后 `ctx_record_prompt_tokens` 会用模型返回的 `prompt_tokens` 校准一个 `token_base`，让后续 budget 判断更接近真实请求开销。

offload 策略处理的是长 tool message。它只扫描最近 `KEEP_RECENT_MSGS` 之前的旧消息，筛选 role 为 `tool`、长度大于 512 字节、且还没有 offload 过的内容。完整内容写到 `.agent/offload/<id>.txt`，历史中替换为前 240 字符 preview 和 `read_file` 恢复提示。`next_offload_id` 会写入 session snapshot，避免 resume 后覆盖旧 offload 文件。

summary 策略处理的是长对话本身。它把最近消息之前的历史序列化成 JSON，单独调用一次 LLM，请它生成 handoff summary，然后用一条 `user` message 替换旧前缀。summary 失败、返回空内容或历史太短时都不会修改原历史，这保证了压缩失败不会破坏当前任务。

策略执行顺序是先 offload，若仍超过阈值再 summary。通过 先做便宜、可恢复的压缩，再做昂贵、有损的摘要，来减少不必要的 summary 调用。

目前的实现较为保守，一次 `ctx_reclaim` 中每个 policy 最多执行一次。如果 offload 和 summary 后仍然超过 context window，就直接报错，而不是循环压缩。若接入学校的 deepseek-chat 模型，由于只支持32k上下文，对于稍复杂的项目非常容易上下文开销超支。

### 6. Session 扩展

Session 的实现重点在 `session/session.c`。它不是简单保存聊天记录，而是同时维护事件日志、快照和指标。

`.agent/sessions/<session-id>/events.jsonl` 是 append-only 事件流，记录 session start/resume/end、task start/end、message append、LLM usage、tool round、context policy 和 LLM error。这个格式适合事后分析，因为每一行都是独立 JSON，即使程序中途崩溃，前面的事件仍然可读。

`snapshot.json` 则用于恢复运行时状态。它保存 session id、workdir、model、context window、`next_offload_id`、message history 和 metrics。resume 时会检查 snapshot 中的 workdir 是否等于当前 workdir，避免把另一个项目的历史错误加载进来。

快照写入采用了临时文件加 `rename` 的方式：先写 `snapshot.tmp`，关闭成功后再覆盖 `snapshot.json`。这比直接覆盖目标文件安全，因为崩溃时更可能保留旧的完整快照。Evaluation summary 也采用了类似策略。

这个扩展的实现有点像操作系统里的日志和 checkpoint：events 用来审计，snapshot 用来恢复，两者职责不同。

### 7. Evaluation 扩展

Evaluation 主要由 `tools/eval_usage.c` 和 `session_log_llm_usage` 协作完成。父 agent 每次成功收到 LLM 响应后，会把 prompt/completion/total token 累加到 `.agent/evaluation/token_usage_summary.json`。summary 调用会以 `kind=summary` 单独计入，主对话是 `kind=main`。

这个 summary 文件分成 workspace 总账和 session 分桶，并且区分 `agent` 与 `subagents`。子代理不会直接写正式 summary，而是写临时 usage 文件，由父代理读取后调用 `eval_usage_add_subagent_result` 合并。这避免了多个进程同时写同一个 evaluation 文件带来的竞争。

evaluation 的设计让我更直观地看到 agent 的真实成本来源：普通对话、summary 压缩和 subagent 调查的 token 可以分开统计。相比只看最终答案，这种统计更适合评估 agent runtime 的效率。

### 8. SubAgent 扩展

`spawn_subagent` 是本项目中最复杂的扩展。它的实现思路是把子任务交给一个新的 `c-agent` 进程，而不是在父 agent 的同一个上下文里继续塞消息。

父进程通过两组 pipe 连接子进程的 stdin/stdout/stderr，并在启动前通过环境变量隔离运行状态：增加 subagent 深度、禁止递归创建子代理、关闭 session、默认启用只读工具，同时设置 LLM 调用数、token、轮数等预算，并用 `AGENT_USAGE_PATH` 指向临时 usage 报告。

父进程把任务 prompt 压成一行写入子 agent 的 REPL，再写入 `q` 让它完成后退出。输出读取使用 non-blocking pipe 和 `select`，超时后先 `SIGTERM`，短暂等待后再 `SIGKILL`。最终返回给模型的是一个 JSON，包括 `ok`、`output`、`budget`等信息。

这个实现解决了两个问题：第一，子任务的中间工具输出不会污染父 agent 的上下文；第二，子任务有独立预算，不会无限消耗模型调用。缺点也存在：通过 REPL 输入一行 prompt 再写 `q` 的方式有些间接，stdout 里可能混入 UI 输出，因此最后仍需要模型从结构化 JSON 中提取有效信息。

为了缓解父子 agent 同时请求模型导致的 429，`llm_client.c` 里还实现了跨进程 rate limiter。它在 `.agent/llm_rate.lock` 上使用 `fcntl` 文件锁，记录上一次 LLM 请求的单调时间，并按 `AGENT_LLM_MIN_INTERVAL_MS` 控制请求间隔。

在 subagent 设计上，一开始考虑过使用多线程来换取更轻量的启动和方便的通信，但使用进程fork/exec能使地址空间隔离，全局状态不会互相污染，并且子代理崩溃不会影响主代理。

### 9. Memory 扩展

Memory 的实现参照了智谱开放文档中对coding agent记忆机制的介绍（`https://docs.bigmodel.cn/cn/coding-plan/learning-resources/memory-mechanism`），采用和 Claude Code 类似的分层文件结构：

```text
.agent/project.md
.agent/rules/INDEX.md
.agent/rules/<topic>.md
```

`.agent/project.md` 是用户维护的权威记忆，工具不能覆盖它；`.agent/rules/` 是 agent 可以维护的学习型记忆。启动时如果 memory 开启，会创建默认模板，并把 project、index 和 topic 列表拼接进 system prompt，但总长度限制在 `MEMORY_PROMPT_LIMIT=12000`，避免 memory 本身吃掉过多上下文。

工具层面提供 `list_memory`、`read_memory`、`append_memory`、`write_memory`。topic 名称只允许字母数字、`-`、`_`、`.`，避免通过 topic 做路径穿越。`write_memory` 明确拒绝覆盖 `project.md`，避免用户指令性记忆和 AI 学习型记忆混在一起。


### 10. Skill 扩展

Skill 机制的重点是 progressive disclosure。启动时 `skills_init` 扫描 `skills/`、`.agent/skills/` 或 `AGENT_SKILLS_DIR`，只读取每个 `SKILL.md` 的 frontmatter，提取 name 和 description。system prompt 中只放这些摘要，不把完整 skill 内容常驻上下文。

当模型判断某个 skill 相关时，才调用 `load_skill` 读取完整 `SKILL.md`。工具返回时会提醒模型：skill 只是任务指导，仍需服从当前 agent 的工具 schema 和 workspace 安全规则。以及当前 skill 只在启动时扫描，运行中新增 skill 不会自动注入。

skill 目前未完全支持 Anthropic 开放格式，只对 SKILL.md 里的 YAML Frontmatter 要求必须有 name 和 description字段，references / scripts / assets 等额外可选文件暂未支持。同时存放位置支持通过`AGENT_SKILLS_DIR`显式指定目录,项目内默认路径`<workdir>/skills`和agent 私有目录`<workdir>/.agent/skills`。

### 11. LLM 客户端稳定性

`llm_client.c` 的扩展主要集中在真实 API 稳定性上。请求体用 cJSON 构造，tools 数组来自 registry，因此模型只能看到当前实际启用的工具。响应解析时兼容 content 缺失、tool arguments 为空字符串、tool calls 数量过多等情况，并保留 assistant 的 `raw_message`，保证下一轮历史中模型能看到自己上一轮发出的 tool call。

网络层加入了最多 3 次重试：连接失败、发送失败、接收超时、HTTP 408、429 和 5xx 都会重试，非 transient 错误不会盲目重试。还支持 `LLM_PATH` 和 `LLM_THINKING`，方便尝试不同 OpenAI-compatible API。

尝试接入 DeepSeek 官方 API 时遇到的主要问题是当前 HTTP 客户端不支持 `Transfer-Encoding: chunked`。当上游返回 chunked body 时，JSON parser 会读到 chunk size，导致 `No choices in response`。为通过测试样例，本次项目未对 http 库进行改写。

### 12. 运行集成

`run-agent.sh`脚本封装了启动命令，自动进行环境配置、构建、workspace 检查、session 参数处理，启动 build/c-agent ，注册到系统工具后可以在任一工作目录下使用 `run-agent` 命令运行，`run-agent --help`可以查看具体参数，或查看README.md。

## 工作量估计与实际体验

个人认为一个学期的课堂时间完成该项目是比较充裕的。

## 测试与验证

本项目通过了全部 public 集成测试；

同时运行了 CUnit 专项测试全部通过；

由于在wsl2运行环境下，ASan CUnit 需要关闭 LeakSanitizer 的 leak 检测后运行，否则会出现环境相关的 LSan fatal error。

## 遇到的挑战与解决方案

第一，扩展功能之间会互相影响。比如 subagent 需要 session usage，但又不能和父 agent 写同一个 session；memory 对父 agent 有帮助，但只读 subagent 不应该拥有写 memory 能力。最终通过环境变量和 registry 条件注册解决，某种角度上这也体现了不同运行模式暴露不同工具集合的思想。

第二，在使用学校 api 测试 subagent时遇到了频繁的访问失败问题，添加了日志记录分析后发现是429限速报错，新增了跨进程 LLM rate limiter，让所有 agent 进程在真正发起 LLM 请求前，先共享 workspace 下的锁文件`.agent/llm_rate.lock`。该文件通过 `fcntl` 文件锁协调父代理和子代理，并记录上一次 LLM 请求时间，使得父代理和子代理的 LLM 请求开始时间至少间隔 1500ms。

## 课程改进建议

1. 当前http库的实现过于简化，对不同 API 兼容格式的支持有限，可以扩展完善一下，以及作为 OS 的课程设计，HTTP/JSON/API 兼容性等是否应该占据较多工程量值得考虑。
2. 当前agent是基于 TUI 的，可以考虑一些简单的 GUI 界面，例如制作简单的 vscode 插件，留出 ui 接口其他类似，report 文件夹下有其他课程将该 agent 接入 vscode 插件的简单实现截图。
## 总结

操作系统课设这门课的 lab 个人认为是课设里最有含金量的 lab，code agent 作为一个目前非常火热的话题，也确实比很多传统实验更有意思。它表面上是在做一个 AI agent，但实际写下来会发现，真正困难的部分并不是调用模型，而是如何把模型产生的不确定行为放进一个可控的系统里。

在这个过程中，进程、管道、线程池、文件系统、安全检查、日志、快照和资源预算都不是孤立出现的知识点，而是围绕同一个 agent runtime 自然组合起来。比如 subagent 用进程实现后，就需要考虑父子进程通信、超时终止、usage 汇总和权限隔离；session 需要考虑崩溃后如何恢复；context 管理则需要在有限窗口内决定哪些信息保留、哪些信息压缩。这些问题都比单纯补全几个函数更能体现系统设计能力。

同时，项目的指导文档也非常细致专业，并非是简单列 TODO，而是在一步步构造一个系统：先实现最小 agent loop，再抽象工具注册，再加入并发执行，最后扩展 context、session、memory 和 subagent。整个过程是逐层演进的，能明显感受到一个系统是如何从简单原型慢慢变完整的。