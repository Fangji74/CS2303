#include "tools/tools.h"

#include "config.h"
#include "tools/sandbox.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define DEFAULT_LIMIT 200
#define MAX_LIMIT 1000
#define MAX_FILE_SCAN_BYTES 1048576
#define MAX_LINE_BYTES 4096

#define LIST_DIR_SCHEMA                                                        \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"path\":{\"type\":\"string\",\"description\":\"Relative directory path inside the workspace; defaults to .\"}," \
  "\"recursive\":{\"type\":\"boolean\",\"description\":\"Whether to descend into subdirectories; default false\"}," \
  "\"limit\":{\"type\":\"integer\",\"description\":\"Maximum number of entries to return; default 200, max 1000\"}" \
  "}}"

#define GLOB_FILES_SCHEMA                                                      \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"pattern\":{\"type\":\"string\",\"description\":\"Shell-style glob pattern matched against workspace-relative paths, e.g. **/*.c or tools/*.c\"}," \
  "\"path\":{\"type\":\"string\",\"description\":\"Relative directory to search from; defaults to .\"}," \
  "\"limit\":{\"type\":\"integer\",\"description\":\"Maximum number of files to return; default 200, max 1000\"}" \
  "},\"required\":[\"pattern\"]}"

#define SEARCH_TEXT_SCHEMA                                                     \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"pattern\":{\"type\":\"string\",\"description\":\"Literal text to search for\"}," \
  "\"path\":{\"type\":\"string\",\"description\":\"Relative file or directory to search; defaults to .\"}," \
  "\"glob\":{\"type\":\"string\",\"description\":\"Optional shell-style glob filter for workspace-relative file paths\"}," \
  "\"ignore_case\":{\"type\":\"boolean\",\"description\":\"Case-insensitive literal search; default false\"}," \
  "\"limit\":{\"type\":\"integer\",\"description\":\"Maximum matches to return; default 200, max 1000\"}" \
  "},\"required\":[\"pattern\"]}"

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  int count;
  int limit;
  bool truncated;
} Output;

// 读取整数参数 并限制在合理范围内
static int int_arg(cJSON *args, const char *key, int fallback) {
  cJSON *item = cJSON_GetObjectItem(args, key);
  int value = cJSON_IsNumber(item) ? item->valueint : fallback;
  if (value <= 0)
    value = fallback;
  if (value > MAX_LIMIT)
    value = MAX_LIMIT;
  return value;
}

// 读取布尔参数 参数不存在或类型不对时使用默认值
static bool bool_arg(cJSON *args, const char *key, bool fallback) {
  cJSON *item = cJSON_GetObjectItem(args, key);
  if (!item || !cJSON_IsBool(item))
    return fallback;
  return cJSON_IsTrue(item);
}

// 初始化工具输出缓冲区
static void out_init(Output *out, int limit) {
  out->cap = 4096;
  out->buf = xmalloc(out->cap);
  out->buf[0] = '\0';
  out->len = 0;
  out->count = 0;
  out->limit = limit;
  out->truncated = false;
}

// 检查输出条数是否达到上限
static bool out_can_add(Output *out) {
  if (out->count >= out->limit) {
    out->truncated = true;
    return false;
  }
  return true;
}

// 追加字符串到输出缓冲区 同时限制最大输出长度
static void out_append(Output *out, const char *s) {
  if (out->truncated)
    return;
  size_t n = strlen(s);
  if (out->len + n >= MAX_TOOL_OUTPUT) {
    n = MAX_TOOL_OUTPUT - out->len;
    out->truncated = true;
  }
  if (out->len + n + 1 > out->cap) {
    while (out->len + n + 1 > out->cap)
      out->cap *= 2;
    out->buf = xrealloc(out->buf, out->cap);
  }
  memcpy(out->buf + out->len, s, n);
  out->len += n;
  out->buf[out->len] = '\0';
}

// 追加一行输出 并计入返回条数
static void out_add_line(Output *out, const char *line) {
  if (!out_can_add(out))
    return;
  out_append(out, line);
  out_append(out, "\n");
  out->count++;
}

// 输出结束时补充截断标记
static char *out_finish(Output *out) {
  if (out->truncated && out->len < MAX_TOOL_OUTPUT) {
    out->truncated = false;
    out_append(out, "[truncated]\n");
    out->truncated = true;
  }
  return out->buf;
}

// 获取path参数 缺省时使用当前workspace根目录
static const char *path_or_dot(cJSON *args) {
  const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(args, "path"));
  return path && path[0] ? path : ".";
}

// 将绝对路径转成workspace相对路径 方便返回给模型
static char *workspace_relative(const char *abs_path) {
  size_t n = strlen(g_config.workdir);
  if (strncmp(abs_path, g_config.workdir, n) != 0)
    return xstrdup(abs_path);
  if (abs_path[n] == '\0')
    return xstrdup(".");
  if (abs_path[n] == '/')
    return xstrdup(abs_path + n + 1);
  return xstrdup(abs_path);
}

