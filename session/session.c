#include "session/session.h"

#include "cJSON.h"
#include "config.h"
#include "message.h"
#include "tools/eval_usage.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
  int tasks_started;
  int tasks_succeeded;
  int tasks_failed;
  int llm_calls;
  int tool_rounds;
  int tool_calls;
  int context_offloads;
  int context_summaries;
  long prompt_tokens;
  long completion_tokens;
  long total_tokens;
} SessionMetrics; // 会话指标统计

struct Session {
  char *id;
  char *dir; // session目录路径
  char *events_path; // events.jsonl
  FILE *events;
  SessionMetrics metrics;
  bool task_open; // 当前是否有未结束的任务 避免重复打开
};

static Session *g_current_session = NULL; // 当前活动的会话
static SessionMetrics g_process_metrics; // 进程级别的指标统计 用于子代理usage报告和预算检查

static void free_session(Session *s) {
  if (!s)
    return;
  if (s->events)
    fclose(s->events);
  free(s->id);
  free(s->dir);
  free(s->events_path);
  free(s);
}

static bool valid_session_id(const char *id) {
  if (!id || !id[0])
    return false;
  for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
    if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
        (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.')
      continue;
    return false;
  }
  return true;
}

static int ensure_dir(const char *path, char *err, size_t err_cap) {
  if (mkdir(path, 0755) != 0 && errno != EEXIST) {
    snprintf(err, err_cap, "mkdir %s: %s", path, strerror(errno));
    return -1;
  }   
  return 0;
}

// 获取会话根目录 ~/.agent/sessions
static char *sessions_root(char *err, size_t err_cap) {
  char *agent_dir = xasprintf("%s/.agent", g_config.workdir);
  char *root = xasprintf("%s/sessions", agent_dir);
  if (ensure_dir(agent_dir, err, err_cap) != 0 ||
      ensure_dir(root, err, err_cap) != 0) {
    free(agent_dir);
    free(root);
    return NULL;
  }
  free(agent_dir);
  return root;
}

static char *make_session_id(void) {
  time_t now = time(NULL);
  struct tm tmv;
  localtime_r(&now, &tmv);

  char stamp[32];
  strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tmv);
  return xasprintf("%s-%ld", stamp, (long)getpid());
}

static char *read_all(const char *path, char *err, size_t err_cap) {
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
    return NULL;
  }
  if (fseek(fp, 0, SEEK_END) != 0) {
    snprintf(err, err_cap, "seek %s: %s", path, strerror(errno));
    fclose(fp);
    return NULL;
  }
  long n = ftell(fp);
  if (n < 0) {
    snprintf(err, err_cap, "tell %s: %s", path, strerror(errno));
    fclose(fp);
    return NULL;
  }
  rewind(fp);

  char *buf = xmalloc((size_t)n + 1);
  size_t got = fread(buf, 1, (size_t)n, fp);
  int read_error = ferror(fp);
  fclose(fp);
  if (read_error || got != (size_t)n) {
    snprintf(err, err_cap, "read %s: %s", path, strerror(errno));
    free(buf);
    return NULL;
  }
  buf[got] = '\0';
  return buf;
}

static void add_metrics(cJSON *root, const SessionMetrics *m) {
  cJSON *metrics = cJSON_AddObjectToObject(root, "metrics");
  cJSON_AddNumberToObject(metrics, "tasks_started", m->tasks_started);
  cJSON_AddNumberToObject(metrics, "tasks_succeeded", m->tasks_succeeded);
  cJSON_AddNumberToObject(metrics, "tasks_failed", m->tasks_failed);
  cJSON_AddNumberToObject(metrics, "llm_calls", m->llm_calls);
  cJSON_AddNumberToObject(metrics, "tool_rounds", m->tool_rounds);
  cJSON_AddNumberToObject(metrics, "tool_calls", m->tool_calls);
  cJSON_AddNumberToObject(metrics, "context_offloads", m->context_offloads);
  cJSON_AddNumberToObject(metrics, "context_summaries", m->context_summaries);
  cJSON_AddNumberToObject(metrics, "prompt_tokens",
                          (double)m->prompt_tokens);
  cJSON_AddNumberToObject(metrics, "completion_tokens",
                          (double)m->completion_tokens);
  cJSON_AddNumberToObject(metrics, "total_tokens", (double)m->total_tokens);
}

static void load_int(cJSON *obj, const char *key, int *out) {
  cJSON *item = cJSON_GetObjectItem(obj, key);
  if (item && cJSON_IsNumber(item))
    *out = item->valueint;
}

