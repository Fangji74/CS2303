#include "tools/tools.h"

#include "tools/sandbox.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define READ_FILE_SCHEMA                                                       \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"path\":{\"type\":\"string\",\"description\":\"Relative path inside the workspace\"}," \
  "\"start_line\":{\"type\":\"integer\",\"description\":\"Optional 1-based first line to read; defaults to 1\"}," \
  "\"limit\":{\"type\":\"integer\",\"description\":\"Optional maximum number of lines to return\"}," \
  "\"show_line_numbers\":{\"type\":\"boolean\",\"description\":\"Prefix returned lines with 1-based line numbers\"}" \
  "},\"required\":[\"path\"]}"

// 追加字节到输出缓冲区 并限制最大工具输出
static void append_bytes(char *buf, size_t *len, const char *src, size_t n,
                         int *truncated) {
  if (*truncated)
    return;
  if (*len + n > MAX_TOOL_OUTPUT) {
    n = MAX_TOOL_OUTPUT - *len;
    *truncated = 1;
  }
  memcpy(buf + *len, src, n);
  *len += n;
}

// 追加单个字符
static void append_char(char *buf, size_t *len, int ch, int *truncated) {
  char c = (char)ch;
  append_bytes(buf, len, &c, 1, truncated);
}

// 添加行号前缀
static void append_line_prefix(char *buf, size_t *len, int line_no,
                               int *truncated) {
  char prefix[32];
  int n = snprintf(prefix, sizeof(prefix), "%d\t", line_no);
  if (n > 0)
    append_bytes(buf, len, prefix, (size_t)n, truncated);
}

// read_file工具 读取workspace内文件 可选按行范围和行号输出
static ToolResult tool_read_file(cJSON *args) {
  const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(args, "path"));
  if (!path)
    return (ToolResult){.ok = false, .output = xstrdup("missing 'path' argument")};

  int line_limit = -1;
  cJSON *limit = cJSON_GetObjectItem(args, "limit");
  if (limit && cJSON_IsNumber(limit))
    line_limit = limit->valueint;
  int start_line = 1;
  cJSON *start = cJSON_GetObjectItem(args, "start_line");
  if (start && cJSON_IsNumber(start) && start->valueint > 1)
    start_line = start->valueint;
  int show_line_numbers =
      cJSON_IsTrue(cJSON_GetObjectItem(args, "show_line_numbers"));

  // 路径sandbox
  char *resolved = resolve_workspace_path(path);
  if (!resolved) {
    return (ToolResult){
        .ok = false,
        .output = xasprintf("path rejected: %s is outside the workspace or invalid", path),
    };
  }

  FILE *fp = fopen(resolved, "rb");
  if (!fp) {
    int e = errno;
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("read_file: %s: %s", path, strerror(e))};
  }

  char *buf = xmalloc((size_t)MAX_TOOL_OUTPUT + 1);
  size_t len = 0;
  int lines = 0;
  int truncated = 0;

  // 需要跳过前面行或显示行号时 逐字符维护当前行号
  if (start_line > 1 || show_line_numbers) {
    int current_line = 1;
    int emitted_lines = 0;
    int at_line_start = 1;

    for (;;) {
      int ch = fgetc(fp);
      if (ch == EOF) {
        if (ferror(fp))
          truncated = -1;
        break;
      }

      // 当前字符处在请求范围内时才写入输出
      int in_range =
          current_line >= start_line &&
          (line_limit < 0 || emitted_lines < line_limit);
      if (in_range) {
        if (show_line_numbers && at_line_start)
          append_line_prefix(buf, &len, current_line, &truncated);
        append_char(buf, &len, ch, &truncated);
        if (truncated)
          break;
      }

      // 换行时更新当前行号和已输出行数
      if (ch == '\n') {
        if (current_line >= start_line) {
          emitted_lines++;
          if (line_limit >= 0 && emitted_lines >= line_limit) {
            truncated = 1;
            break;
          }
        }
        current_line++;
        at_line_start = 1;
      } else {
        at_line_start = 0;
      }
    }
    buf[len] = '\0';

    int e = errno;
    fclose(fp);
    free(resolved);

    if (truncated == -1) {
      free(buf);
      return (ToolResult){.ok = false,
                          .output = xasprintf("read_file: %s: %s", path,
                                              strerror(e))};
    }

    if (len == 0) {
      free(buf);
      return (ToolResult){.ok = true, .output = xstrdup("")};
    }

    if (truncated && len + 16 < MAX_TOOL_OUTPUT) {
      const char *suffix = "\n[truncated]\n";
      size_t suffix_len = strlen(suffix);
      memcpy(buf + len, suffix, suffix_len + 1);
    }

    return (ToolResult){.ok = true, .output = buf};
  }

  // 普通读取路径 从文件开头读取并按字节/行数限制截断
  for (;;) {
    int ch = fgetc(fp);
    if (ch == EOF) {
      if (ferror(fp))
        truncated = -1;
      break;
    }

    if (len >= MAX_TOOL_OUTPUT) {
      truncated = 1;
      break;
    }

    buf[len++] = (char)ch;
    // limit按行数限制 只有遇到换行才计入一行
    if (ch == '\n') {
      lines++;
      if (line_limit >= 0 && lines >= line_limit) {
        truncated = 1;
        break;
      }
    }
  }
  buf[len] = '\0';

  int e = errno;
  fclose(fp);
  free(resolved);

  if (truncated == -1) {
    free(buf);
    return (ToolResult){.ok = false,
                        .output = xasprintf("read_file: %s: %s", path, strerror(e))};
  }

  if (len == 0) {
    free(buf);
    return (ToolResult){.ok = true, .output = xstrdup("")};
  }

  // 被截断时给模型明确提示
  if (truncated && len + 16 < MAX_TOOL_OUTPUT) {
    const char *suffix = "\n[truncated]\n";
    size_t suffix_len = strlen(suffix);
    memcpy(buf + len, suffix, suffix_len + 1);
  }

  return (ToolResult){.ok = true, .output = buf};
}

ToolDef read_file_def = {
    .name = "read_file",
    .desc = "Read a workspace-relative file and return its contents.",
    .param_schema = READ_FILE_SCHEMA,
    .exec = tool_read_file,
    .read_only = true,
};
