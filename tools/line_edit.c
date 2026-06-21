#include "tools/tools.h"

#include "tools/sandbox.h"
#include "util.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REPLACE_LINES_SCHEMA                                                   \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"path\":{\"type\":\"string\",\"description\":\"Relative path inside the workspace\"}," \
  "\"start_line\":{\"type\":\"integer\",\"description\":\"1-based first line to replace\"}," \
  "\"end_line\":{\"type\":\"integer\",\"description\":\"1-based last line to replace, inclusive\"}," \
  "\"expected_old\":{\"type\":\"string\",\"description\":\"Exact current text in the line range\"}," \
  "\"new_text\":{\"type\":\"string\",\"description\":\"Replacement text for the full line range\"}" \
  "},\"required\":[\"path\",\"start_line\",\"end_line\",\"expected_old\",\"new_text\"]}"

// 读取整个文件内容到内存 同时返回文件大小
static char *read_entire_file(FILE *fp, const char *path, size_t *size_out,
                              char **err_out) {
  // 先定位到文件尾部获取文件大小
  if (fseek(fp, 0, SEEK_END) != 0) {
    *err_out = xasprintf("replace_lines: %s: seek failed", path);
    return NULL;
  }

  long size = ftell(fp);
  if (size < 0) {
    *err_out = xasprintf("replace_lines: %s: tell failed", path);
    return NULL;
  }
  rewind(fp);

  char *buf = xmalloc((size_t)size + 1);
  size_t got = fread(buf, 1, (size_t)size, fp);
  if (got != (size_t)size) {
    int e = errno;
    free(buf);
    *err_out = xasprintf("replace_lines: %s: %s", path, strerror(e));
    return NULL;
  }
  buf[got] = '\0';
  *size_out = got;
  return buf;
}

// 找到指定1-based行号的起始位置
static const char *line_start(const char *content, size_t size, int target) {
  if (target == 1)
    return content;

  int line = 1;
  for (size_t i = 0; i < size; i++) {
    if (content[i] == '\n') {
      line++;
      if (line == target)
        return content + i + 1;
    }
  }
  return NULL;
}

// 返回一行的结束后位置 包含行尾换行符
static const char *line_end_exclusive(const char *start, const char *end) {
  const char *p = start;
  while (p < end && *p != '\n')
    p++;
  if (p < end)
    p++;
  return p;
}

// 解析并校验行号参数
static bool parse_line_arg(cJSON *args, const char *name, int *out,
                           char **err_out) {
  cJSON *item = cJSON_GetObjectItem(args, name);
  if (!cJSON_IsNumber(item) || item->valueint < 1) {
    *err_out = xasprintf("%s must be a positive line number", name);
    return false;
  }
  *out = item->valueint;
  return true;
}

// replace_lines工具 校验指定行范围的原内容后再替换
static ToolResult tool_replace_lines(cJSON *args) {
  const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(args, "path"));
  const char *expected_old =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "expected_old"));
  const char *new_text =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "new_text"));
  if (!path)
    return (ToolResult){.ok = false, .output = xstrdup("missing 'path' argument")};
  if (!expected_old)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'expected_old' argument")};
  if (!new_text)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'new_text' argument")};

  int start_line = 0;
  int end_line = 0;
  char *arg_err = NULL;
  if (!parse_line_arg(args, "start_line", &start_line, &arg_err) ||
      !parse_line_arg(args, "end_line", &end_line, &arg_err))
    return (ToolResult){.ok = false, .output = arg_err};
  if (end_line < start_line)
    return (ToolResult){.ok = false,
                        .output = xstrdup("end_line must be >= start_line")};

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
                        .output = xasprintf("replace_lines: %s: %s", path,
                                            strerror(e))};
  }

  // 读取原文件内容
  size_t content_size = 0;
  char *read_err = NULL;
  char *content = read_entire_file(fp, path, &content_size, &read_err);
  fclose(fp);
  if (!content) {
    free(resolved);
    return (ToolResult){.ok = false, .output = read_err};
  }
  // 拒绝二进制文件 避免按行替换破坏不可见字节
  if (memchr(content, '\0', content_size)) {
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xstrdup("replace_lines: binary file rejected")};
  }

  const char *file_end = content + content_size;
  const char *range_start = line_start(content, content_size, start_line);
  const char *end_start = line_start(content, content_size, end_line);
  if (!range_start || !end_start) {
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("replace_lines: line range %d-%d is outside %s",
                                            start_line, end_line, path)};
  }
  const char *range_end = line_end_exclusive(end_start, file_end);

  // 用expected_old校验当前文件内容 防止基于过期上下文误改
  size_t range_len = (size_t)(range_end - range_start);
  size_t expected_len = strlen(expected_old);
  if (expected_len != range_len ||
      memcmp(range_start, expected_old, range_len) != 0) {
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("replace_lines: expected_old mismatch in %s lines %d-%d",
                                            path, start_line, end_line)};
  }

  size_t before_len = (size_t)(range_start - content);
  size_t after_len = (size_t)(file_end - range_end);
  size_t new_len = strlen(new_text);
  bool range_had_newline = range_len > 0 && range_end[-1] == '\n';
  bool add_newline =
      range_had_newline && new_len > 0 && new_text[new_len - 1] != '\n';
  size_t out_len = before_len + new_len + (add_newline ? 1 : 0) + after_len;

  // 拼接替换后的完整文件内容 保留原行范围后的内容
  char *updated = xmalloc(out_len + 1);
  memcpy(updated, content, before_len);
  memcpy(updated + before_len, new_text, new_len);
  if (add_newline)
    updated[before_len + new_len] = '\n';
  memcpy(updated + before_len + new_len + (add_newline ? 1 : 0), range_end,
         after_len);
  updated[out_len] = '\0';

  // 覆盖写回原文件
  fp = fopen(resolved, "wb");
  if (!fp) {
    int e = errno;
    free(updated);
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("replace_lines: %s: %s", path,
                                            strerror(e))};
  }

  size_t written = fwrite(updated, 1, out_len, fp);
  if (written != out_len || fclose(fp) != 0) {
    int e = errno;
    free(updated);
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("replace_lines: %s: %s", path,
                                            strerror(e))};
  }

  free(updated);
  free(content);
  free(resolved);
  return (ToolResult){.ok = true,
                      .output = xasprintf("replaced %s lines %d-%d",
                                          path, start_line, end_line)};
}

ToolDef replace_lines_def = {
    .name = "replace_lines",
    .desc = "Replace a 1-based inclusive line range after verifying its exact current text.",
    .param_schema = REPLACE_LINES_SCHEMA,
    .exec = tool_replace_lines,
    .read_only = false,
};
