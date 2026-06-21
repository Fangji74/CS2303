/*
 * agent.c — orchestration between user input, LLM turns, and tool execution.
 *
 * The skeleton below is sized for Phase A: one request in, one request out,
 * no persistent state to speak of. Phase B and Phase C will both require
 * you to revisit `struct Agent`, agent_create, and agent_free — treat what
 * is here as a starting point, not a contract.
 */
#include "agent.h"

#include "config.h"
#include "context/context.h"
#include "llm_client.h"
#include "message.h"
#include "session/session.h"
#include "tools/executor.h"
#include "tools/tools.h"
#include "ui/ui.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void prompt_append(char **prompt, const char *text) {
  char *next = xasprintf("%s%s", *prompt, text);
  free(*prompt);
  *prompt = next;
}

static char *build_system_prompt(void) {
  char *prompt = xasprintf(
      "You are a coding agent running in the CLI at %s.\n"
      "Use the provided tools when you need to inspect files, run commands, "
      "or edit code.\n",
      g_config.workdir);

  if (g_config.memory_enabled) {
    char *memory = memory_prompt_text();
    prompt_append(&prompt, memory);
    free(memory);
  }

  if (g_config.subagent_enabled && g_config.subagent_depth == 0) {
    prompt_append(&prompt,
                  "For independent investigation tasks, you may use "
                  "spawn_subagent to run a separate agent with its own context "
                  "and return only its compact result.\n");
  }

  if (g_config.skills_enabled) {
    char *skills = skills_prompt_text();
    if (skills[0])
      prompt_append(&prompt, skills);
    free(skills);
  }

  prompt_append(&prompt,
                "Return a short, final text reply when the task is done.");
  return prompt;
}

#define MAX_AGENT_TURNS 40 // 测试时更改为40

struct Agent {
  char *system_prompt; // 系统prompt
  char *last_reply; // 最终回复
  Context *ctx; // 上下文
  Session *session; // 会话
  bool budget_exceeded; // 预算控制
  char budget_reason[160]; // 预算控制
};

// 记录预算超出状态和原因
static void mark_budget_exceeded(Agent *a, const char *reason) {
  if (!a)
    return;
  a->budget_exceeded = true;
  snprintf(a->budget_reason, sizeof(a->budget_reason), "%s",
           reason ? reason : "budget exceeded");
}

// 根据配置返回agent的最大ReAct轮数 默认20
static int agent_turn_limit(void) {
  if (g_config.agent_max_turns > 0 &&
      g_config.agent_max_turns < MAX_AGENT_TURNS)
    return g_config.agent_max_turns;
  return MAX_AGENT_TURNS;
}

// 检查LLM调用预算 父代理默认不限制调用次数
static int check_llm_call_budget(Agent *a, char *err, size_t err_cap) {
  if (g_config.agent_max_llm_calls <= 0)
    return 0;

  int used = session_process_llm_calls();
  if (used < g_config.agent_max_llm_calls)
    return 0;

  snprintf(err, err_cap, "LLM call budget exceeded (%d >= %d)", used,
           g_config.agent_max_llm_calls);
  mark_budget_exceeded(a, err);
  return -1;
}

// 检查总token预算 父代理默认不限制总token
static int check_total_token_budget(Agent *a, char *err, size_t err_cap) {
  if (g_config.agent_max_total_tokens <= 0)
    return 0;

  long used = session_process_total_tokens();
  if (used <= g_config.agent_max_total_tokens)
    return 0;

  snprintf(err, err_cap, "LLM token budget exceeded (%ld > %d)", used,
           g_config.agent_max_total_tokens);
  mark_budget_exceeded(a, err);
  return -1;
}

// 创建agent对象
Agent *agent_create(void) {
  Agent *a = calloc(1, sizeof(*a));
  if (!a)
    return NULL;
  a->system_prompt = build_system_prompt(); // 配置系统prompt
  a->ctx = ctx_create(g_config.context_window); // 创建上下文对象
  if (!a->ctx) {
    free(a->system_prompt);
    free(a);
    return NULL;
  }
  // 注册上下文策略
  ctx_add_policy(a->ctx, &offload_policy);
  ctx_add_policy(a->ctx, &summary_policy);

  char err[512] = {0};
  a->session = session_open(a->ctx, err, sizeof(err)); // 打开会话
  if (!a->session && err[0]) {
    fprintf(stderr, "session_open: %s\n", err);
    ctx_free(a->ctx);
    free(a->system_prompt);
    free(a);
    return NULL;
  }
  return a;
}

// 释放agent对象
void agent_free(Agent *a) {
  if (!a)
    return;
  // 如果AGENT_USAGE_PATH存在 将当前进程usage写入对应文件（子代理）
  session_write_process_usage(g_config.usage_path,
                              g_config.subagent_depth > 0 ? "subagent"
                                                           : "agent",
                              a->budget_exceeded, a->budget_reason);
  session_close(a->session, a->ctx, "normal");
  ctx_free(a->ctx);
  free(a->system_prompt);
  free(a->last_reply);
  free(a);
}

