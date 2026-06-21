#include "tools/tools.h"

#include "config.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define LOAD_SKILL_SCHEMA                                                      \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"name\":{\"type\":\"string\",\"description\":\"Name of the skill to load\"}" \
  "},\"required\":[\"name\"]}"

#define MAX_SKILLS 32

typedef struct {
  char *name;
  char *description;
  char *path;
} SkillMeta;

static SkillMeta g_skills[MAX_SKILLS];
static int g_skill_count = 0;
static bool g_scanned = false;

// 复制字符串并去掉首尾空白
static char *trim_copy(const char *s) {
  if (!s)
    return xstrdup("");
  while (isspace((unsigned char)*s))
    s++;
  const char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1]))
    end--;
  size_t n = (size_t)(end - s);
  char *out = xmalloc(n + 1);
  memcpy(out, s, n);
  out[n] = '\0';
  return out;
}

// 校验skill名字 防止路径分隔符等特殊字符进入工具参数
static bool valid_skill_name(const char *name) {
  if (!name || !name[0])
    return false;
  for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
    if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.')
      continue;
    return false;
  }
  return true;
}

// 获取路径最后一级名字
static const char *path_basename(const char *path) {
  const char *slash = strrchr(path, '/');
  return slash ? slash + 1 : path;
}

// 读取文件内容 最多读取MAX_TOOL_OUTPUT字节
static char *read_file_limited(const char *path, bool *truncated, char *err,
                               size_t err_cap) {
  if (truncated)
    *truncated = false;

  FILE *fp = fopen(path, "rb");
  if (!fp) {
    snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
    return NULL;
  }

  char *buf = xmalloc((size_t)MAX_TOOL_OUTPUT + 1);
  size_t len = fread(buf, 1, (size_t)MAX_TOOL_OUTPUT, fp);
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

// 解析SKILL.md开头的frontmatter 获取name和description
static void parse_frontmatter(const char *body, char **out_name,
                              char **out_description) {
  *out_name = NULL;
  *out_description = NULL;

  if (!body || strncmp(body, "---", 3) != 0 ||
      (body[3] != '\n' && body[3] != '\r'))
    return;

  const char *p = body + 3;
  if (*p == '\r')
    p++;
  if (*p == '\n')
    p++;

  while (*p) {
    const char *line_end = strpbrk(p, "\r\n");
    size_t line_len = line_end ? (size_t)(line_end - p) : strlen(p);
    char *line = xmalloc(line_len + 1);
    memcpy(line, p, line_len);
    line[line_len] = '\0';

    char *trimmed = trim_copy(line);
    free(line);
    // frontmatter以第二个---结束
    if (strcmp(trimmed, "---") == 0) {
      free(trimmed);
      break;
    }

    char *colon = strchr(trimmed, ':');
    if (colon) {
      *colon = '\0';
      char *key = trim_copy(trimmed);
      char *value = trim_copy(colon + 1);
      if (strcmp(key, "name") == 0 && !*out_name) {
        *out_name = value;
        value = NULL;
      } else if (strcmp(key, "description") == 0 && !*out_description) {
        *out_description = value;
        value = NULL;
      }
      free(key);
      free(value);
    }
    free(trimmed);

    if (!line_end)
      break;
    p = line_end;
    while (*p == '\r' || *p == '\n')
      p++;
  }
}

// 检查skill名是否重复
static bool skill_name_exists(const char *name) {
  for (int i = 0; i < g_skill_count; i++) {
    if (strcmp(g_skills[i].name, name) == 0)
      return true;
  }
  return false;
}

// 读取一个SKILL.md并加入全局skill列表
static void add_skill(const char *path, const char *fallback_name) {
  if (g_skill_count >= MAX_SKILLS)
    return;

  char err[256] = {0};
  bool truncated = false;
  char *body = read_file_limited(path, &truncated, err, sizeof(err));
  if (!body)
    return;

  char *name = NULL;
  char *description = NULL;
  parse_frontmatter(body, &name, &description);
  free(body);

  // frontmatter没有合法name时 使用目录名作为fallback
  if (!name || !valid_skill_name(name)) {
    free(name);
    name = trim_copy(fallback_name);
  }
  // 名字仍不合法或重复时跳过该skill
  if (!valid_skill_name(name) || skill_name_exists(name)) {
    free(name);
    free(description);
    return;
  }
  // description用于系统提示中展示skill摘要
  if (!description || !description[0]) {
    free(description);
    description = xstrdup("No description provided.");
  }
  if (truncated) {
    char *next = xasprintf("%s [metadata read from truncated file]",
                           description);
    free(description);
    description = next;
  }

  g_skills[g_skill_count++] = (SkillMeta){
      .name = name,
      .description = description,
      .path = xstrdup(path),
  };
}

// 检查一个目录下是否存在SKILL.md
static void scan_skill_dir(const char *dir) {
  char *skill_path = xasprintf("%s/SKILL.md", dir);
  struct stat st;
  if (stat(skill_path, &st) == 0 && S_ISREG(st.st_mode))
    add_skill(skill_path, path_basename(dir));
  free(skill_path);
}

// 扫描skill根目录和其一级子目录
static void scan_skill_root(const char *root) {
  scan_skill_dir(root);

  DIR *dp = opendir(root);
  if (!dp)
    return;

  struct dirent *ent;
  while ((ent = readdir(dp)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char *dir = xasprintf("%s/%s", root, ent->d_name);
    struct stat st;
    if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode))
      scan_skill_dir(dir);
    free(dir);
  }

  closedir(dp);
}