static void load_long(cJSON *obj, const char *key, long *out) {
  cJSON *item = cJSON_GetObjectItem(obj, key);
  if (item && cJSON_IsNumber(item))
    *out = (long)item->valuedouble;
}

static void load_metrics(Session *s, cJSON *root) {
  cJSON *m = cJSON_GetObjectItem(root, "metrics");
  if (!m || !cJSON_IsObject(m))
    return;

  load_int(m, "tasks_started", &s->metrics.tasks_started);
  load_int(m, "tasks_succeeded", &s->metrics.tasks_succeeded);
  load_int(m, "tasks_failed", &s->metrics.tasks_failed);
  load_int(m, "llm_calls", &s->metrics.llm_calls);
  load_int(m, "tool_rounds", &s->metrics.tool_rounds);
  load_int(m, "tool_calls", &s->metrics.tool_calls);
  load_int(m, "context_offloads", &s->metrics.context_offloads);
  load_int(m, "context_summaries", &s->metrics.context_summaries);
  load_long(m, "prompt_tokens", &s->metrics.prompt_tokens);
  load_long(m, "completion_tokens", &s->metrics.completion_tokens);
  load_long(m, "total_tokens", &s->metrics.total_tokens);
}

// events.jsonl 写入
static void write_event(Session *s, cJSON *event) {
  if (!s || !s->events || !event) {
    cJSON_Delete(event);
    return;
  }

  cJSON_AddNumberToObject(event, "ts", (double)time(NULL)); // 写入事件时间戳
  char *line = cJSON_PrintUnformatted(event);
  cJSON_Delete(event);
  if (!line)
    return;

  fprintf(s->events, "%s\n", line);
  fflush(s->events);
  free(line);
}

static void write_current(const char *root, const char *session_id) {
  char *path = xasprintf("%s/current.json", root);
  cJSON *obj = cJSON_CreateObject();
  cJSON_AddStringToObject(obj, "session_id", session_id);
  cJSON_AddStringToObject(obj, "workdir", g_config.workdir);
  char *json = cJSON_PrintUnformatted(obj);
  cJSON_Delete(obj);
  if (json) {
    FILE *fp = fopen(path, "wb");
    if (fp) {
      fputs(json, fp);
      fclose(fp);
    }
    free(json);
  }
  free(path);
}

static char *read_current_id(const char *root, char *err, size_t err_cap) {
  char *path = xasprintf("%s/current.json", root);
  char *body = read_all(path, err, err_cap);
  free(path);
  if (!body)
    return NULL;

  cJSON *obj = cJSON_Parse(body);
  free(body);
  if (!obj) {
    snprintf(err, err_cap, "failed to parse current session metadata");
    return NULL;
  }

  const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "session_id"));
  char *out = id ? xstrdup(id) : NULL;
  cJSON_Delete(obj);
  if (!out)
    snprintf(err, err_cap, "current session metadata has no session_id");
  return out;
}

// resume加载快照
static int load_snapshot(Session *s, Context *ctx, char *err, size_t err_cap) {
  char *path = xasprintf("%s/snapshot.json", s->dir);
  char *body = read_all(path, err, err_cap);
  free(path);
  if (!body)
    return -1;

  cJSON *root = cJSON_Parse(body);
  free(body);
  if (!root) {
    snprintf(err, err_cap, "failed to parse session snapshot");
    return -1;
  }

  const char *workdir =
      cJSON_GetStringValue(cJSON_GetObjectItem(root, "workdir"));
  if (!workdir || strcmp(workdir, g_config.workdir) != 0) { // 检查工作目录是否一致
    snprintf(err, err_cap,
             "session workspace mismatch: saved=%s current=%s",
             workdir ? workdir : "(missing)", g_config.workdir);
    cJSON_Delete(root);
    return -1;
  }

  cJSON *next = cJSON_GetObjectItem(root, "next_offload_id");
  if (next && cJSON_IsNumber(next))
    ctx_set_next_offload_id(ctx, next->valueint);

  cJSON *messages = cJSON_GetObjectItem(root, "messages");
  if (!messages || !cJSON_IsArray(messages)) {
    snprintf(err, err_cap, "session snapshot has no messages array");
    cJSON_Delete(root);
    return -1;
  }

  int count = cJSON_GetArraySize(messages);
  // 逐条恢复message到上下文
  for (int i = 0; i < count; i++) {
    cJSON *item = cJSON_GetArrayItem(messages, i);
    char *msg_json = NULL;
    if (cJSON_IsString(item))
      msg_json = xstrdup(item->valuestring);
    else
      msg_json = cJSON_PrintUnformatted(item);
    if (!msg_json) {
      snprintf(err, err_cap, "failed to serialize snapshot message");
      cJSON_Delete(root);
      return -1;
    }
    ctx_push(ctx, msg_json);
  }

  load_metrics(s, root); // 恢复会话指标统计
  cJSON_Delete(root);
  return 0;
}

