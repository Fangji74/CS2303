#include "tools/tools.h"

#include "config.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MEMORY_PROMPT_LIMIT 12000

#define LIST_MEMORY_SCHEMA "{\"type\":\"object\",\"properties\":{}}"

#define READ_MEMORY_SCHEMA                                                     \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"scope\":{\"type\":\"string\",\"description\":\"What to read: overview, project, index, or rule. Defaults to overview\"}," \
  "\"topic\":{\"type\":\"string\",\"description\":\"Rule topic name when scope is rule\"}" \
  "}}"

#define APPEND_MEMORY_SCHEMA                                                   \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"topic\":{\"type\":\"string\",\"description\":\"Learning memory topic name under .agent/rules; defaults to general\"}," \
  "\"content\":{\"type\":\"string\",\"description\":\"Stable project fact, user preference, build note, or decision to append\"}" \
  "},\"required\":[\"content\"]}"

#define WRITE_MEMORY_SCHEMA                                                    \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"scope\":{\"type\":\"string\",\"description\":\"What to replace: index or rule. Project memory is user-authored and cannot be replaced by this tool\"}," \
  "\"topic\":{\"type\":\"string\",\"description\":\"Rule topic name when scope is rule\"}," \
  "\"content\":{\"type\":\"string\",\"description\":\"Complete replacement contents\"}" \
  "},\"required\":[\"content\"]}"

static const char DEFAULT_PROJECT_MEMORY[] =
    "# Project Instructions\n\n"
    "User-authored project memory. Put authoritative instructions here:\n"
    "- project overview\n"
    "- build and test commands\n"
    "- coding style\n"
    "- constraints\n"
    "- things the agent should always or never do\n\n"
    "Do not store secrets.\n";

static const char DEFAULT_MEMORY_INDEX[] =
    "# Learned Memory Index\n\n"
    "AI-maintained index of stable project memory.\n\n"
    "Topics:\n"
    "- general: General learned project facts and recurring decisions\n\n"
    "Use `.agent/rules/<topic>.md` for detailed learned memory.\n"
    "Do not store secrets.\n";

// .agent目录路径
static char *agent_dir_path(void) { return xasprintf("%s/.agent", g_config.workdir); }

// 用户维护的项目指令记忆
static char *project_path(void) {
  return xasprintf("%s/.agent/project.md", g_config.workdir);
}

// AI学习型规则记忆目录
static char *rules_dir_path(void) {
  return xasprintf("%s/.agent/rules", g_config.workdir);
}

// 学习型记忆索引文件
static char *index_path(void) {
  return xasprintf("%s/.agent/rules/INDEX.md", g_config.workdir);
}

static int write_all_file(const char *path, const char *content, bool append,
                          char *err, size_t err_cap);

// 确保目录存在
static int ensure_dir(const char *path, char *err, size_t err_cap) {
  if (mkdir(path, 0755) != 0 && errno != EEXIST) {
    snprintf(err, err_cap, "mkdir %s: %s", path, strerror(errno));
    return -1;
  }
  return 0;
}

// 确保.agent和.agent/rules目录存在
static int ensure_memory_dirs(char *err, size_t err_cap) {
  char *agent_dir = agent_dir_path();
  char *rules_dir = rules_dir_path();
  int rc = ensure_dir(agent_dir, err, err_cap);
  if (rc == 0)
    rc = ensure_dir(rules_dir, err, err_cap);
  free(agent_dir);
  free(rules_dir);
  return rc;
}

// 文件不存在时写入默认模板
static int ensure_file_template(const char *path, const char *body, char *err,
                                size_t err_cap) {
  struct stat st;
  if (stat(path, &st) == 0)
    return 0;
  if (errno != ENOENT) {
    snprintf(err, err_cap, "stat %s: %s", path, strerror(errno));
    return -1;
  }
  return write_all_file(path, body, false, err, err_cap);
}

