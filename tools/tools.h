#ifndef TOOLS_H
#define TOOLS_H

#include "cJSON.h"

#include <stdbool.h>

typedef struct {
  bool ok;      /* command exited cleanly */
  char *output; /* malloc'd, may be NULL ("no output" case) */
} ToolResult;

void tool_result_free(ToolResult *r);

#define MAX_TOOL_OUTPUT 50000
#define MAX_REGISTERED_TOOLS 16

typedef ToolResult (*ToolFn)(cJSON *args);

typedef struct {
  const char *name; // 工具名
  const char *desc; // 工具描述
  const char *param_schema; // 参数格式
  ToolFn exec; // 执行函数
  bool read_only; // 是否只读
} ToolDef;

void tools_init(void);
void tool_register(ToolDef *def);
ToolDef *tool_find(const char *name);
ToolDef *const *tool_list(int *out_count);

void skills_init(void);
bool skills_available(void);
char *skills_prompt_text(void);
extern ToolDef load_skill_def;

char *memory_prompt_text(void);
extern ToolDef list_memory_def;

/* ── bash ─────────────────────────────────────────── */

ToolResult bash_tool_exec(cJSON *args);
extern ToolDef bash_def;

#endif