// 打开或创建会话
Session *session_open(Context *ctx, char *err, size_t err_cap) {
  if (strcmp(g_config.session_mode, "off") == 0 ||
      strcmp(g_config.session_mode, "none") == 0)
    return NULL;

  char *root = sessions_root(err, err_cap); // 获取会话根目录
  if (!root)
    return NULL;

  char *id = NULL;
  bool resume = strcmp(g_config.session_mode, "resume") == 0; // 是否恢复上次会话
  if (resume) {
    id = g_config.session_id[0] ? xstrdup(g_config.session_id)
                                : read_current_id(root, err, err_cap);
  } else if (strcmp(g_config.session_mode, "new") == 0) { // 新会话
    id = g_config.session_id[0] ? xstrdup(g_config.session_id)
                                : make_session_id();
  } else {
    snprintf(err, err_cap, "invalid AGENT_SESSION_MODE=%s",
             g_config.session_mode);
    free(root);
    return NULL;
  }

  if (!id) {
    free(root);
    return NULL;
  }
  if (!valid_session_id(id)) {
    snprintf(err, err_cap, "invalid session id: %s", id);
    free(id);
    free(root);
    return NULL;
  }

  Session *s = calloc(1, sizeof(*s));
  if (!s) {
    free(id);
    free(root);
    return NULL;
  }
  s->id = id;
  snprintf(g_config.session_id, sizeof(g_config.session_id), "%s", s->id); // 会话ID写回全局配置 方便子代理使用
  s->dir = xasprintf("%s/%s", root, s->id);
  s->events_path = xasprintf("%s/events.jsonl", s->dir);

  if (ensure_dir(s->dir, err, err_cap) != 0) { // 创建会话目录
    free_session(s);
    free(root);
    return NULL;
  }

  if (resume && load_snapshot(s, ctx, err, err_cap) != 0) { // resume会话时加载快照
    free_session(s);
    free(root);
    return NULL;
  }

  // 配置events.jsonl
  s->events = fopen(s->events_path, "ab");
  if (!s->events) {
    snprintf(err, err_cap, "open %s: %s", s->events_path, strerror(errno));
    free_session(s);
    free(root);
    return NULL;
  }

  // 配置current.json
  write_current(root, s->id);
  g_current_session = s;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", resume ? "session_resume"
                                                : "session_start");
  cJSON_AddStringToObject(event, "session_id", s->id);
  cJSON_AddStringToObject(event, "workdir", g_config.workdir);
  cJSON_AddStringToObject(event, "model", g_config.model);
  write_event(s, event);

  session_save_snapshot(s, ctx);
  printf("[session] %s %s\n", resume ? "resumed" : "started", s->dir);
  free(root);
  return s;
}

// 保存会话快照到snapshot.json 包括会话元数据和消息历史
void session_save_snapshot(Session *s, const Context *ctx) {
  if (!s || !ctx)
    return;

  cJSON *root = cJSON_CreateObject();
  cJSON_AddNumberToObject(root, "version", 1);
  cJSON_AddStringToObject(root, "session_id", s->id);
  cJSON_AddStringToObject(root, "workdir", g_config.workdir);
  cJSON_AddStringToObject(root, "model", g_config.model);
  cJSON_AddNumberToObject(root, "context_window", g_config.context_window);
  cJSON_AddNumberToObject(root, "next_offload_id", ctx_next_offload_id(ctx));

  cJSON *messages = cJSON_AddArrayToObject(root, "messages");
  const MessageList *history = ctx_history(ctx);
  for (int i = 0; i < history->len; i++) {
    cJSON *msg = cJSON_Parse(history->items[i]);
    if (msg)
      cJSON_AddItemToArray(messages, msg);
    else
      cJSON_AddItemToArray(messages, cJSON_CreateString(history->items[i]));
  }
  add_metrics(root, &s->metrics);

  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    return;

  // 先写入临时文件 然后重命名覆盖 避免写入过程中数据损坏
  char *tmp_path = xasprintf("%s/snapshot.tmp", s->dir);
  char *path = xasprintf("%s/snapshot.json", s->dir);
  FILE *fp = fopen(tmp_path, "wb");
  if (fp) {
    fputs(json, fp);
    if (fclose(fp) == 0)
      rename(tmp_path, path);
  }
  free(path);
  free(tmp_path);
  free(json);
}