// 初始化memory目录和默认project/index文件
static int ensure_memory_templates(char *err, size_t err_cap) {
  if (ensure_memory_dirs(err, err_cap) != 0)
    return -1;

  char *project = project_path();
  char *index = index_path();
  int rc = ensure_file_template(project, DEFAULT_PROJECT_MEMORY, err, err_cap);
  if (rc == 0)
    rc = ensure_file_template(index, DEFAULT_MEMORY_INDEX, err, err_cap);
  free(project);
  free(index);
  return rc;
}

// 校验topic名 防止路径穿越或特殊字符
static bool valid_topic(const char *topic) {
  if (!topic || !topic[0])
    return false;
  for (const unsigned char *p = (const unsigned char *)topic; *p; p++) {
    if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.')
      continue;
    return false;
  }
  return true;
}

// topic缺省时使用general
static const char *topic_or_default(const char *topic) {
  return topic && topic[0] ? topic : "general";
}

// topic对应的规则记忆文件路径
static char *topic_path(const char *topic) {
  return xasprintf("%s/.agent/rules/%s.md", g_config.workdir, topic);
}

// 有上限地读取文件内容 避免一次读入过多memory
static char *read_limited(const char *path, size_t limit, bool *truncated,
                          char *err, size_t err_cap) {
  if (truncated)
    *truncated = false;

  FILE *fp = fopen(path, "rb");
  if (!fp) {
    snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
    return NULL;
  }

  char *buf = xmalloc(limit + 1);
  size_t len = fread(buf, 1, limit, fp);
  int read_error = ferror(fp);
  int extra = fgetc(fp);
  int e = errno;
  fclose(fp);

  if (read_error) {
    snprintf(err, err_cap, "read %s: %s", path, strerror(e));
    free(buf);
    return NULL;
  }

  buf[len] = '\0';
  if (truncated && extra != EOF)
    *truncated = true;
  return buf;
}

// 可选读取 文件不存在时返回NULL
static char *read_optional(const char *path, size_t limit, bool *truncated) {
  char err[256];
  char *body = read_limited(path, limit, truncated, err, sizeof(err));
  if (!body && errno == ENOENT)
    return NULL;
  return body;
}

// 写入或追加文件 内容末尾自动补换行
static int write_all_file(const char *path, const char *content, bool append,
                          char *err, size_t err_cap) {
  FILE *fp = fopen(path, append ? "ab" : "wb");
  if (!fp) {
    snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
    return -1;
  }

  size_t len = strlen(content ? content : "");
  int ok = 1;
  if (len > 0) {
    ok = fwrite(content, 1, len, fp) == len;
    if (ok && content[len - 1] != '\n')
      ok = fputc('\n', fp) != EOF;
  }
  if (append && ok)
    ok = fputc('\n', fp) != EOF;

  if (!ok || fclose(fp) != 0) {
    snprintf(err, err_cap, "write %s: %s", path, strerror(errno));
    return -1;
  }
  return 0;
}

// 列出.agent/rules下的所有topic文件
static char *list_topics_text(void) {
  char *dir = rules_dir_path();
  DIR *dp = opendir(dir);
  free(dir);

  char *out = xstrdup("");
  if (!dp)
    return out;

  struct dirent *ent;
  while ((ent = readdir(dp)) != NULL) {
    const char *name = ent->d_name;
    size_t len = strlen(name);
    if (len <= 3 || strcmp(name, "INDEX.md") == 0)
      continue;
    if (strcmp(name + len - 3, ".md") != 0)
      continue;

    char *topic = xmalloc(len - 2);
    memcpy(topic, name, len - 3);
    topic[len - 3] = '\0';
    char *next = xasprintf("%s- %s\n", out, topic);
    free(topic);
    free(out);
    out = next;
  }
  closedir(dp);
  return out;
}