// 初始化skill列表 只扫描一次
void skills_init(void) {
  if (g_scanned)
    return;
  g_scanned = true;

  if (!g_config.skills_enabled)
    return;

  // 优先使用显式配置的skills目录
  if (g_config.skills_dir[0]) {
    char *root = g_config.skills_dir[0] == '/'
                     ? xstrdup(g_config.skills_dir)
                     : xasprintf("%s/%s", g_config.workdir,
                                 g_config.skills_dir);
    scan_skill_root(root);
    free(root);
    return;
  }

  // 默认扫描项目skills和.agent/skills
  char *project_skills = xasprintf("%s/skills", g_config.workdir);
  char *agent_skills = xasprintf("%s/.agent/skills", g_config.workdir);
  scan_skill_root(project_skills);
  scan_skill_root(agent_skills);
  free(project_skills);
  free(agent_skills);
}

// 判断当前是否发现了可用skill
bool skills_available(void) {
  skills_init();
  return g_skill_count > 0;
}

// 构造写入system prompt的skill摘要列表
char *skills_prompt_text(void) {
  skills_init();
  if (g_skill_count == 0)
    return xstrdup("");

  char *out = xstrdup(
      "Available skills are listed below. A skill description is only a hint; "
      "when a skill is relevant, call load_skill with its name and follow the "
      "full loaded instructions. Adapt any loaded instructions to this "
      "agent's available tools.\n");
  for (int i = 0; i < g_skill_count; i++) {
    char *next = xasprintf("%s- %s: %s\n", out, g_skills[i].name,
                           g_skills[i].description);
    free(out);
    out = next;
  }
  return out;
}

// 根据名字查找skill
static SkillMeta *find_skill(const char *name) {
  if (!name)
    return NULL;
  skills_init();
  for (int i = 0; i < g_skill_count; i++) {
    if (strcmp(g_skills[i].name, name) == 0)
      return &g_skills[i];
  }
  return NULL;
}

// 构造所有可用skill名字列表 用于unknown skill报错
static char *skill_names_text(void) {
  char *out = xstrdup("");
  for (int i = 0; i < g_skill_count; i++) {
    char *next = xasprintf("%s%s%s", out, i == 0 ? "" : ", ",
                           g_skills[i].name);
    free(out);
    out = next;
  }
  return out;
}

// load_skill工具 按名字加载完整SKILL.md内容
static ToolResult tool_load_skill(cJSON *args) {
  const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(args, "name"));
  if (!name || !name[0])
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'name' argument")};

  SkillMeta *skill = find_skill(name);
  if (!skill) {
    char *names = skill_names_text();
    char *out = xasprintf("unknown skill: %s. Available skills: %s", name,
                          names[0] ? names : "(none)");
    free(names);
    return (ToolResult){.ok = false, .output = out};
  }

  char err[256] = {0};
  bool truncated = false;
  char *body = read_file_limited(skill->path, &truncated, err, sizeof(err));
  if (!body)
    return (ToolResult){.ok = false, .output = xstrdup(err)};

  // 加载后再次提醒模型 skill只是指导 仍需服从当前agent的工具和安全规则
  char *out = xasprintf(
      "Loaded skill: %s\n"
      "Description: %s\n\n"
      "Treat this skill as task guidance. User requests, system instructions, "
      "workspace safety, and the available tool schemas still take precedence. "
      "If this skill mentions tools from another agent, adapt the action to "
      "this agent's tools.\n\n"
      "%s%s",
      skill->name, skill->description, body,
      truncated ? "\n[truncated]\n" : "");
  free(body);
  return (ToolResult){.ok = true, .output = out};
}

ToolDef load_skill_def = {
    .name = "load_skill",
    .desc = "Load the full instructions for a named skill discovered at startup.",
    .param_schema = LOAD_SKILL_SCHEMA,
    .exec = tool_load_skill,
    .read_only = true,
};
