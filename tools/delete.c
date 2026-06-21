#include "tools/tools.h"

#include "config.h"
#include "tools/sandbox.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_DELETE_ENTRIES 1000

#define DELETE_PATH_SCHEMA                                                     \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"path\":{\"type\":\"string\",\"description\":\"Workspace-relative file, symlink, or directory path to delete\"}," \
  "\"recursive\":{\"type\":\"boolean\",\"description\":\"Required to delete a directory tree; default false\"}," \
  "\"dry_run\":{\"type\":\"boolean\",\"description\":\"Preview what would be deleted without changing files; default false\"}" \
  "},\"required\":[\"path\"]}"

typedef struct {
  char **items;
  int count;
  int cap;
  bool truncated;
} DeleteList;

static void list_init(DeleteList *list) {
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
  list->truncated = false;
}

static void list_free(DeleteList *list) {
  for (int i = 0; i < list->count; i++)
    free(list->items[i]);
  free(list->items);
}

static bool list_add(DeleteList *list, const char *path) {
  if (list->count >= MAX_DELETE_ENTRIES) {
    list->truncated = true;
    return false;
  }
  if (list->count == list->cap) {
    list->cap = list->cap ? list->cap * 2 : 16;
    list->items = xrealloc(list->items, (size_t)list->cap * sizeof(*list->items));
  }
  list->items[list->count++] = xstrdup(path);
  return true;
}

static const char *rel_path(const char *abs_path) {
  size_t n = strlen(g_config.workdir);
  if (strncmp(abs_path, g_config.workdir, n) == 0 && abs_path[n] == '/')
    return abs_path + n + 1;
  if (strcmp(abs_path, g_config.workdir) == 0)
    return ".";
  return abs_path;
}

static bool skip_name(const char *name) {
  return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

// 先递归收集要删除的路径 再统一删除 方便验证整个是否可删 控制删除数量和支持dry_run
static char *collect_delete_paths(const char *path, bool recursive,
                                  DeleteList *list) {
  struct stat st;
  if (lstat(path, &st) != 0) // 用lstat而不是stat不跟随symlink
    return xasprintf("delete_path: %s: %s", rel_path(path), strerror(errno));

  if (S_ISDIR(st.st_mode)) {
    if (recursive) {
      DIR *dp = opendir(path);
      if (!dp)
        return xasprintf("delete_path: %s: %s", rel_path(path), strerror(errno));

      struct dirent *ent;
      while ((ent = readdir(dp)) != NULL) {
        if (skip_name(ent->d_name))
          continue;
        char *child = xasprintf("%s/%s", path, ent->d_name);
        char *err = collect_delete_paths(child, recursive, list);
        free(child);
        if (err) {
          closedir(dp);
          return err;
        }
        // 删除数目达到上限
        if (list->truncated) {
          closedir(dp);
          return xasprintf("delete_path: refusing to delete more than %d paths",
                           MAX_DELETE_ENTRIES);
        }
      }
      closedir(dp);
    }
  } else if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) { // 普通文件或symlink
    return xasprintf("delete_path: unsupported file type: %s", rel_path(path));
  }

  if (!list_add(list, path))
    return xasprintf("delete_path: refusing to delete more than %d paths",
                     MAX_DELETE_ENTRIES);
  return NULL;
}

// 删除文件预览
static char *preview_output(const DeleteList *list) {
  size_t cap = 4096;
  size_t len = 0;
  char *out = xmalloc(cap);
  out[0] = '\0';

  char *header = xasprintf("would delete %d path%s:\n", list->count,
                           list->count == 1 ? "" : "s");
  size_t header_len = strlen(header);
  if (header_len + 1 > cap) {
    cap = header_len + 1;
    out = xrealloc(out, cap);
  }
  memcpy(out, header, header_len + 1);
  len = header_len;
  free(header);

  for (int i = 0; i < list->count && len < MAX_TOOL_OUTPUT; i++) {
    const char *rel = rel_path(list->items[i]);
    size_t need = strlen(rel) + 4;
    if (len + need + 1 > cap) {
      while (len + need + 1 > cap)
        cap *= 2;
      out = xrealloc(out, cap);
    }
    int n = snprintf(out + len, cap - len, "- %s\n", rel);
    if (n < 0)
      break;
    len += (size_t)n;
  }
  return out;
}

// 删除DeleteList中文件/symlink/dir
static char *delete_collected(const DeleteList *list) {
  for (int i = 0; i < list->count; i++) {
    const char *path = list->items[i];
    struct stat st;
    if (lstat(path, &st) != 0)
      return xasprintf("delete_path: %s: %s", rel_path(path), strerror(errno));

    int rc = S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path);
    if (rc != 0)
      return xasprintf("delete_path: %s: %s", rel_path(path), strerror(errno));
  }
  return NULL;
}

// 删除函数
static ToolResult tool_delete_path(cJSON *args) {
  const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(args, "path"));
  if (!path)
    return (ToolResult){.ok = false, .output = xstrdup("missing 'path' argument")};

  bool recursive = cJSON_IsTrue(cJSON_GetObjectItem(args, "recursive"));
  bool dry_run = cJSON_IsTrue(cJSON_GetObjectItem(args, "dry_run"));

  // 路径sandbox 不解析链接
  char *resolved = resolve_workspace_path_no_follow(path);
  if (!resolved) {
    return (ToolResult){
        .ok = false,
        .output = xasprintf("path rejected: %s is outside the workspace or invalid", path),
    };
  }

  // 收集删除文件
  DeleteList list;
  list_init(&list);
  char *err = collect_delete_paths(resolved, recursive, &list);
  free(resolved);
  if (err) {
    list_free(&list);
    return (ToolResult){.ok = false, .output = err};
  }

  // 试删除模式
  if (dry_run) {
    char *out = preview_output(&list);
    list_free(&list);
    return (ToolResult){.ok = true, .output = out};
  }

  // 统一删除
  err = delete_collected(&list);
  if (err) {
    list_free(&list);
    return (ToolResult){.ok = false, .output = err};
  }

  int count = list.count;
  list_free(&list);
  return (ToolResult){.ok = true,
                      .output = xasprintf("deleted %d path%s from %s", count,
                                          count == 1 ? "" : "s", path)};
}

ToolDef delete_path_def = {
    .name = "delete_path",
    .desc = "Safely delete a workspace-relative file, symlink, empty directory, or explicit recursive directory tree.",
    .param_schema = DELETE_PATH_SCHEMA,
    .exec = tool_delete_path,
    .read_only = false,
};