// agent核心函数
const char *agent_chat(Agent *a, const char *user_input) {
  /*
   * TODO(student, Part 1A):
   *
   * Drive one user turn:
   *
   *   1. Build a MessageList and push the user message.
   *   2. Call llm_chat. On failure, print the error to stderr and
   *      return NULL.
   *   3. If the response carries no tool calls, cache its content on
   *      `a` (so the returned pointer stays valid until the next call),
   *      release everything else, and return it.
   *   4. Otherwise, push the assistant message into history, execute
   *      the tool the LLM asked for, push the result back as a tool
   *      message (msg_tool_json in message.h), and call llm_chat again.
   */
  if (!a || !user_input)
    return NULL;

  session_log_task_start(a->session, user_input); // 记录开始事件

  char *user_msg = msg_user_json(user_input);
  session_log_message(a->session, user_msg); // 记录用户消息
  ctx_push(a->ctx, user_msg); // 写入上下文
  session_save_snapshot(a->session, a->ctx); // 保存快照

  char err[512] = {0};

  int turn_limit = agent_turn_limit(); // agent_turn_limit默认设为最大的20
  for (int turn = 0; turn < turn_limit; turn++) {
    LLMResponse response;
    ui_begin_thinking();
    err[0] = '\0';
    if (ctx_reclaim(a->ctx, err, sizeof(err)) != 0) { // 回收上下文
      ui_idle();
      fprintf(stderr, "ctx_reclaim: %s\n", err);
      session_log_task_end(a->session, false, "ctx_reclaim failed"); // 记录结束事件
      session_save_snapshot(a->session, a->ctx); // 保存快照
      return NULL;
    }
    session_save_snapshot(a->session, a->ctx);

    if (check_llm_call_budget(a, err, sizeof(err)) != 0) { // 检查LLM调用预算
      ui_idle();
      fprintf(stderr, "agent_chat: %s\n", err);
      session_log_task_end(a->session, false, "llm call budget exceeded");
      session_save_snapshot(a->session, a->ctx);
      return NULL;
    }

    if (llm_chat(ctx_history(a->ctx), a->system_prompt, g_config.model,
                 &response, err, sizeof(err)) != 0) { // 调用LLM接口
      ui_idle();
      fprintf(stderr, "llm_chat: %s\n", err);
      session_log_llm_error(a->session, "main", turn, err);
      session_log_task_end(a->session, false, "llm_chat failed");
      session_save_snapshot(a->session, a->ctx);
      return NULL;
    }
    ctx_record_prompt_tokens(a->ctx, response.prompt_tokens); // 模型返回token数校准context预算
    session_log_llm_usage(a->session, "main", &response); // 模型返回token数校准session的llm_usage
    if (check_total_token_budget(a, err, sizeof(err)) != 0) { // 总token预算检查（子代理token预算）
      ui_idle();
      fprintf(stderr, "agent_chat: %s\n", err);
      llm_response_free(&response);
      session_log_task_end(a->session, false, "llm token budget exceeded");
      session_save_snapshot(a->session, a->ctx);
      return NULL;
    }

    // 无tool_call
    if (response.n_tool_calls == 0) {
      free(a->last_reply);
      a->last_reply = xstrdup(response.content ? response.content : "");
      char *assistant_msg =
          xstrdup(response.raw_message ? response.raw_message : "");
      session_log_message(a->session, assistant_msg); // 记录msg
      ctx_push_with_tokens(a->ctx, assistant_msg, response.completion_tokens); // 写入上下文
      session_log_task_end(a->session, true, "assistant final reply");
      session_save_snapshot(a->session, a->ctx);
      llm_response_free(&response);
      return a->last_reply;
    }

    // 有tool_call
    char *assistant_msg =
        xstrdup(response.raw_message ? response.raw_message : "");
    session_log_message(a->session, assistant_msg);
    ctx_push_with_tokens(a->ctx, assistant_msg, response.completion_tokens);
    session_log_tool_round(a->session, response.tool_calls,
                           response.n_tool_calls); // 记录tool调用

    char **tool_msgs =
        xmalloc((size_t)response.n_tool_calls * sizeof(*tool_msgs));
    if (executor_run_tools(response.tool_calls, response.n_tool_calls,
                           tool_msgs, err, sizeof(err)) != 0) { // （并行）执行工具
      ui_idle();
      fprintf(stderr, "executor_run_tools: %s\n", err);
      free(tool_msgs);
      llm_response_free(&response);
      session_log_task_end(a->session, false, "executor_run_tools failed");
      session_save_snapshot(a->session, a->ctx);
      return NULL;
    }
    // 将每个工具结果写入上下文
    for (int i = 0; i < response.n_tool_calls; i++) {
      session_log_message(a->session, tool_msgs[i]);
      ctx_push(a->ctx, tool_msgs[i]);
    }
    session_save_snapshot(a->session, a->ctx);

    free(tool_msgs);
    llm_response_free(&response);
  }

  if (turn_limit < MAX_AGENT_TURNS) { // 子代理/用户超出最大调用次数
    snprintf(err, sizeof(err), "agent turn budget exceeded (%d turns)",
             turn_limit);
    mark_budget_exceeded(a, err);
    fprintf(stderr, "agent_chat: %s\n", err);
  } else { // agent自身超出最大调用次数
    fprintf(stderr, "agent_chat: exceeded maximum tool turns (%d)\n",
            MAX_AGENT_TURNS);
  }
  ui_idle();
  session_log_task_end(a->session, false,
                       turn_limit < MAX_AGENT_TURNS
                           ? "agent turn budget exceeded"
                           : "maximum tool turns exceeded");
  session_save_snapshot(a->session, a->ctx);
  return NULL;
}