// 跳过目录遍历中的.和..
static bool skip_name(const char *name) {
  return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

// 检查workspace相对路径是否匹配glob pattern 支持简单的**/
static bool glob_match(const char *pattern, const char *rel_path) {
  if (!pattern || !pattern[0])
    return true;
  if (fnmatch(pattern, rel_path, FNM_PATHNAME) == 0)
    return true;
  const char *globstar = strstr(pattern, "**/");
  if (globstar) {
    size_t prefix_len = (size_t)(globstar - pattern);
    const char *rest = globstar + 3;
    if (strncmp(pattern, rel_path, prefix_len) == 0) {
      const char *tail = rel_path + prefix_len;
      if (fnmatch(rest, tail, FNM_PATHNAME) == 0)
        return true;
      for (const char *slash = strchr(tail, '/'); slash;
           slash = strchr(slash + 1, '/')) {
        if (fnmatch(rest, slash + 1, FNM_PATHNAME) == 0)
          return true;
      }
    }
  }
  return false;
}

// 扫描目录并输出类型 路径 大小 recursive为true时递归子目录
static int scan_entries(const char *abs_dir, bool recursive, Output *out,
                        char *err, size_t err_cap) {
  DIR *dp = opendir(abs_dir);
  if (!dp) {
    snprintf(err, err_cap, "open directory: %s", strerror(errno));
    return -1;
  }

  struct dirent *ent;
  while (!out->truncated && (ent = readdir(dp)) != NULL) {
    if (skip_name(ent->d_name))
      continue;

    char *child = xasprintf("%s/%s", abs_dir, ent->d_name);
    struct stat st;
    if (lstat(child, &st) != 0) {
      free(child);
      continue;
    }

    // d目录 l符号链接 f普通文件
    char type = S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : 'f';
    char *rel = workspace_relative(child);
    char *line = xasprintf("%c %s %lld", type, rel, (long long)st.st_size);
    out_add_line(out, line);
    free(line);

    if (recursive && S_ISDIR(st.st_mode))
      scan_entries(child, recursive, out, err, err_cap);

    free(rel);
    free(child);
  }

  closedir(dp);
  return 0;
}

// list_dir工具 列出workspace内目录内容
static ToolResult tool_list_dir(cJSON *args) {
  const char *path = path_or_dot(args);
  // 路径sandbox
  char *resolved = resolve_workspace_path(path);
  if (!resolved)
    return (ToolResult){.ok = false,
                        .output = xasprintf("path rejected: %s", path)};

  struct stat st;
  if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
    int e = errno;
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("list_dir: %s: %s", path,
                                            strerror(e ? e : ENOTDIR))};
  }

  Output out;
  out_init(&out, int_arg(args, "limit", DEFAULT_LIMIT));
  char err[256] = {0};
  int rc = scan_entries(resolved, bool_arg(args, "recursive", false), &out, err,
                        sizeof(err));
  free(resolved);
  if (rc != 0) {
    free(out.buf);
    return (ToolResult){.ok = false, .output = xstrdup(err)};
  }
  return (ToolResult){.ok = true, .output = out_finish(&out)};
}

// 递归扫描文件并根据glob pattern筛选普通文件
static int scan_glob(const char *abs_dir, const char *pattern, Output *out) {
  DIR *dp = opendir(abs_dir);
  if (!dp)
    return -1;

  struct dirent *ent;
  while (!out->truncated && (ent = readdir(dp)) != NULL) {
    if (skip_name(ent->d_name))
      continue;

    char *child = xasprintf("%s/%s", abs_dir, ent->d_name);
    struct stat st;
    if (lstat(child, &st) != 0) {
      free(child);
      continue;
    }

    if (S_ISDIR(st.st_mode)) {
      scan_glob(child, pattern, out);
    } else if (S_ISREG(st.st_mode)) {
      char *rel = workspace_relative(child);
      if (glob_match(pattern, rel))
        out_add_line(out, rel);
      free(rel);
    }

    free(child);
  }

  closedir(dp);
  return 0;
}

// glob_files工具 返回匹配pattern的workspace文件路径
static ToolResult tool_glob_files(cJSON *args) {
  const char *pattern =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "pattern"));
  if (!pattern || !pattern[0])
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'pattern' argument")};

  const char *path = path_or_dot(args);
  // 路径sandbox
  char *resolved = resolve_workspace_path(path);
  if (!resolved)
    return (ToolResult){.ok = false,
                        .output = xasprintf("path rejected: %s", path)};

  Output out;
  out_init(&out, int_arg(args, "limit", DEFAULT_LIMIT));
  scan_glob(resolved, pattern, &out);
  free(resolved);
  return (ToolResult){.ok = true, .output = out_finish(&out)};
}

