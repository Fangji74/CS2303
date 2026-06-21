/* Conversation context: message history plus budget-driven reclamation. */
#include "context/internal.h"

#include "session/session.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Context *ctx_create(int context_window) {
  Context *ctx = calloc(1, sizeof(*ctx));
  if (!ctx)
    return NULL;
  msg_list_init(&ctx->history);
  ctx->context_window = context_window;
  return ctx;
}

void ctx_free(Context *ctx) {
  if (!ctx)
    return;
  msg_list_free(&ctx->history);
  free(ctx->message_tokens);
  free(ctx);
}

void ctx_add_policy(Context *ctx, ContextPolicy *policy) {
  if (ctx->policy_count >= MAX_POLICIES) {
    fprintf(stderr, "[context] warning: max policies reached, ignoring %s\n",
            policy->name);
    return;
  }
  ctx->policies[ctx->policy_count++] = policy;
}

// 指数扩容 message_tokens 数组
static void ensure_token_cap(Context *ctx, int needed) {
  if (ctx->message_token_cap >= needed)
    return;

  int new_cap = ctx->message_token_cap ? ctx->message_token_cap * 2 : 16;
  while (new_cap < needed)
    new_cap *= 2;
  ctx->message_tokens =
      xrealloc(ctx->message_tokens, (size_t)new_cap * sizeof(int));
  ctx->message_token_cap = new_cap;
}

// 计算token数
static int message_token_count(const char *msg_json, int known_tokens) {
  if (known_tokens > 0)
    return known_tokens;
  return ctx_estimate_tokens(msg_json);
}

// message 放入上下文
void ctx_push_with_tokens(Context *ctx, char *msg_json, int known_tokens) {
  int tokens = message_token_count(msg_json, known_tokens);
  ensure_token_cap(ctx, ctx->history.len + 1); // 扩容token数组
  ctx->message_tokens[ctx->history.len] = tokens;
  ctx->message_token_sum += tokens;
  msg_list_push(&ctx->history, msg_json);
}

void ctx_push(Context *ctx, char *msg_json) {
  ctx_push_with_tokens(ctx, msg_json, 0);
}

// 计算模型返回的 prompt_tokens 和本地 message token sum 之间的差值
void ctx_record_prompt_tokens(Context *ctx, int prompt_tokens) {
  if (!ctx || prompt_tokens <= 0)
    return;
  ctx->token_base = prompt_tokens - ctx->message_token_sum;
  ctx->has_model_token_base = true;
}

// 校准真实token数
int ctx_total_tokens(const Context *ctx) {
  int total = ctx->message_token_sum;
  if (ctx->has_model_token_base)
    total += ctx->token_base;
  return total > 0 ? total : 0;
}

float ctx_budget_usage(const Context *ctx) {
  if (ctx->context_window <= 0)
    return 0.0f;
  return (float)ctx_total_tokens(ctx) / (float)ctx->context_window;
}

const MessageList *ctx_history(const Context *ctx) { return &ctx->history; }

int ctx_next_offload_id(const Context *ctx) { return ctx->next_offload_id; }

void ctx_set_next_offload_id(Context *ctx, int next_id) {
  ctx->next_offload_id = next_id < 0 ? 0 : next_id;
}

// 替换message并更新token计数 offload policy会用到
void ctx_replace_msg(Context *ctx, int index, char *new_json) {
  if (index < 0 || index >= ctx->history.len)
    return;
  int old_tokens = ctx->message_tokens[index];
  int new_tokens = ctx_estimate_tokens(new_json);
  ctx->message_tokens[index] = new_tokens;
  ctx->message_token_sum += new_tokens - old_tokens;
  free(ctx->history.items[index]);
  ctx->history.items[index] = new_json;
}

/*
 * Replace history[from:to) with a single message. Frees the removed ones and
 * shifts the tail left. Caller surrenders ownership of new_json.
 */
void ctx_replace_range(Context *ctx, int from, int to, char *new_json) {
  if (from < 0 || to > ctx->history.len || from >= to)
    return;

  int removed_tokens = 0;
  for (int i = from; i < to; i++)
    removed_tokens += ctx->message_tokens[i];
  int new_tokens = ctx_estimate_tokens(new_json);

  for (int i = from; i < to; i++)
    free(ctx->history.items[i]);

  ctx->history.items[from] = new_json;
  ctx->message_tokens[from] = new_tokens;

  int range = to - from;
  int tail = ctx->history.len - to;
  if (tail > 0) {
    memmove(&ctx->history.items[from + 1], &ctx->history.items[to],
            (size_t)tail * sizeof(char *));
    memmove(&ctx->message_tokens[from + 1], &ctx->message_tokens[to],
            (size_t)tail * sizeof(int));
  }
  ctx->history.len -= range - 1;
  ctx->message_token_sum += new_tokens - removed_tokens;
}

// 执行上下文回收 应用所有触发的策略 并检查上下文窗口限制
// 目前实现较为保守 若所有policy执行后仍超出限制 不循环执行直接报错
int ctx_reclaim(Context *ctx, char *err, size_t err_cap) {
  for (int i = 0; i < ctx->policy_count; i++) {
    ContextPolicy *p = ctx->policies[i];
    if (!p->should_apply(ctx))
      continue;

    int before = ctx_total_tokens(ctx);
    printf("[context] policy \"%s\" triggered at %.1f%% (%d tokens)\n", p->name,
           ctx_budget_usage(ctx) * 100.0f, before);

    if (p->apply(ctx, err, err_cap) != 0)
      return -1;

    int after = ctx_total_tokens(ctx);
    session_log_context_policy(p->name, before, after);
    printf("[context] policy \"%s\" complete: %d -> %d tokens\n", p->name,
           before, after);
  }

  int total = ctx_total_tokens(ctx);
  if (ctx->context_window > 0 && total > ctx->context_window) {
    snprintf(err, err_cap, "context window exceeded (%d > %d tokens)", total,
             ctx->context_window);
    return -1;
  }
  return 0;
}
