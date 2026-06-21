#include "tools/eval_usage.h"

#include "config.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// 确保.agent/evaluation目录存在
static int ensure_eval_dir(char **out_dir) {
  char *agent_dir = xasprintf("%s/.agent", g_config.workdir);
  char *eval_dir = xasprintf("%s/evaluation", agent_dir);

  if (mkdir(agent_dir, 0755) != 0 && errno != EEXIST) {
    free(agent_dir);
    free(eval_dir);
    return -1;
  }
  if (mkdir(eval_dir, 0755) != 0 && errno != EEXIST) {
    free(agent_dir);
    free(eval_dir);
    return -1;
  }

  free(agent_dir);
  *out_dir = eval_dir;
  return 0;
}

// 读取整个文件内容到内存 文件不存在或读取失败返回NULL
static char *read_all_file(const char *path) {
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return NULL;

  if (fseek(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    return NULL;
  }
  long n = ftell(fp);
  if (n < 0) {
    fclose(fp);
    return NULL;
  }
  rewind(fp);

  char *buf = xmalloc((size_t)n + 1);
  size_t got = fread(buf, 1, (size_t)n, fp);
  int read_error = ferror(fp);
  fclose(fp);
  if (read_error) {
    free(buf);
    return NULL;
  }
  buf[got] = '\0';
  return buf;
}

// 获取对象字段 字段不存在或类型不对时重建为空对象
static cJSON *get_object(cJSON *root, const char *name) {
  cJSON *obj = cJSON_GetObjectItem(root, name);
  if (obj && cJSON_IsObject(obj))
    return obj;

  cJSON_DeleteItemFromObject(root, name);
  return cJSON_AddObjectToObject(root, name);
}

// 读取summary对象中的数字字段 缺省时按0处理
static long number_value(cJSON *obj, const char *name) {
  cJSON *item = cJSON_GetObjectItem(obj, name);
  return (item && cJSON_IsNumber(item)) ? (long)item->valuedouble : 0;
}

// 读取子代理usage报告中的数字字段
static long usage_number(const cJSON *usage, const char *name) {
  cJSON *item = cJSON_GetObjectItem((cJSON *)usage, name);
  return (item && cJSON_IsNumber(item)) ? (long)item->valuedouble : 0;
}

// 读取子代理usage报告中的布尔字段
static bool usage_bool(const cJSON *usage, const char *name) {
  cJSON *item = cJSON_GetObjectItem((cJSON *)usage, name);
  return item && cJSON_IsBool(item) && cJSON_IsTrue(item);
}

// 覆盖写入数字字段
static void set_number(cJSON *obj, const char *name, long value) {
  cJSON_DeleteItemFromObject(obj, name);
  cJSON_AddNumberToObject(obj, name, (double)value);
}

// 在原数字字段基础上累加
static void add_number(cJSON *obj, const char *name, long delta) {
  set_number(obj, name, number_value(obj, name) + delta);
}

// 读取已有summary 如果不存在或格式损坏则创建新的JSON对象
static cJSON *load_summary(const char *path) {
  char *body = read_all_file(path);
  cJSON *root = body ? cJSON_Parse(body) : NULL;
  free(body);

  if (!root || !cJSON_IsObject(root)) {
    cJSON_Delete(root);
    root = cJSON_CreateObject();
  }

  cJSON_DeleteItemFromObject(root, "version");
  cJSON_AddNumberToObject(root, "version", 1);
  cJSON_DeleteItemFromObject(root, "workdir");
  cJSON_AddStringToObject(root, "workdir", g_config.workdir);
  return root;
}

// 根据agent和subagents重新计算total字段
static void recompute_total_fields(cJSON *agent, cJSON *subagents,
                                   cJSON *total) {
  set_number(total, "llm_calls", number_value(agent, "llm_calls") +
                                      number_value(subagents, "llm_calls"));
  set_number(total, "prompt_tokens",
             number_value(agent, "prompt_tokens") +
                 number_value(subagents, "prompt_tokens"));
  set_number(total, "completion_tokens",
             number_value(agent, "completion_tokens") +
                 number_value(subagents, "completion_tokens"));
  set_number(total, "total_tokens", number_value(agent, "total_tokens") +
                                          number_value(subagents,
                                                       "total_tokens"));
}

// 重新计算workspace级别total
static void recompute_total(cJSON *root) {
  recompute_total_fields(get_object(root, "agent"), get_object(root, "subagents"),
                         get_object(root, "total"));
}

// 获取当前session的统计桶 没有session_id时使用no-session
static cJSON *session_bucket(cJSON *root, const char *session_id) {
  const char *key = (session_id && session_id[0]) ? session_id : "no-session";
  cJSON *sessions = get_object(root, "sessions");
  return get_object(sessions, key);
}

// 写回summary文件 使用临时文件再rename减少写坏风险
static void write_summary(const char *path, cJSON *root) {
  cJSON_DeleteItemFromObject(root, "updated_at");
  cJSON_AddNumberToObject(root, "updated_at", (double)time(NULL));
  recompute_total(root);

  char *json = cJSON_Print(root);
  if (!json)
    return;

  char *tmp = xasprintf("%s.tmp", path);
  FILE *fp = fopen(tmp, "wb");
  if (fp) {
    fputs(json, fp);
    if (fclose(fp) == 0)
      rename(tmp, path);
  }
  free(tmp);
  free(json);
}

// 通用更新流程 读取summary -> mutate修改 -> 写回summary
static void update_summary(void (*mutate)(cJSON *root, void *ctx), void *ctx) {
  char *eval_dir = NULL;
  if (ensure_eval_dir(&eval_dir) != 0)
    return;

  char *path = xasprintf("%s/token_usage_summary.json", eval_dir);
  free(eval_dir);

  cJSON *root = load_summary(path);
  mutate(root, ctx);
  write_summary(path, root);
  cJSON_Delete(root);
  free(path);
}

typedef struct {
  const char *session_id;
  const char *kind;
  long prompt_tokens;
  long completion_tokens;
  long total_tokens;
} LLMUsageCtx;

// 累加一次LLM回复usage 同时按kind分组
static void add_llm_usage(cJSON *agent, const char *kind, long prompt_tokens,
                          long completion_tokens, long total_tokens) {
  add_number(agent, "llm_calls", 1);
  add_number(agent, "prompt_tokens", prompt_tokens);
  add_number(agent, "completion_tokens", completion_tokens);
  add_number(agent, "total_tokens", total_tokens);

  cJSON *by_kind = get_object(agent, "by_kind");
  cJSON *kind_obj = get_object(by_kind, (kind && kind[0]) ? kind : "main");
  add_number(kind_obj, "llm_calls", 1);
  add_number(kind_obj, "prompt_tokens", prompt_tokens);
  add_number(kind_obj, "completion_tokens", completion_tokens);
  add_number(kind_obj, "total_tokens", total_tokens);
}

// 父代理每次LLM成功回复后 更新workspace总账和当前session分桶
static void mutate_llm_response(cJSON *root, void *opaque) {
  LLMUsageCtx *ctx = opaque;

  add_llm_usage(get_object(root, "agent"), ctx->kind, ctx->prompt_tokens,
                ctx->completion_tokens, ctx->total_tokens);

  cJSON *bucket = session_bucket(root, ctx->session_id);
  add_llm_usage(get_object(bucket, "agent"), ctx->kind, ctx->prompt_tokens,
                ctx->completion_tokens, ctx->total_tokens);
  recompute_total_fields(get_object(bucket, "agent"),
                         get_object(bucket, "subagents"),
                         get_object(bucket, "total"));
}

// 记录一次父代理LLM调用的token usage
void eval_usage_add_llm_response(const char *session_id, const char *kind,
                                 long prompt_tokens, long completion_tokens,
                                 long total_tokens) {
  LLMUsageCtx ctx = {.session_id = session_id,
                     .kind = kind,
                     .prompt_tokens = prompt_tokens,
                     .completion_tokens = completion_tokens,
                     .total_tokens = total_tokens};
  update_summary(mutate_llm_response, &ctx);
}

typedef struct {
  const char *session_id;
  bool ok;
  bool timed_out;
  long elapsed_ms;
  const cJSON *usage;
} SubagentUsageCtx;

// 合并一次子代理运行结果 子代理本身不直接写正式summary
static void mutate_subagent(cJSON *root, void *opaque) {
  SubagentUsageCtx *ctx = opaque;
  cJSON *subagents = get_object(root, "subagents");
  cJSON *bucket = session_bucket(root, ctx->session_id);
  cJSON *session_subagents = get_object(bucket, "subagents");

  add_number(subagents, "runs", 1);
  add_number(subagents, ctx->ok ? "succeeded" : "failed", 1);
  add_number(session_subagents, "runs", 1);
  add_number(session_subagents, ctx->ok ? "succeeded" : "failed", 1);
  if (ctx->timed_out)
    add_number(subagents, "timed_out", 1);
  if (ctx->timed_out)
    add_number(session_subagents, "timed_out", 1);
  add_number(subagents, "elapsed_ms", ctx->elapsed_ms);
  add_number(session_subagents, "elapsed_ms", ctx->elapsed_ms);

  // 没拿到子代理usage时 只记录运行次数和耗时
  if (!ctx->usage) {
    recompute_total_fields(get_object(bucket, "agent"),
                           get_object(bucket, "subagents"),
                           get_object(bucket, "total"));
    return;
  }

  // 将子代理临时usage报告累加到subagents统计
  add_number(subagents, "llm_calls", usage_number(ctx->usage, "llm_calls"));
  add_number(session_subagents, "llm_calls",
             usage_number(ctx->usage, "llm_calls"));
  add_number(subagents, "prompt_tokens",
             usage_number(ctx->usage, "prompt_tokens"));
  add_number(session_subagents, "prompt_tokens",
             usage_number(ctx->usage, "prompt_tokens"));
  add_number(subagents, "completion_tokens",
             usage_number(ctx->usage, "completion_tokens"));
  add_number(session_subagents, "completion_tokens",
             usage_number(ctx->usage, "completion_tokens"));
  add_number(subagents, "total_tokens",
             usage_number(ctx->usage, "total_tokens"));
  add_number(session_subagents, "total_tokens",
             usage_number(ctx->usage, "total_tokens"));
  if (usage_bool(ctx->usage, "budget_exceeded")) {
    add_number(subagents, "budget_exceeded_runs", 1);
    add_number(session_subagents, "budget_exceeded_runs", 1);
  }
  recompute_total_fields(get_object(bucket, "agent"),
                         get_object(bucket, "subagents"),
                         get_object(bucket, "total"));
}

// 记录一次spawn_subagent结果 由父代理读取子代理临时usage后调用
void eval_usage_add_subagent_result(const char *session_id, bool ok,
                                    bool timed_out, long elapsed_ms,
                                    const cJSON *usage) {
  SubagentUsageCtx ctx = {.session_id = session_id,
                          .ok = ok,
                          .timed_out = timed_out,
                          .elapsed_ms = elapsed_ms,
                          .usage = usage};
  update_summary(mutate_subagent, &ctx);
}
