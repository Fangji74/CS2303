#include "agent/agent.h"
#include "config.h"
#include "tools/tools.h"
#include "ui/ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INPUT_BUF 4096

int main(void) {
  config_init();
  tools_init(); // 注册工具
  ui_init();
  ui_start();
  ui_banner();

  Agent *a = agent_create();
  if (!a) {
    fprintf(stderr, "agent_create failed\n");
    ui_stop();
    return 1;
  }

  char input[INPUT_BUF];
  int rc = 0;

  // REPL 主循环
  for (;;) {
    ui_prompt();
    if (!fgets(input, sizeof(input), stdin))
      break;

    size_t len = strlen(input);
    if (len > 0 && input[len - 1] == '\n')
      input[--len] = '\0';
    if (len > 0 && input[len - 1] == '\r')
      input[--len] = '\0';

    // 接收 exit quit q 作为退出命令
    if (strcmp(input, "exit") == 0 || strcmp(input, "quit") == 0 ||
        strcmp(input, "q") == 0)
      break;
    if (input[0] == '\0')
      continue;

    const char *reply = agent_chat(a, input);
    ui_idle();
    if (reply) {
      printf("%s\n", reply);
      fflush(stdout);
    } else {
      ui_error("agent_chat failed");
      rc = 1;
    }
  }

  agent_free(a);
  ui_stop();
  return rc;
}
