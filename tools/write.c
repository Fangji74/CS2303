#include "tools/tools.h"

#include "tools/sandbox.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WRITE_FILE_SCHEMA                                                      \
  "{\"type\":\"object\",\"properties\":{"                                    \
  "\"path\":{\"type\":\"string\",\"description\":\"Relative path inside the workspace\"}," \
  "\"content\":{\"type\":\"string\",\"description\":\"Full file contents to write\"}" \
  "},\"required\":[\"path\",\"content\"]}"

static ToolResult tool_write_file(cJSON *args) {
  const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(args, "path"));
  const char *content =
      cJSON_GetStringValue(cJSON_GetObjectItem(args, "content"));
  if (!path)
    return (ToolResult){.ok = false, .output = xstrdup("missing 'path' argument")};
  if (!content)
    return (ToolResult){.ok = false,
                        .output = xstrdup("missing 'content' argument")};

  char *resolved = resolve_workspace_path(path);
  if (!resolved) {
    return (ToolResult){
        .ok = false,
        .output = xasprintf("path rejected: %s is outside the workspace or invalid", path),
    };
  }

  FILE *fp = fopen(resolved, "wb");
  if (!fp) {
    int e = errno;
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("write_file: %s: %s", path, strerror(e))};
  }

  size_t len = strlen(content);
  size_t written = fwrite(content, 1, len, fp);
  if (written != len || fclose(fp) != 0) {
    int e = errno;
    free(resolved);
    return (ToolResult){.ok = false,
                        .output = xasprintf("write_file: %s: %s", path, strerror(e))};
  }

  free(resolved);
  return (ToolResult){.ok = true,
                      .output = xasprintf("wrote %zu bytes to %s", len, path)};
}

ToolDef write_file_def = {
    .name = "write_file",
    .desc = "Replace a workspace-relative file with the provided content.",
    .param_schema = WRITE_FILE_SCHEMA,
    .exec = tool_write_file,
    .read_only = false,
};