const char *session_get_id(const Session *s) { return s ? s->id : ""; }

const char *session_current_id(void) { return session_get_id(g_current_session); }

void session_close(Session *s, const Context *ctx, const char *status) {
  if (!s)
    return;

  if (s == g_current_session)
    g_current_session = NULL;

  if (s->events) {
    cJSON *event = cJSON_CreateObject();
    cJSON_AddStringToObject(event, "type", "session_end");
    cJSON_AddStringToObject(event, "status", status ? status : "normal");
    write_event(s, event);
  }
  session_save_snapshot(s, ctx);

  if (s->events)
    fclose(s->events);
  free(s->id);
  free(s->dir);
  free(s->events_path);
  free(s);
}

// 记录任务开始事件 包括任务索引和提示词
void session_log_task_start(Session *s, const char *prompt) {
  if (!s)
    return;
  s->metrics.tasks_started++;
  s->task_open = true;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", "task_start");
  cJSON_AddNumberToObject(event, "task_index", s->metrics.tasks_started);
  cJSON_AddStringToObject(event, "prompt", prompt ? prompt : "");
  write_event(s, event);
}

// 记录任务结束事件 包括是否成功和失败原因
void session_log_task_end(Session *s, bool ok, const char *reason) {
  if (!s || !s->task_open)
    return;
  if (ok)
    s->metrics.tasks_succeeded++;
  else
    s->metrics.tasks_failed++;
  s->task_open = false;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", "task_end");
  cJSON_AddBoolToObject(event, "ok", ok);
  cJSON_AddStringToObject(event, "reason", reason ? reason : "");
  write_event(s, event);
}

// 记录消息追加事件 包括消息内容和角色
void session_log_message(Session *s, const char *msg_json) {
  if (!s || !msg_json)
    return;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", "message_append");
  cJSON_AddNumberToObject(event, "chars", (double)strlen(msg_json));
  cJSON *msg = cJSON_Parse(msg_json);
  if (msg) {
    const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "role"));
    if (role)
      cJSON_AddStringToObject(event, "role", role);
    cJSON_AddItemToObject(event, "message", msg);
  } else {
    cJSON_AddStringToObject(event, "raw", msg_json);
  }
  write_event(s, event);
}

// 记录LLM调用事件 包括调用类型和使用的tokens数量
void session_log_llm_usage(Session *s, const char *kind,
                           const LLMResponse *response) {
  if (!response)
    return;

  // 进程级的LLM调用和token统计 用于子代理的usage报告和预算检查
  g_process_metrics.llm_calls++;
  g_process_metrics.prompt_tokens += response->prompt_tokens;
  g_process_metrics.completion_tokens += response->completion_tokens;
  g_process_metrics.total_tokens += response->total_tokens;

  if (!s)
    s = g_current_session;

  if (g_config.usage_path[0]) { // 当前是子代理 将usage写入tmp临时文件
    session_write_process_usage(g_config.usage_path,
                                g_config.subagent_depth > 0 ? "subagent"
                                                             : "agent",
                                false, "");
  } else if (g_config.subagent_depth == 0 && // 父代理
             (g_config.subagent_enabled ||
              strcmp(g_config.session_mode, "off") != 0)) {
    eval_usage_add_llm_response(session_get_id(s), kind ? kind : "main", // 父代理将usage加到token_usage_summary.json
                                response->prompt_tokens,
                                response->completion_tokens,
                                response->total_tokens);
  }

  if (!s)
    return;

  // 当前session自身指标统计
  s->metrics.llm_calls++;
  s->metrics.prompt_tokens += response->prompt_tokens;
  s->metrics.completion_tokens += response->completion_tokens;
  s->metrics.total_tokens += response->total_tokens;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", "llm_usage");
  cJSON_AddStringToObject(event, "kind", kind ? kind : "main");
  cJSON_AddStringToObject(event, "finish_reason",
                          response->finish_reason ? response->finish_reason
                                                  : "");
  cJSON_AddNumberToObject(event, "prompt_tokens", response->prompt_tokens);
  cJSON_AddNumberToObject(event, "completion_tokens",
                          response->completion_tokens);
  cJSON_AddNumberToObject(event, "total_tokens", response->total_tokens);
  write_event(s, event);
}

int session_process_llm_calls(void) { return g_process_metrics.llm_calls; }

long session_process_prompt_tokens(void) {
  return g_process_metrics.prompt_tokens;
}

long session_process_completion_tokens(void) {
  return g_process_metrics.completion_tokens;
}

long session_process_total_tokens(void) { return g_process_metrics.total_tokens; }

