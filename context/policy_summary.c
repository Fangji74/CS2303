#include "context/internal.h"

#include "agent/llm_client.h"
#include "config.h"
#include "message.h"
#include "session/session.h"
#include "util.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char SUMMARY_SYSTEM_PROMPT[] =
    "You summarize old conversation history for a coding agent. Preserve "
    "goals, constraints, decisions, file paths, tool results, and unresolved "
    "next steps. Be concise.";

// 判断是否需要应用summary
static bool summary_should_apply(Context *ctx) {
  return ctx_budget_usage(ctx) > g_config.summary_threshold; // 默认0.9
}

// 构建summary的prompt
static char *summary_prompt(Context *ctx, int cutoff, char *err,
                            size_t err_cap) {
  cJSON *items = cJSON_CreateArray();
  if (!items) {
    snprintf(err, err_cap, "failed to create summary message array");
    return NULL;
  }

  for (int i = 0; i < cutoff; i++) {
    cJSON *msg = cJSON_Parse(ctx->history.items[i]);
    if (!msg) {
      msg = cJSON_CreateObject();
      if (!msg) {
        cJSON_Delete(items);
        snprintf(err, err_cap, "failed to create fallback summary entry");
        return NULL;
      }
      cJSON_AddStringToObject(msg, "role", "unknown");
      cJSON_AddStringToObject(msg, "content", ctx->history.items[i]);
    }
    cJSON_AddItemToArray(items, msg);
  }

  char *json = cJSON_PrintUnformatted(items);
  cJSON_Delete(items);
  if (!json) {
    snprintf(err, err_cap, "failed to serialize summary prefix");
    return NULL;
  }

  char *prompt = xasprintf(
      "Compress the following old conversation prefix into one handoff "
      "summary for the same coding agent. Keep concrete facts and omit "
      "chatter.\n\nMessages JSON:\n%s",
      json);
  free(json);
  return prompt;
}

// 核心函数 生成summary并替换历史记录
static int summary_apply(Context *ctx, char *err, size_t err_cap) {
  char local_err[512];
  if (!err || err_cap == 0) {
    err = local_err;
    err_cap = sizeof(local_err);
  }
  
  // 保护历史记录 默认同offload为4
  if (ctx->history.len <= KEEP_RECENT_MSGS)
    return 0;

  int cutoff = ctx->history.len - KEEP_RECENT_MSGS;
  char *prompt = summary_prompt(ctx, cutoff, err, err_cap);
  if (!prompt)
    return -1;

  MessageList request;
  msg_list_init(&request);
  char *request_msg = msg_user_json(prompt);
  free(prompt);
  if (!request_msg) {
    snprintf(err, err_cap, "failed to build summary request message");
    return -1;
  }
  msg_list_push(&request, request_msg);

  LLMResponse response;
  int rc = llm_chat(&request, SUMMARY_SYSTEM_PROMPT, g_config.model, &response,
                    err, err_cap);
  msg_list_free(&request);
  if (rc != 0)
    return -1;
  session_log_llm_usage(NULL, "summary", &response);

  if (!response.content || response.content[0] == '\0') {
    llm_response_free(&response);
    snprintf(err, err_cap, "summary LLM returned empty content");
    return -1;
  }

  char *summary_body =
      xasprintf("Summary of earlier conversation:\n%s", response.content);
  char *summary_msg = msg_user_json(summary_body);
  free(summary_body);
  llm_response_free(&response);

  if (!summary_msg) {
    snprintf(err, err_cap, "failed to build summary message");
    return -1;
  }

  ctx_replace_range(ctx, 0, cutoff, summary_msg);
  return 0;
}

// 定义summary policy
ContextPolicy summary_policy = {
    .name = "summary",
    .should_apply = summary_should_apply,
    .apply = summary_apply,
};
