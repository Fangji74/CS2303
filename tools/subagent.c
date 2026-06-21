#include "tools/tools.h"

#include "config.h"
#include "tools/eval_usage.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SUBAGENT_SCHEMA                                                        \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"task\":{\"type\":\"string\",\"description\":\"Bounded investigation task for an isolated child agent\"}," \
  "\"focus_paths\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Optional workspace-relative paths the child should focus on\"}," \
  "\"allow_write\":{\"type\":\"boolean\",\"description\":\"Allow the child to use write-capable tools; default false\"}," \
  "\"max_seconds\":{\"type\":\"integer\",\"description\":\"Wall-clock timeout for the child agent; default 120\"}," \
  "\"max_llm_calls\":{\"type\":\"integer\",\"description\":\"Maximum child LLM calls; default 6\"}," \
  "\"max_total_tokens\":{\"type\":\"integer\",\"description\":\"Maximum child LLM total tokens; default 20000\"}," \
  "\"max_turns\":{\"type\":\"integer\",\"description\":\"Maximum child agent turns; default 8\"}" \
  "},\"required\":[\"task\"]}"

#define DEFAULT_TIMEOUT_SEC 120
#define MAX_TIMEOUT_SEC 600
#define DEFAULT_SUBAGENT_MAX_LLM_CALLS 6
#define DEFAULT_SUBAGENT_MAX_TOTAL_TOKENS 20000
#define DEFAULT_SUBAGENT_MAX_TURNS 8
#define MAX_SUBAGENT_MAX_LLM_CALLS 50
#define MAX_SUBAGENT_MAX_TOTAL_TOKENS 200000
#define MAX_SUBAGENT_MAX_TURNS 20

// 将focus_paths数组转成子代理prompt中的列表文本
static char *focus_paths_text(cJSON *args) {
  cJSON *paths = cJSON_GetObjectItem(args, "focus_paths");
  if (!paths || !cJSON_IsArray(paths) || cJSON_GetArraySize(paths) == 0)
    return xstrdup("(none)");

  char *out = xstrdup("");
  int n = cJSON_GetArraySize(paths);
  for (int i = 0; i < n; i++) {
    cJSON *item = cJSON_GetArrayItem(paths, i);
    const char *path = cJSON_GetStringValue(item);
    if (!path)
      continue;
    char *next = xasprintf("%s- %s\n", out, path);
    free(out);
    out = next;
  }
  return out;
}

// 构造发送给子代理的一行任务说明
static char *build_child_prompt(const char *task, const char *focus_paths,
                                bool allow_write, int max_llm_calls,
                                int max_total_tokens, int max_turns) {
  return xasprintf(
      "You are a subagent working inside the same workspace as the parent "
      "agent. Complete only this bounded task, using tools as needed. Keep "
      "your intermediate work out of the final answer.\n\n"
      "Task:\n%s\n\n"
      "Focus paths:\n%s\n\n"
      "Write permission: %s\n\n"
      "Budgets:\n"
      "- LLM calls: %d\n"
      "- Total LLM tokens: %d\n"
      "- Agent turns: %d\n\n"
      "Return a compact structured final answer with these sections: Status, "
      "Summary, Evidence, Files read or changed, and Recommended next steps.",
      task, focus_paths, allow_write ? "allowed" : "read-only investigation",
	      max_llm_calls, max_total_tokens, max_turns);
}

// 将缓冲区完整写入fd 处理中断重试
static int write_all_fd(int fd, const char *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    off += (size_t)n;
  }
  return 0;
}

// 将多行prompt压成一行 方便喂给子代理的REPL
static char *one_line_prompt(const char *prompt) {
  char *out = xstrdup(prompt ? prompt : "");
  for (char *p = out; *p; p++) {
    if (*p == '\n' || *p == '\r')
      *p = ' ';
  }
  return out;
}

// 创建子代理临时usage报告路径
static char *make_usage_path(void) {
  char *templ = xasprintf("/tmp/c-agent-subagent-usage-%ld-XXXXXX",
                          (long)getpid());
  int fd = mkstemp(templ);
  if (fd < 0) {
    free(templ);
    return NULL;
  }
  close(fd);
  return templ;
}

