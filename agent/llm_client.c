/*
 * llm_client.c — HTTP+JSON glue between the Agent and the LLM service.
 *
 * Your job: implement llm_chat. Everything else in this file is yours to
 * design. You will certainly want helpers (request construction, response
 * parsing, …); whether and how you decompose them is a decision for you.
 */
#include "llm_client.h"

#include "config.h"
#include "http.h"
#include "tools/tools.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LLM_TIMEOUT_SEC 120 // 超时时间
#define LLM_MAX_ATTEMPTS 3 // 最大重试次数
#define LLM_RETRY_BASE_MS 250 // 重试的基础延迟（毫秒）

void llm_response_free(LLMResponse *r) {
  if (!r)
    return;

  free(r->content);
  free(r->raw_message);
  free(r->finish_reason);
  for (int i = 0; i < r->n_tool_calls; i++) {
    free(r->tool_calls[i].id);
    free(r->tool_calls[i].name);
    cJSON_Delete(r->tool_calls[i].args);
  }
  free(r->tool_calls);
  memset(r, 0, sizeof(*r));
}

// 判断HTTP状态码是否需要重试 - 408 Request Timeout, 429 Too Many Requests, 5xx Server Errors
static bool retryable_http_status(int status) {
  return status == 408 || status == 429 || (status >= 500 && status <= 599);
}

// 根据尝试次数睡眠指数退避的时间
static void sleep_before_retry(int attempt) {
  int delay_ms = LLM_RETRY_BASE_MS;
  for (int i = 1; i < attempt; i++)
    delay_ms *= 2;
  struct timespec ts = {
      .tv_sec = delay_ms / 1000,
      .tv_nsec = (long)(delay_ms % 1000) * 1000000L,
  };
  nanosleep(&ts, NULL);
}

// 获取单调递增的当前时间（毫秒）
static long long monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

// 根据给定的毫秒数睡眠
static void sleep_ms(long long delay_ms) {
  if (delay_ms <= 0)
    return;
  struct timespec ts = {
      .tv_sec = (time_t)(delay_ms / 1000),
      .tv_nsec = (long)(delay_ms % 1000) * 1000000L,
  };
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
    ;
}

// 使用文件锁来实现进程间api请求速率限制，避免子代理频发限速
// 阻塞获取锁
static int lock_fd_wait(int fd, char *err, size_t err_cap) {
  // 锁结构
  struct flock lock = {
      .l_type = F_WRLCK, // 写锁 独占
      .l_whence = SEEK_SET, // 文件头开始
      .l_start = 0, // 偏移0
      .l_len = 0, // 锁定整个文件
  };
  // 阻塞获取锁
  while (fcntl(fd, F_SETLKW, &lock) != 0) {
    if (errno == EINTR)
      continue;
    snprintf(err, err_cap, "llm rate limiter lock: %s", strerror(errno));
    return -1;
  }
  return 0;
}

// 释放锁
static void unlock_fd(int fd) {
  struct flock lock = {
      .l_type = F_UNLCK, // 解锁
      .l_whence = SEEK_SET,
      .l_start = 0,
      .l_len = 0,
  };
  fcntl(fd, F_SETLK, &lock);
}

// 限速
static int llm_rate_limit_wait(char *err, size_t err_cap) {
  // 为0时不限速直接放行
  int interval_ms = g_config.llm_min_interval_ms;
  if (interval_ms <= 0)
    return 0;

  // 锁文件
  char *agent_dir = xasprintf("%s/.agent", g_config.workdir);
  if (mkdir(agent_dir, 0700) != 0 && errno != EEXIST) {
    snprintf(err, err_cap, "llm rate limiter mkdir %s: %s", agent_dir,
             strerror(errno));
    free(agent_dir);
    return -1;
  }

  char *path = xasprintf("%s/llm_rate.lock", agent_dir);
  free(agent_dir);
  int fd = open(path, O_CREAT | O_RDWR, 0600); // 不存在则创建 只有当前用户可读写
  if (fd < 0) {
    snprintf(err, err_cap, "llm rate limiter open %s: %s", path,
             strerror(errno));
    free(path);
    return -1;
  }
  free(path);

  // 未拿到锁
  if (lock_fd_wait(fd, err, err_cap) != 0) {
    close(fd);
    return -1;
  }

  // 拿到锁读取上次调用时间
  char buf[64] = {0};
  ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
  long long last_ms = 0;
  if (n > 0)
    last_ms = strtoll(buf, NULL, 10);

  long long now = monotonic_ms();
  long long next_allowed = last_ms + interval_ms;

  // 未到时间间隔
  if (last_ms > 0 && next_allowed > now &&
      next_allowed - now <= interval_ms) {
    sleep_ms(next_allowed - now);
    now = monotonic_ms();
  }

  // 写入当前时间戳
  char out[64];
  int out_len = snprintf(out, sizeof(out), "%lld\n", now);
  if (ftruncate(fd, 0) != 0 || pwrite(fd, out, (size_t)out_len, 0) != out_len) {
    snprintf(err, err_cap, "llm rate limiter write: %s", strerror(errno));
    unlock_fd(fd);
    close(fd);
    return -1;
  }

  // 释放锁
  unlock_fd(fd);
  close(fd);
  return 0;
}

