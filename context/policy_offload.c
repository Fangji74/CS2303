#include "context/internal.h"

#include "config.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OFFLOAD_MIN_CHARS 512 // offload的最小内容长度
#define OFFLOAD_PREVIEW_CHARS 240 // offload保留原内容的长度

// 判断是否需要应用offload
static bool offload_should_apply(Context *ctx) {
  return ctx_budget_usage(ctx) > g_config.offload_threshold; // 默认配置是0.8
}

// 确保目录存在
static char *ensure_offload_dir(char *err, size_t err_cap) {
  char *agent_dir = xasprintf("%s/.agent", g_config.workdir);
  char *dir = xasprintf("%s/offload", agent_dir);

  if (mkdir(agent_dir, 0755) != 0 && errno != EEXIST) {
    snprintf(err, err_cap, "mkdir %s: %s", agent_dir, strerror(errno));
    free(agent_dir);
    free(dir);
    return NULL;
  }
  if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
    snprintf(err, err_cap, "mkdir %s: %s", dir, strerror(errno));
    free(agent_dir);
    free(dir);
    return NULL;
  }
  free(agent_dir);
  return dir;
}

static char *offload_placeholder(const char *content, const char *rel_path) {
  size_t len = strlen(content);
  size_t preview_len = len < OFFLOAD_PREVIEW_CHARS ? len : OFFLOAD_PREVIEW_CHARS;
  char *preview = xmalloc(preview_len + 1);
  memcpy(preview, content, preview_len);
  preview[preview_len] = '\0';

  char *out = xasprintf(
      "%s\n\n[offloaded %zu bytes. Full output saved at %s. Use read_file with "
      "{\"path\":\"%s\"} to recover it.]",
      preview, len, rel_path, rel_path);
  free(preview);
  return out;
}

// offload单条消息
static int offload_one(Context *ctx, int index, cJSON *msg, const char *content,
                       char *err, size_t err_cap) {
  char *dir = ensure_offload_dir(err, err_cap);
  if (!dir)
    return -1;

  int id = ctx->next_offload_id++;
  char *rel_path = xasprintf(".agent/offload/%d.txt", id);
  char *abs_path = xasprintf("%s/%d.txt", dir, id);
  free(dir);

  FILE *fp = fopen(abs_path, "wb");
  if (!fp) {
    snprintf(err, err_cap, "open %s: %s", abs_path, strerror(errno));
    free(rel_path);
    free(abs_path);
    return -1;
  }
  size_t len = strlen(content);
  int write_failed = fwrite(content, 1, len, fp) != len;
  int close_failed = fclose(fp) != 0;
  if (write_failed || close_failed) {
    snprintf(err, err_cap, "write %s: %s", abs_path, strerror(errno));
    free(rel_path);
    free(abs_path);
    return -1;
  }

  char *placeholder = offload_placeholder(content, rel_path);
  cJSON *replacement = cJSON_CreateString(placeholder);
  free(placeholder);
  if (!replacement) {
    snprintf(err, err_cap, "failed to create offload placeholder");
    free(rel_path);
    free(abs_path);
    return -1;
  }
  if (!cJSON_ReplaceItemInObject(msg, "content", replacement)) {
    cJSON_Delete(replacement);
    snprintf(err, err_cap, "failed to replace offloaded message content");
    free(rel_path);
    free(abs_path);
    return -1;
  }
  free(rel_path);

  char *new_json = cJSON_PrintUnformatted(msg);
  if (!new_json) {
    snprintf(err, err_cap, "failed to serialize offloaded message");
    free(abs_path);
    return -1;
  }
  free(abs_path);
  ctx_replace_msg(ctx, index, new_json); // 替换上下文消息内容
  return 0;
}

// 核心offload函数
static int offload_apply(Context *ctx, char *err, size_t err_cap) {
  char local_err[256];
  if (!err || err_cap == 0) {
    err = local_err;
    err_cap = sizeof(local_err);
  }

  // 保护最近几条消息不被offload 默认是4
  int protected_from = ctx->history.len - KEEP_RECENT_MSGS;
  if (protected_from < 0)
    protected_from = 0;

  for (int i = 0; i < protected_from; i++) {
    cJSON *msg = cJSON_Parse(ctx->history.items[i]);
    if (!msg)
      continue;

    const char *role = json_str(msg, "role");
    const char *content = json_str(msg, "content");
    // 筛选条件： tool角色 长度大于OFFLOAD_MIN_CHARS（默认512） 未被offload过
    if (role && strcmp(role, "tool") == 0 && content &&
        strlen(content) >= OFFLOAD_MIN_CHARS &&
        !strstr(content, ".agent/offload/")) {
      if (offload_one(ctx, i, msg, content, err, err_cap) != 0) {
        cJSON_Delete(msg);
        return -1;
      }
    }

    cJSON_Delete(msg);
  }

  return 0;
}

// 定义offload策略
ContextPolicy offload_policy = {
    .name = "offload",
    .should_apply = offload_should_apply,
    .apply = offload_apply,
};
