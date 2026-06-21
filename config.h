#ifndef CONFIG_H
#define CONFIG_H

#include <limits.h>

/*
 * Process-wide runtime configuration, derived once from environment variables.
 */
typedef struct {
  char model[128];
  char llm_host[256];
  char llm_path[128];
  char llm_thinking[32];
  char api_key[256];
  int llm_port;
  int llm_min_interval_ms;
  int agent_max_llm_calls;
  int agent_max_total_tokens;
  int agent_max_turns; // 最大对话轮数 最大20轮
  char workdir[PATH_MAX];
  char usage_path[PATH_MAX];
  int max_tokens;
  int context_window;
  float offload_threshold;
  float summary_threshold;
  char session_mode[32];
  char session_id[128];
  int memory_enabled;
  int subagent_enabled;
  int subagent_depth;
  int read_only_tools;
  int discovery_tools_enabled;
  int line_tools_enabled;
  int delete_tool_enabled;
  int skills_enabled;
  char skills_dir[PATH_MAX];
  char agent_binary[PATH_MAX];
} AgentConfig;

extern AgentConfig g_config;

void config_init(void);

#endif