// 原来的llm_chat重构为llm_chat_once 负责单次请求响应
static int llm_chat_once(const char *body, LLMResponse *out, char *err,
                         size_t err_cap, bool *retryable) {
  memset(out, 0, sizeof(*out));
  *retryable = false;

  int sock = tcp_connect(g_config.llm_host, g_config.llm_port, err, err_cap);
  if (sock < 0) {
    *retryable = true;
    return -1;
  }

  // HTTP header
  char request_header[4096];
  int header_len = snprintf(request_header, sizeof(request_header),
    "POST %s HTTP/1.1\r\n"
    "Host: %s:%d\r\n"
    "Authorization: Bearer %s\r\n"
    "Content-Type: application/json\r\n"
    "Content-Length: %zu\r\n"
    "Connection: close\r\n"
    "\r\n",
    g_config.llm_path[0] ? g_config.llm_path : "/api/v1/chat/completions",
    g_config.llm_host, g_config.llm_port, g_config.api_key, strlen(body)); // g_config可以改api等参数

  // header超长
  if (header_len >= (int)sizeof(request_header)) {
    close(sock);
    snprintf(err, err_cap, "Request header too large");
    return -1;
  }

  // 发送HTTP header
  if (send_all(sock, request_header, header_len) < 0) {
    close(sock);
    *retryable = true;
    snprintf(err, err_cap, "Failed to send request header");
    return -1;
  }

  // 发送请求体
  if (send_all(sock, body, strlen(body)) < 0) {
    close(sock);
    *retryable = true;
    snprintf(err, err_cap, "Failed to send request body");
    return -1;
  }

  char *response = NULL;
  size_t response_len = 0;
  int recv_rc =
      recv_all(sock, LLM_TIMEOUT_SEC, &response, &response_len, err, err_cap);
  close(sock);

  // recv_all失败需要重试
  if (recv_rc < 0) {
    *retryable = true;
    return -1;
  }
  (void)response_len;

  int status = 0;
  const char *response_body = NULL;

  // 解析响应失败
  if (http_parse_response(response, &status, &response_body) < 0) {
    free(response);
    snprintf(err, err_cap, "Failed to parse HTTP response");
    return -1;
  }

  // 非200状态码 可能重试
  if (status != 200) {
    char *body_copy =
        response_body ? xstrdup(response_body) : xstrdup("(no body)");
    free(response);
    *retryable = retryable_http_status(status);
    snprintf(err, err_cap, "HTTP %d: %s", status, body_copy);
    free(body_copy);
    return -1;
  }

  cJSON *resp_json = cJSON_Parse(response_body);
  free(response);

  if (!resp_json) {
    snprintf(err, err_cap, "Failed to parse JSON response");
    return -1;
  }

  // 提取choices数组
  cJSON *choices = cJSON_GetObjectItem(resp_json, "choices");
  if (!choices || !cJSON_IsArray(choices) || cJSON_GetArraySize(choices) == 0) {
    cJSON_Delete(resp_json);
    snprintf(err, err_cap, "No choices in response");
    return -1;
  }

  // 第一条choice提取message
  cJSON *first_choice = cJSON_GetArrayItem(choices, 0);
  cJSON *message = cJSON_GetObjectItem(first_choice, "message");
  if (!message) {
    cJSON_Delete(resp_json);
    snprintf(err, err_cap, "No message in choice");
    return -1;
  }

  // 考虑到deepseek官方api的finish_reason位于choice层 留作兼容
  // 学校的api类似的放在provider_specific_fields下的stop_reason 暂不考虑 一般为空
  cJSON *finish_reason = cJSON_GetObjectItem(first_choice, "finish_reason");
  if (finish_reason && cJSON_IsString(finish_reason))
    out->finish_reason = xstrdup(finish_reason->valuestring);
  else
    out->finish_reason = xstrdup("");

  // 提取具体回复
  cJSON *content_json = cJSON_GetObjectItem(message, "content");
  if (content_json && cJSON_IsString(content_json)) {
    out->content = xstrdup(content_json->valuestring);
  } else {
    out->content = xstrdup("");
  }
  // raw_message一并提取
  char *raw_msg = cJSON_PrintUnformatted(message);
  if (raw_msg) {
    out->raw_message = xstrdup(raw_msg);
    free(raw_msg);
  } else {
    out->raw_message = xstrdup("");
  }
  // 工具调用
  cJSON *tool_calls = cJSON_GetObjectItem(message, "tool_calls");
  out->n_tool_calls = 0;

  // 存在工具调用
  if (tool_calls && cJSON_IsArray(tool_calls)) {
    int num_calls = cJSON_GetArraySize(tool_calls);
    // 限制最大调用数 默认32
    if (num_calls > MAX_TOOL_CALLS)
      num_calls = MAX_TOOL_CALLS;
    if (num_calls > 0)
      out->tool_calls = xmalloc((size_t)num_calls * sizeof(*out->tool_calls));

    // 将每个工具调用转成结构体数组
    for (int i = 0; i < num_calls; i++) {
      cJSON *tc = cJSON_GetArrayItem(tool_calls, i);
      if (!tc)
        continue;

      cJSON *id_json = cJSON_GetObjectItem(tc, "id");
      cJSON *function = cJSON_GetObjectItem(tc, "function");

      if (!id_json || !cJSON_IsString(id_json) || !function) {
        continue;
      }

      cJSON *name_json = cJSON_GetObjectItem(function, "name");
      cJSON *args_json = cJSON_GetObjectItem(function, "arguments");

      if (!name_json || !cJSON_IsString(name_json)) {
        continue;
      }

      int idx = out->n_tool_calls;
      out->tool_calls[idx] = (LLMToolCall){0};
      out->tool_calls[idx].id = xstrdup(id_json->valuestring);
      out->tool_calls[idx].name = xstrdup(name_json->valuestring);

      if (args_json && cJSON_IsString(args_json)) {
        const char *args_str = args_json->valuestring;
        if (args_str && args_str[0] != '\0') {
          out->tool_calls[idx].args = cJSON_Parse(args_str);
        }
      }

      if (!out->tool_calls[idx].args) {
        out->tool_calls[idx].args = cJSON_CreateObject();
      }

      out->n_tool_calls++;
    }
  }

  // 提取usage信息
  cJSON *usage = cJSON_GetObjectItem(resp_json, "usage");
  if (usage && cJSON_IsObject(usage)) {
    cJSON *prompt_tokens = cJSON_GetObjectItem(usage, "prompt_tokens");
    cJSON *completion_tokens =
        cJSON_GetObjectItem(usage, "completion_tokens");
    cJSON *total_tokens = cJSON_GetObjectItem(usage, "total_tokens");
    if (prompt_tokens && cJSON_IsNumber(prompt_tokens))
      out->prompt_tokens = prompt_tokens->valueint;
    if (completion_tokens && cJSON_IsNumber(completion_tokens))
      out->completion_tokens = completion_tokens->valueint;
    if (total_tokens && cJSON_IsNumber(total_tokens))
      out->total_tokens = total_tokens->valueint;
  }

  cJSON_Delete(resp_json);
  return 0;
}

