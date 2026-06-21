#include "config.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

AgentConfig g_config;

static void copy_env_string(char *dst, size_t cap, const char *name,
                            const char *fallback) {
  const char *value = getenv(name);
  snprintf(dst, cap, "%s", (value && value[0]) ? value : fallback);
}

static int parse_env_int(const char *name, int fallback, int min_value,
                         int max_value) {
  const char *value = getenv(name);
  if (!value || !value[0])
    return fallback;
  errno = 0;
  char *end = NULL;
  long parsed = strtol(value, &end, 10);
  if (errno != 0 || end == value || *end != '\0' || parsed < min_value ||
      parsed > max_value) {
    fprintf(stderr, "[config] warning: invalid %s=%s, using %d\n", name, value,
            fallback);
    return fallback;
  }
  return (int)parsed;
}

static float parse_env_float(const char *name, float fallback, float min_value,
                             float max_value) {
  const char *value = getenv(name);
  if (!value || !value[0])
    return fallback;
  errno = 0;
  char *end = NULL;
  float parsed = strtof(value, &end);
  if (errno != 0 || end == value || *end != '\0' || parsed < min_value ||
      parsed > max_value) {
    fprintf(stderr, "[config] warning: invalid %s=%s, using %.2f\n", name,
            value, fallback);
    return fallback;
  }
  return parsed;
}

void config_init(void) {
  copy_env_string(g_config.model, sizeof(g_config.model), "MODEL_ID",
                  "qwen3coder");
  copy_env_string(g_config.llm_host, sizeof(g_config.llm_host), "LLM_HOST",
                  "127.0.0.1");
  copy_env_string(g_config.llm_path, sizeof(g_config.llm_path), "LLM_PATH",
                  "/api/v1/chat/completions");
  copy_env_string(g_config.llm_thinking, sizeof(g_config.llm_thinking),
                  "LLM_THINKING", "");
  copy_env_string(g_config.api_key, sizeof(g_config.api_key), "API_KEY",
                  "none");

  g_config.llm_port = parse_env_int("LLM_PORT", 18080, 1, 65535);
  g_config.llm_min_interval_ms =
      parse_env_int("AGENT_LLM_MIN_INTERVAL_MS", 0, 0, 600000);
  g_config.agent_max_llm_calls =
      parse_env_int("AGENT_MAX_LLM_CALLS", 0, 0, INT_MAX);
  g_config.agent_max_total_tokens =
      parse_env_int("AGENT_MAX_TOTAL_TOKENS", 0, 0, INT_MAX);
  g_config.agent_max_turns =
      parse_env_int("AGENT_MAX_TURNS", 0, 0, INT_MAX);
  copy_env_string(g_config.usage_path, sizeof(g_config.usage_path),
                  "AGENT_USAGE_PATH", "");
  g_config.max_tokens = parse_env_int("MAX_TOKENS", 8000, 1, INT_MAX);
  g_config.context_window =
      parse_env_int("CONTEXT_WINDOW", 32000, 1, INT_MAX);
  g_config.offload_threshold =
      parse_env_float("OFFLOAD_THRESHOLD", 0.80f, 0.0f, 1.0f);
  g_config.summary_threshold =
      parse_env_float("SUMMARY_THRESHOLD", 0.90f, 0.0f, 1.0f);
  copy_env_string(g_config.session_mode, sizeof(g_config.session_mode),
                  "AGENT_SESSION_MODE", "off");
  copy_env_string(g_config.session_id, sizeof(g_config.session_id),
                  "AGENT_SESSION_ID", "");
  g_config.memory_enabled = parse_env_int("AGENT_MEMORY", 0, 0, 1);
  g_config.subagent_enabled = parse_env_int("AGENT_SUBAGENT", 0, 0, 1);
  g_config.subagent_depth = parse_env_int("AGENT_SUBAGENT_DEPTH", 0, 0, 8);
  g_config.read_only_tools = parse_env_int("AGENT_READ_ONLY_TOOLS", 0, 0, 1);
  g_config.discovery_tools_enabled =
      parse_env_int("AGENT_DISCOVERY_TOOLS", 0, 0, 1);
  g_config.line_tools_enabled = parse_env_int("AGENT_LINE_TOOLS", 0, 0, 1);
  g_config.delete_tool_enabled = parse_env_int("AGENT_DELETE_TOOL", 0, 0, 1);
  g_config.skills_enabled = parse_env_int("AGENT_SKILLS", 0, 0, 1);
  copy_env_string(g_config.skills_dir, sizeof(g_config.skills_dir),
                  "AGENT_SKILLS_DIR", "");
  copy_env_string(g_config.agent_binary, sizeof(g_config.agent_binary),
                  "AGENT_BINARY", "");

  /* Canonicalize so tools and logs see the same path shape. */
  if (!realpath(".", g_config.workdir)) {
    if (!getcwd(g_config.workdir, sizeof(g_config.workdir))) {
      perror("getcwd");
      exit(1);
    }
  }
}
