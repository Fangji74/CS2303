# C Agent 使用说明

操作系统课设的 C 实现的 coding agent。实验报告在 report 文件夹下,当前环境配置文件 .agent.env 中未添加 API_KEY。

## 常用命令

```bash
./run-agent.sh --new
./run-agent.sh --resume
./run-agent.sh --resume=<session-id>
./run-agent.sh --list-sessions
./run-agent.sh --no-session
```

含义：

- `--new`：开启新的 workspace 绑定 session。
- `--resume`：恢复当前 workspace 的最近一次 session。
- `--resume=<session-id>`：恢复指定 session。
- `--list-sessions`：列出当前 workspace 的 session。
- `--no-session`：关闭 session 日志和快照。

## 模型服务配置

`run-agent.sh` 会自动加载项目根目录下的 `.agent.env`。使用校内API配置如下：

```bash
MODEL_ID=deepseek-chat
LLM_HOST=127.0.0.1
LLM_PORT=18080
API_KEY=your_api_key_here
MAX_TOKENS=8000
CONTEXT_WINDOW=32000
OFFLOAD_THRESHOLD=0.8
SUMMARY_THRESHOLD=0.9
AGENT_LLM_MIN_INTERVAL_MS=1500
```

## 工具开关

常用功能可以通过环境变量打开或关闭，run-agent 运行方式默认都开启

```bash
AGENT_MEMORY=1
AGENT_SUBAGENT=1
AGENT_DISCOVERY_TOOLS=1
AGENT_LINE_TOOLS=1
AGENT_DELETE_TOOL=1
AGENT_SKILLS=1
```

主要工具：

- `read_file`：读取 workspace 内文件，支持 `start_line`、`limit` 和行号显示。
- `write_file`：覆盖写入 workspace 内文件。
- `edit_file`：替换文件中第一次出现的精确文本。
- `replace_lines`：按行号替换，并用 `expected_old` 校验旧内容。
- `list_dir`、`glob_files`、`search_text`：结构化目录发现和文本搜索。
- `bash`：执行 shell 命令，带危险命令 guard。
- `delete_path`：安全删除文件、symlink、空目录或显式递归目录树。
- `list_memory`、`read_memory`、`append_memory`、`write_memory`：读取和维护项目 memory。
- `load_skill`：按需加载本地 skill 指令。
- `spawn_subagent`：启动受预算控制的子代理做独立调查。

## Memory

启用 `AGENT_MEMORY=1` 后，agent 会使用分层持久记忆：

```text
.agent/project.md
.agent/rules/INDEX.md
.agent/rules/<topic>.md
```

其中：

- `.agent/project.md` 是用户维护的项目指令性记忆，agent 不会通过 memory 工具覆盖它。
- `.agent/rules/INDEX.md` 是 AI 维护的学习型记忆索引。
- `.agent/rules/<topic>.md` 是具体 topic 的学习型记忆。

## Skills

启用 skill：

```bash
AGENT_SKILLS=1
```

默认会扫描：

```text
skills/
.agent/skills/
```

也可以指定目录：

```bash
AGENT_SKILLS_DIR=skills
```

每个 skill 通常是一个包含 `SKILL.md` 的目录。启动时 system prompt 只会列出 skill 名称和描述，当模型认为某个 skill 相关时，会调用 `load_skill` 读取完整内容。

目前有 code-review frontend-design review-implementing 三个示例skill

## Subagent

启用子代理：

```bash
AGENT_SUBAGENT=1
```

`spawn_subagent` 会启动一个独立 agent 进程，拥有自己的上下文。父代理只会收到子代理最终结果，默认预算：

```text
max_seconds = 120
max_llm_calls = 6
max_total_tokens = 20000
max_turns = 8
```

子代理默认是只读,只有调用时设置 `allow_write=true` 才会允许写工具。子代理不能继续创建子代理。

## Session 和 Evaluation

开启 session 后，每次运行会写入：

```text
.agent/sessions/<session-id>/
  events.jsonl
  snapshot.json
```

`events.jsonl` 是事件日志，记录任务开始结束、LLM usage、工具轮次、上下文压缩等事件。

`snapshot.json` 是可恢复状态，用于 `--resume`。

token usage 汇总写入：

```text
.agent/evaluation/token_usage_summary.json
```

父代理每次 LLM 成功回复后会立刻累计 usage。子代理不会直接写这个 summary，而是先写临时 usage 报告，再由父代理统一合并。

## 构建和测试

手动构建：

```bash
make
```

运行测试：

```bash
make test
make test-cunit
```

`run-agent.sh` 每次启动前会自动执行 `make -C <project-root>`，确保运行的是最新构建。

## 注意事项

- 不能把系统目录作为 workspace，脚本会拒绝 `/etc`、`/usr`、`/var` 等路径。
- 文件工具会限制在 workspace 内，symlink 和 `..` 路径会经过 sandbox 检查。
- 如果父代理和子代理同时请求模型，`AGENT_LLM_MIN_INTERVAL_MS` 会作为跨进程请求间隔限制，缓解 429 限流。