int llm_chat(const MessageList *messages, const char *system_prompt,
             const char *model, LLMResponse *out, char *err, size_t err_cap) {
  /*
   * TODO(student, Part 1A):
   *
   * 1. Build the request body. It is a JSON object with fields
   *    `model`, `messages` (system prompt prepended to the given list),
   *    `tools` (one entry for each ToolDef in the registry), and
   *    `max_tokens` (g_config.max_tokens). Use cJSON (see libs/cJSON.h);
   *    hand-splicing strings will not scale.
   *
   * 2. Open a TCP connection (see http.h) and send a POST to
   *    /api/v1/chat/completions with Authorization: Bearer <api_key>.
   *
   * 3. Read the full response with recv_all, parse it with
   *    http_parse_response, and reject any non-200 status.
   *
   * 4. Parse the JSON body. The assistant message lives at
   *    choices[0].message. Extract `content` (may be missing or empty)
   *    and every entry of `tool_calls` (each has `id`, `function.name`,
   *    `function.arguments`). `arguments` arrives as a JSON *string* on
   *    the wire — cJSON_Parse it back into an object. If the string is
   *    empty, treat it as an empty object.
   *
   * 5. Also keep a serialized copy of the whole assistant message
   *    (cJSON_PrintUnformatted is convenient) in out->raw_message — the
   *    agent will push it into history verbatim so the LLM sees its own
   *    previous reply on the next call.
   *
   * Everything you malloc / cJSON_Parse here has to be freed somewhere.
   * Decide where. `make asan` will tell you if you got it wrong.
   */
  memset(out, 0, sizeof(*out));

  // 构建请求体json
  cJSON *root = cJSON_CreateObject();
  if (!root) {
    snprintf(err, err_cap, "Failed to create JSON root");
    return -1;
  }
  
  // 添加model字段
  cJSON_AddStringToObject(root, "model", model ? model : "");
  
  // 添加max_tokens字段
  cJSON_AddNumberToObject(root, "max_tokens", g_config.max_tokens);

  if (strcmp(g_config.llm_thinking, "enabled") == 0 ||
      strcmp(g_config.llm_thinking, "disabled") == 0) {
    cJSON *thinking = cJSON_CreateObject();
    if (!thinking) {
      cJSON_Delete(root);
      snprintf(err, err_cap, "Failed to create thinking object");
      return -1;
    }
    cJSON_AddStringToObject(thinking, "type", g_config.llm_thinking);
    cJSON_AddItemToObject(root, "thinking", thinking);
  }
  
  // 构建messages数组
  cJSON *messages_array = cJSON_AddArrayToObject(root, "messages");
  if (!messages_array) {
    cJSON_Delete(root);
    snprintf(err, err_cap, "Failed to create messages array");
    return -1;
  }
  
  // 添加系统提示作为第一条消息
  cJSON *system_msg = cJSON_CreateObject();
  if (!system_msg) {
    cJSON_Delete(root);
    snprintf(err, err_cap, "Failed to create system message");
    return -1;
  }
  cJSON_AddStringToObject(system_msg, "role", "system");
  cJSON_AddStringToObject(system_msg, "content",
                          system_prompt ? system_prompt : "");
  cJSON_AddItemToArray(messages_array, system_msg);
  
  // 添加历史消息
  for (int i = 0; messages && i < messages->len; i++) {
    cJSON *msg = cJSON_Parse(messages->items[i]);
    if (msg) {
      cJSON_AddItemToArray(messages_array, msg);
    } else {
      // 如果解析失败，记录错误但继续
      fprintf(stderr, "Warning: Failed to parse message %d\n", i);
    }
  }
  
  // 构建tools数组
  cJSON *tools_array = cJSON_AddArrayToObject(root, "tools");
  if (!tools_array) {
    cJSON_Delete(root);
    snprintf(err, err_cap, "Failed to create tools array");
    return -1;
  }

  // 构建tools参数
  int tool_count = 0;
  ToolDef *const *defs = tool_list(&tool_count);
  for (int i = 0; i < tool_count; i++) {
    ToolDef *def = defs[i];
    cJSON *tool_obj = cJSON_CreateObject();
    cJSON *func_obj = cJSON_CreateObject();
    cJSON *schema = def ? cJSON_Parse(def->param_schema) : NULL;
    if (!tool_obj || !func_obj || !schema) {
      cJSON_Delete(tool_obj);
      cJSON_Delete(func_obj);
      cJSON_Delete(schema);
      cJSON_Delete(root);
      snprintf(err, err_cap, "Failed to build tool schema");
      return -1;
    }

    cJSON_AddStringToObject(tool_obj, "type", "function");
    cJSON_AddStringToObject(func_obj, "name", def->name);
    cJSON_AddStringToObject(func_obj, "description", def->desc);
    cJSON_AddItemToObject(func_obj, "parameters", schema);
    cJSON_AddItemToObject(tool_obj, "function", func_obj);
    cJSON_AddItemToArray(tools_array, tool_obj);
  }
  
  // 序列化请求体为字符串
  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  
  if (!body) {
    snprintf(err, err_cap, "Failed to serialize request body");
    return -1;
  }
  
  // 增加重试机制的请求
  char last_err[512] = {0};
  int attempts_used = 0;
  for (int attempt = 1; attempt <= LLM_MAX_ATTEMPTS; attempt++) {
    attempts_used = attempt;
    LLMResponse attempt_response = {0};
    bool retryable = false;
    char attempt_err[512] = {0};

    if (llm_rate_limit_wait(attempt_err, sizeof(attempt_err)) != 0) {
      snprintf(last_err, sizeof(last_err), "%s", attempt_err);
      break;
    }

    if (llm_chat_once(body, &attempt_response, attempt_err,
                      sizeof(attempt_err), &retryable) == 0) {
      *out = attempt_response;
      free(body);
      snprintf(err, err_cap, "Success");
      return 0;
    }

    llm_response_free(&attempt_response);
    snprintf(last_err, sizeof(last_err), "%s", attempt_err);
    if (!retryable || attempt == LLM_MAX_ATTEMPTS)
      break;
    sleep_before_retry(attempt);
  }

  free(body);
  if (attempts_used > 1)
    snprintf(err, err_cap, "llm request failed after %d attempts: %s",
             attempts_used, last_err);
  else
    snprintf(err, err_cap, "%s", last_err);
  return -1;
}
