/*
 * bash tool — run a shell command in a forked child and return its output
 * as a ToolResult.
 *
 * The child side (pipe setup, fork, dup2, execl) is given below — you have
 * already written this pattern in Project 1. What the LLM actually needs is
 * the *other half*: after fork, the parent holds pipefd[0] and pid, and
 * must turn that into a ToolResult the agent can send back.
 */
#include "tools.h"
#include "tools/sandbox.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define BASH_TOOL_SCHEMA \
  "{\"type\":\"object\"," \
  "\"properties\":{\"command\":{\"type\":\"string\"," \
  "\"description\":\"The shell command to execute\"}}," \
  "\"required\":[\"command\"]}"

ToolResult bash_tool_exec(cJSON *args) {
  const char *cmd = cJSON_GetStringValue(cJSON_GetObjectItem(args, "command"));
  if (!cmd)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'command' argument")};

  // sandbox检查 拒绝危险命令
  char *rejection = sandbox_reject_unsafe_command(cmd);
  if (rejection)
    return (ToolResult){.ok = false, .output = rejection};

  int pipefd[2];
  if (pipe(pipefd) != 0)
    return (ToolResult){
        .ok = false,
        .output = xasprintf("pipe failed: %s", strerror(errno)),
    };

  pid_t pid = fork();
  if (pid < 0) {
    int e = errno;
    close(pipefd[0]);
    close(pipefd[1]);
    return (ToolResult){.ok = false,
                        .output = xasprintf("fork: %s", strerror(e))};
  }

  if (pid == 0) {
    close(pipefd[0]);
    /* dprintf + _exit avoid stdio-buffer double-flush after fork. */
    if (dup2(pipefd[1], STDOUT_FILENO) < 0 ||
        dup2(pipefd[1], STDERR_FILENO) < 0)
      _exit(127);
    close(pipefd[1]);
    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    dprintf(STDERR_FILENO, "exec failed: %s\n", strerror(errno));
    _exit(127);
  }

  close(pipefd[1]);

  /*
   * TODO(student, Part 1A):
   *
   * You are in the parent. The child is running `cmd` with its stdout and
   * stderr both wired to pipefd[1]; you hold pipefd[0] and pid.
   *
   * Produce a ToolResult describing what the child did. The LLM will read
   * whatever you put in .output verbatim on the next turn, so think about
   * what it would actually want to see — *including* when the command
   * failed. A non-zero exit or a fatal signal is information the LLM needs
   * to react to; see waitpid(2) and the WIFEXITED / WEXITSTATUS /
   * WIFSIGNALED / WTERMSIG macros in <sys/wait.h>.
   *
   * Remember to close pipefd[0] and reap the child before returning.
   */
  size_t cap = 4096;
  size_t len = 0;
  char *buf = xmalloc(cap);
  bool read_ok = true;
  char read_err[128] = {0};

  // 读取子进程
  for (;;) {
    if (len + 1 >= cap) {
      cap *= 2;
      buf = xrealloc(buf, cap);
    }

    ssize_t n = read(pipefd[0], buf + len, cap - len - 1);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      read_ok = false;
      snprintf(read_err, sizeof(read_err), "read failed: %s", strerror(errno));
      break;
    }
    if (n == 0)
      break;
    len += (size_t)n;
  }
  buf[len] = '\0';
  close(pipefd[0]);

  // 等待子进程
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR)
      continue;
    int e = errno;
    char *output = xasprintf("waitpid failed: %s\n%s", strerror(e), buf);
    free(buf);
    return (ToolResult){.ok = false, .output = output};
  }

  // 读取失败
  if (!read_ok) {
    char *output = len > 0 ? xasprintf("%s\n%s", read_err, buf)
                           : xstrdup(read_err);
    free(buf);
    return (ToolResult){.ok = false, .output = output};
  }

  // 正常退出
  if (WIFEXITED(status)) {
    int code = WEXITSTATUS(status);
    if (code == 0) {
      char *output = len > 0 ? xstrdup(buf) : xstrdup("(no output)");
      free(buf);
      return (ToolResult){.ok = true, .output = output};
    }

    char *output = len > 0 ? xasprintf("exit %d\n%s", code, buf)
                           : xasprintf("exit %d (no output)", code);
    free(buf);
    return (ToolResult){.ok = false, .output = output};
  }

  // 子进程被信号杀死
  if (WIFSIGNALED(status)) {
    int sig = WTERMSIG(status);
    char *output = len > 0 ? xasprintf("signal %d\n%s", sig, buf)
                           : xasprintf("signal %d (no output)", sig);
    free(buf);
    return (ToolResult){.ok = false, .output = output};
  }

  char *output = len > 0 ? xasprintf("command ended unexpectedly\n%s", buf)
                         : xstrdup("command ended unexpectedly");
  free(buf);
  return (ToolResult){.ok = false, .output = output};
}

ToolDef bash_def = {
    .name = "bash",
    .desc = "Run a shell command and return its combined stdout/stderr.",
    .param_schema = BASH_TOOL_SCHEMA,
    .exec = bash_tool_exec,
    .read_only = false,
};