// 检查文件开头是否包含NUL 用于跳过二进制文件
static bool contains_nul(const char *buf, size_t len) {
  return memchr(buf, '\0', len) != NULL;
}

static int lower_ch(int ch) {
  return tolower((unsigned char)ch);
}

// 检查一行是否包含字面量pattern 支持忽略大小写
static bool contains_literal(const char *line, const char *pattern,
                             bool ignore_case) {
  if (!ignore_case)
    return strstr(line, pattern) != NULL;

  size_t n = strlen(pattern);
  if (n == 0)
    return true;
  for (const char *p = line; *p; p++) {
    size_t i = 0;
    while (i < n && p[i] &&
           lower_ch(p[i]) == lower_ch(pattern[i]))
      i++;
    if (i == n)
      return true;
  }
  return false;
}

// 清理不可见控制字符 避免工具输出破坏终端显示
static void sanitize_line(char *line) {
  for (char *p = line; *p; p++) {
    if (*p == '\t')
      continue;
    if ((unsigned char)*p < 32)
      *p = ' ';
  }
}

// 搜索单个文本文件 输出格式为path:line:content
static void search_file(const char *abs_path, const char *rel_path,
                        const char *pattern, bool ignore_case, Output *out) {
  if (out->truncated)
    return;

  FILE *fp = fopen(abs_path, "rb");
  if (!fp)
    return;

  char probe[512];
  size_t got = fread(probe, 1, sizeof(probe), fp);
  // 简单判断二进制文件 避免把不可读内容返回给模型
  if (contains_nul(probe, got)) {
    fclose(fp);
    return;
  }
  rewind(fp);

  char line[MAX_LINE_BYTES];
  int line_no = 0;
  size_t scanned = 0;
  while (!out->truncated && fgets(line, sizeof(line), fp)) {
    scanned += strlen(line);
    // 单个文件最多扫描固定字节数 避免大文件拖慢工具
    if (scanned > MAX_FILE_SCAN_BYTES)
      break;
    line_no++;
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = '\0';
    sanitize_line(line);
    if (contains_literal(line, pattern, ignore_case)) {
      char *entry = xasprintf("%s:%d:%s", rel_path, line_no, line);
      out_add_line(out, entry);
      free(entry);
    }
  }

  fclose(fp);
}

// 递归搜索文件或目录 glob存在时先用相对路径过滤文件
static void search_path_recursive(const char *abs_path, const char *glob,
                                  const char *pattern, bool ignore_case,
                                  Output *out) {
  if (out->truncated)
    return;

  struct stat st;
  if (lstat(abs_path, &st) != 0)
    return;

  if (S_ISDIR(st.st_mode)) {
    DIR *dp = opendir(abs_path);
    if (!dp)
      return;
    struct dirent *ent;
    while (!out->truncated && (ent = readdir(dp)) != NULL) {
      if (skip_name(ent->d_name))
        continue;
      char *child = xasprintf("%s/%s", abs_path, ent->d_name);
      search_path_recursive(child, glob, pattern, ignore_case, out);
      free(child);
    }
    closedir(dp);
  } else if (S_ISREG(st.st_mode)) {
    char *rel = workspace_relative(abs_path);
    if (glob_match(glob, rel))
      search_file(abs_path, rel, pattern, ignore_case, out);
    free(rel);
  }
}

// search_text工具 在workspace内搜索字面量文本
static ToolResult tool_search_text(cJSON *args) {
  const char *pattern =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "pattern"));
  if (!pattern || !pattern[0])
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'pattern' argument")};

  const char *path = path_or_dot(args);
  // 路径sandbox
  char *resolved = resolve_workspace_path(path);
  if (!resolved)
    return (ToolResult){.ok = false,
                        .output = xasprintf("path rejected: %s", path)};

  const char *glob = cJSON_GetStringValue(cJSON_GetObjectItem(args, "glob"));
  Output out;
  out_init(&out, int_arg(args, "limit", DEFAULT_LIMIT));
  search_path_recursive(resolved, glob, pattern,
                        bool_arg(args, "ignore_case", false), &out);
  free(resolved);
  return (ToolResult){.ok = true, .output = out_finish(&out)};
}

ToolDef list_dir_def = {
    .name = "list_dir",
    .desc = "List entries in a workspace-relative directory with type and size. Use before broad reads.",
    .param_schema = LIST_DIR_SCHEMA,
    .exec = tool_list_dir,
    .read_only = true,
};

ToolDef glob_files_def = {
    .name = "glob_files",
    .desc = "Find workspace files whose relative paths match a shell-style glob pattern.",
    .param_schema = GLOB_FILES_SCHEMA,
    .exec = tool_glob_files,
    .read_only = true,
};

ToolDef search_text_def = {
    .name = "search_text",
    .desc = "Search workspace text files for a literal string and return path:line:content matches.",
    .param_schema = SEARCH_TEXT_SCHEMA,
    .exec = tool_search_text,
    .read_only = true,
};
