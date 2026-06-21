/*
 * Tool registry — explicit static registration of built-in tools.
 *
 * The registry is a flat array of ToolDef pointers, populated once at
 * startup and never resized. We chose a flat array (as opposed to a hash
 * map, a linked list, or per-call discovery via constructor functions)
 * because:
 *
 *   - Lookups happen at most a few times per LLM turn; O(N) over a
 *     handful of tools is invisible next to a TCP round-trip.
 *   - A static array is trivial to reason about under TSan: there is no
 *     mutation after tools_init returns.
 *   - There is no hidden machinery — a reader can name every tool the
 *     agent knows by reading tools_init below.
 *
 * If you ever need to load tools dynamically (e.g. plugins discovered at
 * runtime), this is the file that grows. Today it does not.
 */
#include "tools/tools.h"

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Each tool implementation file declares a single ToolDef as a file-scope
 * static, then exposes it through a non-static "*_def" symbol. The registry
 * names them through the externs below. The handout says explicitly: this
 * is the only file that names every tool by symbol; one new file in tools/
 * plus four lines added here is the full diff for a new tool.
 */
extern ToolDef bash_def;
/* TODO(student, Phase A.3): declare your read/write/edit ToolDefs here. */
extern ToolDef list_dir_def;
extern ToolDef glob_files_def;
extern ToolDef search_text_def;
extern ToolDef read_file_def;
extern ToolDef write_file_def;
extern ToolDef edit_file_def;
extern ToolDef replace_lines_def;
extern ToolDef delete_path_def;
extern ToolDef list_memory_def;
extern ToolDef read_memory_def;
extern ToolDef append_memory_def;
extern ToolDef write_memory_def;
extern ToolDef spawn_subagent_def;
extern ToolDef load_skill_def;

static ToolDef *g_tools[MAX_REGISTERED_TOOLS];
static int g_tools_count = 0;

// 初始化工具
void tools_init(void) {
    if (g_tools_count > 0)
        return;

    if (!g_config.read_only_tools) // 未开启仅限只读
        tool_register(&bash_def);
    if (g_config.discovery_tools_enabled) { // 启用discovory_tools
        tool_register(&list_dir_def);
        tool_register(&glob_files_def);
        tool_register(&search_text_def);
    }
    /* TODO(student, Phase A.3): register read_file_def, write_file_def,
       edit_file_def here, in this exact order so that test output is
       deterministic. */
    tool_register(&read_file_def);
    if (!g_config.read_only_tools) {
        tool_register(&write_file_def);
        tool_register(&edit_file_def);
        if (g_config.line_tools_enabled) // 启用line_tools
            tool_register(&replace_lines_def);
        if (g_config.delete_tool_enabled) // 启用delete_tools
            tool_register(&delete_path_def);
    }
    if (g_config.memory_enabled) { // 启用memory
        tool_register(&list_memory_def);
        tool_register(&read_memory_def);
        if (!g_config.read_only_tools) {
            tool_register(&append_memory_def);
            tool_register(&write_memory_def);
        }
    }
    if (g_config.subagent_enabled && g_config.subagent_depth == 0) { // 启用subagent同时仅限父代理用子代理
        tool_register(&spawn_subagent_def);
    }
    if (g_config.skills_enabled) { // 启用skill
        skills_init();
        if (skills_available())
            tool_register(&load_skill_def);
    }
}

// 注册工具
void tool_register(ToolDef *def) {
    if (g_tools_count >= MAX_REGISTERED_TOOLS) {
        fprintf(stderr, "Fatal: tool registry full (%d)\n", MAX_REGISTERED_TOOLS);
        exit(1);
    }
    g_tools[g_tools_count++] = def;
}

ToolDef *const *tool_list(int *out_count) {
    if (out_count)
        *out_count = g_tools_count;
    return g_tools;
}

ToolDef *tool_find(const char *name) {
    if (!name)
        return NULL;
    for (int i = 0; i < g_tools_count; i++) {
        if (strcmp(g_tools[i]->name, name) == 0)
            return g_tools[i];
    }
    return NULL;
}

void tool_result_free(ToolResult *r) {
    if (!r)
        return;
    free(r->output);
    r->output = NULL;
}