// 读取整个文件内容到内存
static char *read_all_file(const char *path) {
  if (!path || !path[0])
    return NULL;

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

// 在返回JSON中写入本次子代理预算
static void add_budget_object(cJSON *root, int max_llm_calls,
                              int max_total_tokens, int max_turns) {
  cJSON *budget = cJSON_AddObjectToObject(root, "budget");
  cJSON_AddNumberToObject(budget, "max_llm_calls", max_llm_calls);
  cJSON_AddNumberToObject(budget, "max_total_tokens", max_total_tokens);
  cJSON_AddNumberToObject(budget, "max_turns", max_turns);
}

// 追加子代理stdout/stderr到输出缓冲区 并限制最大工具输出
static int append_output(char **buf, size_t *len, size_t *cap, const char *data,
                         size_t n, bool *truncated) {
  if (*truncated)
    return 0;
  if (*len + n > MAX_TOOL_OUTPUT) {
    n = MAX_TOOL_OUTPUT - *len;
    *truncated = true;
  }
  if (*len + n + 1 > *cap) {
    while (*len + n + 1 > *cap)
      *cap *= 2;
    *buf = xrealloc(*buf, *cap);
  }
  memcpy(*buf + *len, data, n);
  *len += n;
  (*buf)[*len] = '\0';
  return 0;
}

// 构造spawn_subagent返回给父代理/模型的JSON结果
static char *json_result(bool ok, const char *task, int status,
                         bool timed_out, long elapsed_ms, const char *output,
                         cJSON *usage, int max_llm_calls,
                         int max_total_tokens, int max_turns) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "ok", ok);
  cJSON_AddStringToObject(root, "task", task ? task : "");
  cJSON_AddNumberToObject(root, "exit_status", status);
  cJSON_AddBoolToObject(root, "timed_out", timed_out);
  cJSON_AddNumberToObject(root, "elapsed_ms", (double)elapsed_ms);
  cJSON_AddStringToObject(root, "output", output ? output : "");
  add_budget_object(root, max_llm_calls, max_total_tokens, max_turns);
  if (usage) {
    cJSON *copy = cJSON_Duplicate(usage, 1);
    if (copy)
      cJSON_AddItemToObject(root, "usage", copy);
  } else {
    cJSON_AddStringToObject(root, "usage_error", "missing child usage report");
  }
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return json ? json : xstrdup("{\"ok\":false,\"output\":\"serialize failed\"}");
}

