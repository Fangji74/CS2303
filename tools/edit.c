#include "tools/tools.h"

#include "tools/sandbox.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EDIT_FILE_SCHEMA                                                       \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"path\":{\"type\":\"string\",\"description\":\"Relative path inside the workspace\"}," \
  "\"old_text\":{\"type\":\"string\",\"description\":\"Exact substring to find\"}," \
  "\"new_text\":{\"type\":\"string\",\"description\":\"Replacement text\"}"  \
  "},\"required\":[\"path\",\"old_text\",\"new_text\"]}"

// 读取整个文件内容到内存
static char *read_entire_file(FILE *fp, const char *path, char **err_out) {
  // 先定位到文件尾部获取文件大小
  if (fseek(fp, 0, SEEK_END) != 0) {
    *err_out = xasprintf("edit_file: %s: seek failed", path);
    return NULL;
  }

  long size = ftell(fp);
  if (size < 0) {
    *err_out = xasprintf("edit_file: %s: tell failed", path);
    return NULL;
  }
  rewind(fp);

  char *buf = xmalloc((size_t)size + 1);
  size_t got = fread(buf, 1, (size_t)size, fp);
  if (got != (size_t)size) {
    int e = errno;
    free(buf);
    *err_out = xasprintf("edit_file: %s: %s", path, strerror(e));
    return NULL;
  }
  buf[got] = '\0';
  return buf;
}

// edit_file工具 将文件中第一次出现的old_text替换为new_text
static ToolResult tool_edit_file(cJSON *args) {
  const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(args, "path"));
  const char *old_text =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "old_text"));
  const char *new_text =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "new_text"));
  if (!path)
    return (ToolResult){.ok = false, .output = xstrdup("missing 'path' argument")};
  if (!old_text)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'old_text' argument")};
  if (!new_text)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'new_text' argument")};
  if (old_text[0] == '\0')
    return (ToolResult){.ok = false,
                        .output = xstrdup("old_text must not be empty")};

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
                        .output = xasprintf("edit_file: %s: %s", path, strerror(e))};
  }

  // 先读取原文件内容
  char *read_err = NULL;
  char *content = read_entire_file(fp, path, &read_err);
  fclose(fp);
  if (!content) {
    free(resolved);
    return (ToolResult){.ok = false, .output = read_err};
  }

  // 查找第一次精确匹配
  char *match = strstr(content, old_text);
  if (!match) {
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("edit_file: no match in %s", path)};
  }

  size_t before_len = (size_t)(match - content);
  size_t old_len = strlen(old_text);
  size_t new_len = strlen(new_text);
  size_t after_len = strlen(match + old_len);
  size_t out_len = before_len + new_len + after_len;

  // 拼接替换后的完整文件内容
  char *updated = xmalloc(out_len + 1);
  memcpy(updated, content, before_len);
  memcpy(updated + before_len, new_text, new_len);
  memcpy(updated + before_len + new_len, match + old_len, after_len + 1);

  // 覆盖写回原文件
  fp = fopen(resolved, "wb");
  if (!fp) {
    int e = errno;
    free(updated);
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("edit_file: %s: %s", path, strerror(e))};
  }

  size_t written = fwrite(updated, 1, out_len, fp);
  if (written != out_len || fclose(fp) != 0) {
    int e = errno;
    free(updated);
    free(content);
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("edit_file: %s: %s", path, strerror(e))};
  }

  free(updated);
  free(content);
  free(resolved);
  return (ToolResult){.ok = true,
                      .output = xasprintf("updated %s", path)};
}

ToolDef edit_file_def = {
    .name = "edit_file",
    .desc = "Replace the first exact occurrence of text in a workspace-relative file.",
    .param_schema = EDIT_FILE_SCHEMA,
    .exec = tool_edit_file,
    .read_only = false,
};
