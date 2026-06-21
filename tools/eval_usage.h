#ifndef TOOLS_EVAL_USAGE_H
#define TOOLS_EVAL_USAGE_H

#include "cJSON.h"

#include <stdbool.h>

void eval_usage_add_llm_response(const char *session_id, const char *kind,
                                 long prompt_tokens, long completion_tokens,
                                 long total_tokens);
void eval_usage_add_subagent_result(const char *session_id, bool ok,
                                    bool timed_out, long elapsed_ms,
                                    const cJSON *usage);

#endif /* TOOLS_EVAL_USAGE_H */