// 拼接project/index/topic列表 作为memory概览
static char *overview_text(size_t limit) {
  char *project = project_path();
  char *index = index_path();
  bool project_truncated = false;
  bool index_truncated = false;
  char *project_body = read_optional(project, limit, &project_truncated);
  char *index_body = read_optional(index, limit, &index_truncated);
  char *topics = list_topics_text();

  char *out = xasprintf(
      "# Project Instructions (.agent/project.md)\n\n"
      "%s%s%s\n"
      "# Learned Memory Index (.agent/rules/INDEX.md)\n\n"
      "%s%s%s\n"
      "# Learned Memory Topics (.agent/rules/*.md)\n\n"
      "%s",
      project_body ? project_body
                   : "(none; create .agent/project.md for user-authored "
                     "project instructions)\n",
      project_truncated ? "\n[truncated]\n" : "",
      project_body && project_body[0] && project_body[strlen(project_body) - 1] == '\n'
          ? ""
          : "\n",
      index_body ? index_body
                 : "(none; use append_memory or write_memory to create "
                   "learned memory topics and an index)\n",
      index_truncated ? "\n[truncated]\n" : "",
      index_body && index_body[0] && index_body[strlen(index_body) - 1] == '\n'
          ? ""
          : "\n",
      topics[0] ? topics : "(none)\n");

  free(project);
  free(index);
  free(project_body);
  free(index_body);
  free(topics);
  return out;
}

// 构造写入system prompt的memory说明和当前概览
char *memory_prompt_text(void) {
  if (!g_config.memory_enabled)
    return xstrdup("");

  char err[256];
  if (ensure_memory_templates(err, sizeof(err)) != 0) {
    return xasprintf(
        "Persistent memory is enabled, but initialization failed: %s\n", err);
  }

  char *overview = overview_text(MEMORY_PROMPT_LIMIT);
  char *out = xasprintf(
      "Persistent memory is available in layered files:\n"
      "- .agent/project.md is user-authored project instruction memory. Treat "
      "it as authoritative and do not overwrite it.\n"
      "- .agent/rules/INDEX.md summarizes AI-learned project memory.\n"
      "- .agent/rules/<topic>.md stores detailed learned memory by topic. Use "
      "list_memory/read_memory/append_memory/write_memory to inspect or update "
      "learned memory. Do not store secrets.\n\n"
      "%s",
      overview);
  free(overview);
  return out;
}

// list_memory工具 返回分层memory概览
static ToolResult tool_list_memory(cJSON *args) {
  (void)args;
  char err[256];
  if (ensure_memory_templates(err, sizeof(err)) != 0)
    return (ToolResult){.ok = false, .output = xstrdup(err)};
  char *overview = overview_text(MAX_TOOL_OUTPUT);
  return (ToolResult){.ok = true, .output = overview};
}

// 读取指定memory文件 并处理不存在和截断情况
static ToolResult read_named_file(const char *path, const char *label) {
  char err[256];
  bool truncated = false;
  char *body = read_limited(path, MAX_TOOL_OUTPUT, &truncated, err, sizeof(err));
  if (!body) {
    if (errno == ENOENT)
      return (ToolResult){.ok = true,
                          .output = xasprintf("%s does not exist yet", label)};
    return (ToolResult){.ok = false, .output = xstrdup(err)};
  }
  if (truncated) {
    char *next = xasprintf("%s\n[truncated]\n", body);
    free(body);
    body = next;
  }
  return (ToolResult){.ok = true, .output = body};
}

// read_memory工具 按scope读取overview/project/index/rule
static ToolResult tool_read_memory(cJSON *args) {
  const char *scope =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "scope"));
  if (!scope || !scope[0])
    scope = "overview";

  if (strcmp(scope, "overview") == 0)
    return tool_list_memory(args);

  if (strcmp(scope, "project") == 0) {
    char *path = project_path();
    ToolResult r = read_named_file(path, ".agent/project.md");
    free(path);
    return r;
  }

  if (strcmp(scope, "index") == 0) {
    char *path = index_path();
    ToolResult r = read_named_file(path, ".agent/rules/INDEX.md");
    free(path);
    return r;
  }

  if (strcmp(scope, "rule") == 0) {
    const char *topic =
        topic_or_default(cJSON_GetStringValue(cJSON_GetObjectItem(args, "topic")));
    if (!valid_topic(topic))
      return (ToolResult){.ok = false, .output = xstrdup("invalid topic name")};
    char *path = topic_path(topic);
    char *label = xasprintf(".agent/rules/%s.md", topic);
    ToolResult r = read_named_file(path, label);
    free(label);
    free(path);
    return r;
  }

  return (ToolResult){.ok = false,
                      .output = xasprintf("unknown memory scope: %s", scope)};
}