// 启动子代理进程 等待其完成并收集输出和usage
static ToolResult run_child_agent(const char *task, const char *prompt,
                                  bool allow_write, int timeout_sec,
                                  int max_llm_calls, int max_total_tokens,
                                  int max_turns) {
  const char *binary = g_config.agent_binary[0] ? g_config.agent_binary
                                                : "./build/c-agent";

  int in_pipe[2];
  int out_pipe[2];
  if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
    return (ToolResult){.ok = false,
                        .output = xasprintf("spawn_subagent: pipe: %s",
                                            strerror(errno))};
  }

  // 子代理通过该临时文件把进程级usage交给父代理
  char *usage_path = make_usage_path();

  pid_t pid = fork();
  if (pid < 0) {
    int e = errno;
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);
    if (usage_path) {
      unlink(usage_path);
      free(usage_path);
    }
    return (ToolResult){.ok = false,
                        .output = xasprintf("spawn_subagent: fork: %s",
                                            strerror(e))};
  }

  if (pid == 0) {
    // 子进程stdin接收父代理写入的任务 stdout/stderr回传给父代理
    dup2(in_pipe[0], STDIN_FILENO);
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(out_pipe[1], STDERR_FILENO);
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);

    char depth[16];
    snprintf(depth, sizeof(depth), "%d", g_config.subagent_depth + 1);
    char calls_buf[32];
    char tokens_buf[32];
    char turns_buf[32];
    snprintf(calls_buf, sizeof(calls_buf), "%d", max_llm_calls);
    snprintf(tokens_buf, sizeof(tokens_buf), "%d", max_total_tokens);
    snprintf(turns_buf, sizeof(turns_buf), "%d", max_turns);
    // 配置子代理环境 关闭递归子代理并设置独立预算
    setenv("AGENT_SUBAGENT_DEPTH", depth, 1);
    setenv("AGENT_SUBAGENT", "0", 1);
    setenv("AGENT_SESSION_MODE", "off", 1);
    setenv("AGENT_MEMORY", allow_write ? "1" : "0", 1);
    setenv("AGENT_READ_ONLY_TOOLS", allow_write ? "0" : "1", 1);
    setenv("AGENT_MAX_LLM_CALLS", calls_buf, 1);
    setenv("AGENT_MAX_TOTAL_TOKENS", tokens_buf, 1);
    setenv("AGENT_MAX_TURNS", turns_buf, 1);
    if (usage_path)
      setenv("AGENT_USAGE_PATH", usage_path, 1);
    setenv("TERM", "dumb", 1);

    execl(binary, binary, (char *)NULL);
    dprintf(STDERR_FILENO, "spawn_subagent: exec %s: %s\n", binary,
            strerror(errno));
    _exit(127);
  }

  // 父进程关闭不用的管道端
  close(in_pipe[0]);
  close(out_pipe[1]);

  // 给子代理REPL写入任务 再写q让子代理完成后退出
  char *single_prompt = one_line_prompt(prompt);
  char *stdin_body = xasprintf("%s\nq\n", single_prompt);
  int write_failed =
      write_all_fd(in_pipe[1], stdin_body, strlen(stdin_body)) != 0;
  free(single_prompt);
  free(stdin_body);
  close(in_pipe[1]);

  int flags = fcntl(out_pipe[0], F_GETFL, 0);
  if (flags >= 0)
    fcntl(out_pipe[0], F_SETFL, flags | O_NONBLOCK);

  // 轮询子代理输出和退出状态 同时检查超时
  size_t cap = 4096, len = 0;
  char *output = xmalloc(cap);
  output[0] = '\0';
  bool truncated = false;
  bool timed_out = false;
  bool child_done = false;
  int status = 0;
  time_t start = time(NULL);

  while (!child_done) {
    // 超时后先SIGTERM 再视情况SIGKILL
    if (time(NULL) - start > timeout_sec) {
      timed_out = true;
      kill(pid, SIGTERM);
      struct timespec grace = {.tv_sec = 0, .tv_nsec = 100000000L};
      nanosleep(&grace, NULL);
      if (waitpid(pid, &status, WNOHANG) == 0)
        kill(pid, SIGKILL);
    }

    // 非阻塞读取子代理stdout/stderr
    char tmp[2048];
    for (;;) {
      ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
      if (n > 0) {
        append_output(&output, &len, &cap, tmp, (size_t)n, &truncated);
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      break;
    }

    pid_t rc = waitpid(pid, &status, WNOHANG);
    if (rc == pid) {
      child_done = true;
      continue;
    }

    if (timed_out) {
      waitpid(pid, &status, 0);
      child_done = true;
      continue;
    }

    // 子代理尚未结束时 等待一小段时间避免忙等
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(out_pipe[0], &rfds);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};
    select(out_pipe[0] + 1, &rfds, NULL, NULL, &tv);
  }

  // 子进程结束后再读一次剩余输出
  char tmp[2048];
  for (;;) {
    ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
    if (n > 0) {
      append_output(&output, &len, &cap, tmp, (size_t)n, &truncated);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    break;
  }
  close(out_pipe[0]);

  if (write_failed) {
    char *next = xasprintf("spawn_subagent: failed to write child prompt\n%s",
                           output);
    free(output);
    output = next;
  }
  if (truncated) {
    char *next = xasprintf("%s\n[truncated]\n", output);
    free(output);
    output = next;
  }

  long elapsed_ms = (long)(time(NULL) - start) * 1000L;
  bool ok = !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
  int exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

  // 父代理读取子代理写出的临时usage报告
  cJSON *usage = NULL;
  if (usage_path) {
    char *usage_text = read_all_file(usage_path);
    if (usage_text && usage_text[0])
      usage = cJSON_Parse(usage_text);
    free(usage_text);
  }

  // 父代理统一写入evaluation summary 子代理本身不直接写summary
  eval_usage_add_subagent_result(g_config.session_id, ok, timed_out,
                                 elapsed_ms, usage);
  char *json = json_result(ok, task, exit_status, timed_out, elapsed_ms, output,
                           usage, max_llm_calls, max_total_tokens, max_turns);
  if (usage)
    cJSON_Delete(usage);
  if (usage_path) {
    unlink(usage_path);
    free(usage_path);
  }
  free(output);
  return (ToolResult){.ok = ok, .output = json};
}

