# 项目改进总结

## 1. 上下文与 Token 管理

原先 token 估算主要依赖 `context/token.c` 中约 4 bytes 一个 token 的粗略方式。现在已经调整为优先使用模型 API 返回的真实 token usage，包括 `prompt_tokens`、`completion_tokens` 和 `total_tokens`。

如果模型没有返回 usage，系统仍会回退到原有估算逻辑。这个改动让 context offload、summary 触发、session usage 统计更接近真实模型消耗，也方便后续做评估和预算控制。

## 2. Skill 能力扩展

项目新增了 skill 机制，可通过 `AGENT_SKILLS=1` 启用。agent 会扫描以下位置：

- `skills/`
- `.agent/skills/`
- `AGENT_SKILLS_DIR`

只有在发现可用 skill 时，系统才会注册 `load_skill` 工具。

设计上采用 progressive disclosure：启动时只注入 skill 名称和简短描述，真正需要时再通过工具加载完整 `SKILL.md`。这样既能使用 Anthropic skills 这类外部 skill 资源，也避免一次性把所有 skill 内容塞进 system prompt 造成 token 浪费。

注意目前只在启动时扫描， 运行中添加 skill 不会动态注册。

## 3. Memory 设计升级

旧的单文件 `.agent/memory.md` 模式已经升级为分层 memory：

```text
.agent/project.md
.agent/rules/INDEX.md
.agent/rules/<topic>.md
```

其中：

- `.agent/project.md` 是用户维护的指令性记忆，agent 不会覆盖。
- `.agent/rules/INDEX.md` 是 AI 学习型记忆的索引。
- `.agent/rules/<topic>.md` 用于按主题存储详细学习型记忆。

新增 memory 工具包括：

- `list_memory`
- `read_memory`
- `append_memory`
- `write_memory`

这种结构让项目级说明和 AI 学习到的稳定知识分离，同时也能减少一次性读取 memory 带来的 token 消耗。

该结构参考智谱官网对 Claude Code 的介绍。

## 4. 工具体系增强

在原有 `bash`、`read_file`、`write_file`、`edit_file` 基础上，新增了一批更适合 coding agent 的专用工具。

### Discovery Tools

- `list_dir`：列目录，返回类型、路径和大小。
- `glob_files`：按 glob 匹配查找文件。
- `search_text`：搜索文本并返回 `path:line:content`。

这些工具减少了模型盲目读取大文件或依赖 bash 搜索的情况。

### 行号读写工具

`read_file` 已增强，兼容旧参数，同时支持：

```json
{
  "path": "tools/edit.c",
  "start_line": 80,
  "limit": 40,
  "show_line_numbers": true
}
```

新增 `replace_lines` 工具，用于按行号范围替换内容，并要求 `expected_old` 校验，避免模型行号算错或文件被并发修改后误写。

### 删除工具

新增 `delete_path`，用于安全删除 workspace 内的文件、symlink、空目录或显式递归目录树。

示例：

```json
{"path": "tmp.txt"}
```

递归删除必须显式开启：

```json
{"path": "build", "recursive": true}
```

也支持预览：

```json
{"path": "build", "recursive": true, "dry_run": true}
```

这些增强工具都通过环境变量开关控制。裸跑二进制时默认保持公开测试期望的基础工具列表；通过 `run-agent.sh` 正常运行时默认开启增强工具。

## 5. Sandbox 与安全改进

原有 sandbox 主要保护文件路径，防止绝对路径、`..` 路径和 symlink 逃出 workspace。本次新增了两类安全增强。

### Bash 命令护栏

`bash` 工具现在会在真正 `fork` 前检查高危命令。当前会拦截：

- `rm -r`
- `rm -rf`
- `rm --recursive`
- 删除绝对路径
- 删除 `../` 路径
- 删除 glob 目标，例如 `rm *.o`
- `find ... -delete`
- `mkfs*`
- `shutdown`
- `reboot`
- `poweroff`
- `halt`

这不是完整 OS sandbox，但能拦住常见高危命令，避免模型误删大量文件。

### No-Follow 路径解析

新增 `resolve_workspace_path_no_follow`，供删除类工具使用。它会规范化父目录，但不跟随最终 symlink。

这样 `delete_path` 删除 workspace 内 symlink 时，会删除 symlink 本身，而不是删除 symlink 指向的外部目标。

## 6. LLM 调用稳定性

`llm_chat` 新增 retry 机制。现在会对以下情况进行最多 3 次尝试：

- 连接失败
- 发送失败
- 接收超时
- HTTP 408
- HTTP 429
- HTTP 5xx

普通 JSON 解析错误、400/401/403 等非 transient 错误不会重试。

## 7. 跨进程 LLM Rate Limiter

为缓解 `spawn_subagent` 导致的 429 限流问题，新增了跨进程 LLM rate limiter。

所有 agent 进程在真正发起 LLM 请求前，会共享 workspace 下的锁文件：

```text
.agent/llm_rate.lock
```

该文件通过 `fcntl` 文件锁协调父代理和子代理，并记录上一次 LLM 请求时间。`run-agent.sh` 默认设置：

```bash
AGENT_LLM_MIN_INTERVAL_MS=1500
```

这意味着同一 workspace 内，父代理和子代理的 LLM 请求开始时间至少间隔 1500ms。若仍然遇到 429，可以手动调大：

```bash
AGENT_LLM_MIN_INTERVAL_MS=3000 ./run-agent.sh
```

## 8. DeepSeek 接入尝试与结论

曾尝试增加 DeepSeek 官方 API 脚本，并补充 `LLM_PATH` 和 `LLM_THINKING` 配置，使请求可携带：

```json
{
  "thinking": {
    "type": "disabled"
  }
}
```

后续排查发现，当前 C HTTP 客户端不支持 `Transfer-Encoding: chunked`。当通过 Caddy 转发 DeepSeek 官方 API 时，响应 body 带有 chunk size，导致 JSON parser 收到的不是纯 JSON，从而出现 `No choices in response`。

因此暂时不继续接入 DeepSeek 官方 API。若未来需要支持该路径，建议优先在 HTTP 层实现 chunked response 解码。

# 9. 改进方向

测试发现 bash 工具存在脚本执行时间过长的问题，尤其是执行 find 等搜索命令时，需添加执行超时检测机制。

###

双文件策略：临时文件 + 目标文件

验证后替换：只有完整写入成功才执行替换

原子重命名：rename() 保证替换瞬间完成

崩溃安全：任何时候崩溃都至少保留一份完整数据（旧的json或空的临时文件）

这是配置文件、数据库、快照等需要保证数据完整性场景下的标准做法。

### 

限速锁的使用