// append_memory工具 向某个topic追加学习型记忆
static ToolResult tool_append_memory(cJSON *args) {
  const char *content =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "content"));
  if (!content)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'content' argument")};

  const char *topic =
      topic_or_default(cJSON_GetStringValue(cJSON_GetObjectItem(args, "topic")));
  if (!valid_topic(topic))
    return (ToolResult){.ok = false, .output = xstrdup("invalid topic name")};

  char err[256];
  if (ensure_memory_dirs(err, sizeof(err)) != 0)
    return (ToolResult){.ok = false, .output = xstrdup(err)};

  // append只写入rules topic 不修改project.md
  char *path = topic_path(topic);
  int rc = write_all_file(path, content, true, err, sizeof(err));
  free(path);
  if (rc != 0)
    return (ToolResult){.ok = false, .output = xstrdup(err)};

  return (ToolResult){.ok = true,
	                      .output = xasprintf("memory appended to topic: %s", topic)};
}

// write_memory工具 替换index或某个topic的完整内容
static ToolResult tool_write_memory(cJSON *args) {
  const char *content =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "content"));
  if (!content)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'content' argument")};

  const char *scope =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "scope"));
  if (!scope || !scope[0])
    scope = cJSON_GetObjectItem(args, "topic") ? "rule" : "index";

  // project.md是用户指令性记忆 AI工具不能覆盖
  if (strcmp(scope, "project") == 0) {
    return (ToolResult){
        .ok = false,
        .output = xstrdup(".agent/project.md is user-authored; edit it outside "
                          "the memory write tool")};
  }

  char err[256];
  if (ensure_memory_dirs(err, sizeof(err)) != 0)
    return (ToolResult){.ok = false, .output = xstrdup(err)};

  char *path = NULL;
  const char *label = NULL;
  if (strcmp(scope, "index") == 0) {
    // 替换学习型记忆索引
    path = index_path();
    label = "index";
  } else if (strcmp(scope, "rule") == 0) {
    // 替换指定topic的详细学习型记忆
    const char *topic =
        topic_or_default(cJSON_GetStringValue(cJSON_GetObjectItem(args, "topic")));
    if (!valid_topic(topic))
      return (ToolResult){.ok = false, .output = xstrdup("invalid topic name")};
    path = topic_path(topic);
    label = topic;
  } else {
    return (ToolResult){.ok = false,
                        .output = xasprintf("unknown memory scope: %s", scope)};
  }

  int rc = write_all_file(path, content, false, err, sizeof(err));
  free(path);
  if (rc != 0)
    return (ToolResult){.ok = false, .output = xstrdup(err)};

  return (ToolResult){.ok = true,
                      .output = xasprintf("memory written: %s", label)};
}

ToolDef list_memory_def = {
    .name = "list_memory",
    .desc = "List layered project memory: user project instructions, learned memory index, and learned memory topics.",
    .param_schema = LIST_MEMORY_SCHEMA,
    .exec = tool_list_memory,
    .read_only = true,
};

ToolDef read_memory_def = {
    .name = "read_memory",
    .desc = "Read layered project memory. Use scope=project for user instructions, scope=index for the learned index, or scope=rule with a topic for detailed learned memory.",
    .param_schema = READ_MEMORY_SCHEMA,
    .exec = tool_read_memory,
    .read_only = true,
};

ToolDef append_memory_def = {
    .name = "append_memory",
    .desc = "Append stable learned project memory to .agent/rules/<topic>.md. Do not store secrets.",
    .param_schema = APPEND_MEMORY_SCHEMA,
    .exec = tool_append_memory,
    .read_only = false,
};

ToolDef write_memory_def = {
    .name = "write_memory",
    .desc = "Replace the learned memory index or one learned memory topic. It cannot overwrite user-authored project.md.",
    .param_schema = WRITE_MEMORY_SCHEMA,
    .exec = tool_write_memory,
    .read_only = false,
};