// 读取正整数参数 并限制最大值
static int int_arg(cJSON *args, const char *name, int fallback, int max_value) {
  cJSON *item = cJSON_GetObjectItem(args, name);
  if (!item || !cJSON_IsNumber(item) || item->valueint <= 0)
    return fallback;
  if (item->valueint > max_value)
    return max_value;
  return item->valueint;
}

// spawn_subagent工具入口 解析参数并启动子代理
static ToolResult tool_spawn_subagent(cJSON *args) {
  const char *task = cJSON_GetStringValue(cJSON_GetObjectItem(args, "task"));
  if (!task || !task[0])
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'task' argument")};

  cJSON *allow = cJSON_GetObjectItem(args, "allow_write");
  bool allow_write = allow && cJSON_IsBool(allow) && cJSON_IsTrue(allow);

  // 解析墙钟时间预算（实际经过时间）
  int timeout_sec = DEFAULT_TIMEOUT_SEC;
  cJSON *timeout = cJSON_GetObjectItem(args, "max_seconds");
  if (timeout && cJSON_IsNumber(timeout) && timeout->valueint > 0)
    timeout_sec = timeout->valueint;
  if (timeout_sec > MAX_TIMEOUT_SEC)
    timeout_sec = MAX_TIMEOUT_SEC;

  // 解析子代理LLM调用/token/turn预算
  int max_llm_calls =
      int_arg(args, "max_llm_calls", DEFAULT_SUBAGENT_MAX_LLM_CALLS,
              MAX_SUBAGENT_MAX_LLM_CALLS);
  int max_total_tokens =
      int_arg(args, "max_total_tokens", DEFAULT_SUBAGENT_MAX_TOTAL_TOKENS,
              MAX_SUBAGENT_MAX_TOTAL_TOKENS);
  cJSON *max_tokens_alias = cJSON_GetObjectItem(args, "max_tokens");
  if (max_tokens_alias && cJSON_IsNumber(max_tokens_alias) &&
      max_tokens_alias->valueint > 0) {
    max_total_tokens = max_tokens_alias->valueint;
    if (max_total_tokens > MAX_SUBAGENT_MAX_TOTAL_TOKENS)
      max_total_tokens = MAX_SUBAGENT_MAX_TOTAL_TOKENS;
  }
  int max_turns = int_arg(args, "max_turns", DEFAULT_SUBAGENT_MAX_TURNS,
                          MAX_SUBAGENT_MAX_TURNS);

  char *focus = focus_paths_text(args);
  char *prompt = build_child_prompt(task, focus, allow_write, max_llm_calls,
                                    max_total_tokens, max_turns);
  free(focus);

  // 运行子代理并返回结构化结果
  ToolResult result =
      run_child_agent(task, prompt, allow_write, timeout_sec, max_llm_calls,
                      max_total_tokens, max_turns);
  free(prompt);
  return result;
}

ToolDef spawn_subagent_def = {
    .name = "spawn_subagent",
    .desc = "Run a bounded child agent with its own context and return a compact result.",
    .param_schema = SUBAGENT_SCHEMA,
    .exec = tool_spawn_subagent,
    .read_only = false,
};