// 写入子代理usage报告至临时文件
void session_write_process_usage(const char *path, const char *role,
                                 bool budget_exceeded,
                                 const char *budget_reason) {
  if (!path || !path[0])
    return;

  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "role", role ? role : "agent");
  cJSON_AddStringToObject(root, "model", g_config.model);
  cJSON_AddStringToObject(root, "host", g_config.llm_host);
  cJSON_AddNumberToObject(root, "port", g_config.llm_port);
  cJSON_AddStringToObject(root, "path", g_config.llm_path);
  cJSON_AddNumberToObject(root, "llm_calls", g_process_metrics.llm_calls);
  cJSON_AddNumberToObject(root, "prompt_tokens",
                          (double)g_process_metrics.prompt_tokens);
  cJSON_AddNumberToObject(root, "completion_tokens",
                          (double)g_process_metrics.completion_tokens);
  cJSON_AddNumberToObject(root, "total_tokens",
                          (double)g_process_metrics.total_tokens);

  cJSON *budget = cJSON_AddObjectToObject(root, "budget");
  cJSON_AddNumberToObject(budget, "max_llm_calls",
                          g_config.agent_max_llm_calls);
  cJSON_AddNumberToObject(budget, "max_total_tokens",
                          g_config.agent_max_total_tokens);
  cJSON_AddNumberToObject(budget, "max_turns", g_config.agent_max_turns);
  cJSON_AddBoolToObject(root, "budget_exceeded", budget_exceeded);
  cJSON_AddStringToObject(root, "budget_reason",
                          budget_reason ? budget_reason : "");
  cJSON_AddNumberToObject(root, "ts", (double)time(NULL));

  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    return;

  FILE *fp = fopen(path, "wb");
  if (!fp) {
    fprintf(stderr, "usage_report: open %s: %s\n", path, strerror(errno));
    free(json);
    return;
  }
  fputs(json, fp);
  fputc('\n', fp);
  fclose(fp);
  free(json);
}

// 记录LLM调用错误事件 包括错误类型和信息
void session_log_llm_error(Session *s, const char *kind, int turn,
                           const char *error) {
  if (!s)
    s = g_current_session;
  if (!s)
    return;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", "llm_error");
  cJSON_AddStringToObject(event, "kind", kind ? kind : "main");
  cJSON_AddNumberToObject(event, "turn", turn);
  cJSON_AddStringToObject(event, "model", g_config.model);
  cJSON_AddStringToObject(event, "host", g_config.llm_host);
  cJSON_AddNumberToObject(event, "port", g_config.llm_port);
  cJSON_AddStringToObject(event, "path", g_config.llm_path);
  cJSON_AddStringToObject(event, "error", error ? error : "");
  write_event(s, event);
}

// 记录工具调用事件 包括调用的工具列表和参数
void session_log_tool_round(Session *s, LLMToolCall calls[], int count) {
  if (!s || count <= 0)
    return;

  s->metrics.tool_rounds++;
  s->metrics.tool_calls += count;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", "tool_round");
  cJSON_AddNumberToObject(event, "round_index", s->metrics.tool_rounds);
  cJSON_AddNumberToObject(event, "count", count);

  cJSON *arr = cJSON_AddArrayToObject(event, "calls");
  for (int i = 0; i < count; i++) {
    cJSON *call = cJSON_CreateObject();
    cJSON_AddStringToObject(call, "id", calls[i].id ? calls[i].id : "");
    cJSON_AddStringToObject(call, "name", calls[i].name ? calls[i].name : "");
    if (calls[i].args) {
      cJSON *args = cJSON_Duplicate(calls[i].args, 1);
      cJSON_AddItemToObject(call, "args", args ? args : cJSON_CreateObject());
    }
    cJSON_AddItemToArray(arr, call);
  }
  write_event(s, event);
}

// 记录上下文策略事件 包括使用的策略名称和前后token数量
void session_log_context_policy(const char *name, int before_tokens,
                                int after_tokens) {
  Session *s = g_current_session;
  if (!s)
    return;

  if (name && strcmp(name, "offload") == 0)
    s->metrics.context_offloads++;
  else if (name && strcmp(name, "summary") == 0)
    s->metrics.context_summaries++;

  cJSON *event = cJSON_CreateObject();
  cJSON_AddStringToObject(event, "type", "context_policy");
  cJSON_AddStringToObject(event, "name", name ? name : "");
  cJSON_AddNumberToObject(event, "before_tokens", before_tokens);
  cJSON_AddNumberToObject(event, "after_tokens", after_tokens);
  write_event(s, event);
}
