#ifndef SESSION_H
#define SESSION_H

#include "agent/llm_client.h"
#include "context/context.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct Session Session;

Session *session_open(Context *ctx, char *err, size_t err_cap);
void session_close(Session *session, const Context *ctx, const char *status);
void session_save_snapshot(Session *session, const Context *ctx);
const char *session_get_id(const Session *session);
const char *session_current_id(void);

void session_log_task_start(Session *session, const char *prompt);
void session_log_task_end(Session *session, bool ok, const char *reason);
void session_log_message(Session *session, const char *msg_json);
void session_log_llm_usage(Session *session, const char *kind,
                           const LLMResponse *response);
void session_log_llm_error(Session *session, const char *kind, int turn,
                           const char *error);
int session_process_llm_calls(void);
long session_process_prompt_tokens(void);
long session_process_completion_tokens(void);
long session_process_total_tokens(void);
void session_write_process_usage(const char *path, const char *role,
                                 bool budget_exceeded,
                                 const char *budget_reason);
void session_log_tool_round(Session *session, LLMToolCall calls[], int count);
void session_log_context_policy(const char *name, int before_tokens,
                                int after_tokens);

#endif /* SESSION_H */
