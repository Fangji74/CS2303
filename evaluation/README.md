# Evaluation 统计文件说明

Evaluation 扩展会把 agent 和 subagent 的 LLM 使用量累计写入：

```text
.agent/evaluation/token_usage_summary.json
```

该文件是 workspace 级别的累计统计。父 agent 每次成功收到 LLM 响应后会更新它；subagent 不直接写这个文件，而是先写临时 usage 报告，再由父 agent 合并。

## JSON 结构

示例：

```json
{
  "version": 1,
  "workdir": "/path/to/workspace",
  "updated_at": 1710000000,
  "agent": {
    "llm_calls": 4,
    "prompt_tokens": 12000,
    "completion_tokens": 1500,
    "total_tokens": 13500,
    "by_kind": {
      "main": {
        "llm_calls": 3,
        "prompt_tokens": 9000,
        "completion_tokens": 1200,
        "total_tokens": 10200
      },
      "summary": {
        "llm_calls": 1,
        "prompt_tokens": 3000,
        "completion_tokens": 300,
        "total_tokens": 3300
      }
    }
  },
  "subagents": {
    "runs": 2,
    "succeeded": 2,
    "failed": 0,
    "timed_out": 0,
    "budget_exceeded_runs": 0,
    "elapsed_ms": 5000,
    "llm_calls": 3,
    "prompt_tokens": 8000,
    "completion_tokens": 900,
    "total_tokens": 8900
  },
  "total": {
    "llm_calls": 7,
    "prompt_tokens": 20000,
    "completion_tokens": 2400,
    "total_tokens": 22400
  },
  "sessions": {
    "20260621-100000-12345": {
      "agent": {},
      "subagents": {},
      "total": {}
    }
  }
}
```

## 字段含义

- `version`：统计文件格式版本。
- `workdir`：该统计文件对应的 workspace。
- `updated_at`：最后更新时间，Unix 时间戳。
- `agent`：父 agent 自身的 LLM 调用统计。
- `agent.by_kind`：按调用类型分类统计，例如 `main` 表示主对话调用，`summary` 表示上下文摘要调用。
- `subagents`：所有 subagent 运行的累计统计。
- `total`：`agent` 和 `subagents` 的总和。
- `sessions`：按 session id 分桶保存同样的统计结构；没有 session id 时会使用 `no-session`。

常用 token 字段：

- `llm_calls`：LLM 调用次数。
- `prompt_tokens`：输入 token 数。
- `completion_tokens`：输出 token 数。
- `total_tokens`：总 token 数。

subagent 额外字段：

- `runs`：subagent 运行次数。
- `succeeded` / `failed`：成功和失败次数。
- `timed_out`：超时次数。
- `budget_exceeded_runs`：超过预算的运行次数。
- `elapsed_ms`：subagent 总运行时间，单位毫秒。
