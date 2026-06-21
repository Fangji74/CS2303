/*
 * Workspace containment — see sandbox.h for the threat model.
 *
 * Why we use realpath(3) and not a string-level "does it contain ..":
 *
 *   - "foo/../../etc/passwd" passes a naive ".." check because the ".." is
 *     in the middle, but it still escapes after canonicalization.
 *   - A symlink can point anywhere without any ".." in the path string.
 *   - Even a perfectly innocent absolute path like "/tmp/agent/x" might
 *     not be inside the agent's workdir.
 *
 * realpath resolves symlinks and ".." against the actual filesystem, so by
 * the time we have its output we know exactly what file the kernel will
 * open. If that location is not under g_config.workdir, we refuse.
 *
 * Containment uses a prefix check followed by a separator check: the workdir
 * "/foo/bar" must not match the path "/foo/bar-evil" — they share the
 * "/foo/bar" prefix but live in different directories. We require either a
 * '/' or NUL immediately after the prefix.
 *
 * The "file does not exist yet" case (write target) gets the parent-dir
 * realpath treatment: the parent must exist and be inside; the leaf is
 * grafted on by string concatenation. We do NOT create the parent — that
 * keeps the security surface small (writes never silently mkdir into
 * paths the LLM has not explicitly arranged for).
 */
#include "tools/sandbox.h"

#include "config.h"
#include "util.h"

#include <ctype.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool within_workspace(const char *resolved) {
    const char *workdir = g_config.workdir;
    size_t n = strlen(workdir);
    return strncmp(resolved, workdir, n) == 0 && (resolved[n] == '/' || resolved[n] == '\0');
}

// relpath会追踪符号链接 给不涉及删除重命名的工具使用 同时增添了一些free
char *resolve_workspace_path(const char *rel_path) {
    if (!rel_path || !rel_path[0] || rel_path[0] == '/')
        return NULL;

    char *full = xasprintf("%s/%s", g_config.workdir, rel_path);

    char resolved[PATH_MAX];
    if (realpath(full, resolved)) {
        char *out = within_workspace(resolved) ? xstrdup(resolved) : NULL;
        free(full);
        return out;
    }

    /* Path does not exist yet — resolve the parent and graft the leaf back on. */
    char *parent = xstrdup(full);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) {
        free(parent);
        free(full);
        return NULL;
    }
    *slash = '\0';
    const char *leaf = slash + 1;

    char resolved_parent[PATH_MAX];
    if (!realpath(parent, resolved_parent)) {
        free(parent);
        free(full);
        return NULL;
    }
    if (!within_workspace(resolved_parent)) {
        free(parent);
        free(full);
        return NULL;
    }

    char *out = xasprintf("%s/%s", resolved_parent, leaf);
    free(parent);
    free(full);
    return out;
}

// 不追踪符号链接 给删除/重命名工具使用
char *resolve_workspace_path_no_follow(const char *rel_path) {
    if (!rel_path || !rel_path[0] || rel_path[0] == '/')
        return NULL;

    char *trimmed = xstrdup(rel_path);
    size_t trimmed_len = strlen(trimmed);
    // 删除末尾/
    while (trimmed_len > 0 && trimmed[trimmed_len - 1] == '/')
        trimmed[--trimmed_len] = '\0';
    // 拒绝.和..
    if (trimmed_len == 0 || strcmp(trimmed, ".") == 0 ||
        strcmp(trimmed, "..") == 0) {
        free(trimmed);
        return NULL;
    }

    char *full = xasprintf("%s/%s", g_config.workdir, trimmed);
    free(trimmed);
    // 提取父目录和最后一段
    char *parent = xstrdup(full);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) {
        free(parent);
        free(full);
        return NULL;
    }
    *slash = '\0';
    const char *leaf = slash + 1;
    if (!leaf[0] || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        free(parent);
        free(full);
        return NULL;
    }

    // 解析父目录符号链接
    char resolved_parent[PATH_MAX];
    if (!realpath(parent, resolved_parent)) {
        free(parent);
        free(full);
        return NULL;
    }
    if (!within_workspace(resolved_parent)) {
        free(parent);
        free(full);
        return NULL;
    }

    char *out = xasprintf("%s/%s", resolved_parent, leaf);
    free(parent);
    free(full);
    return out;
}

// 检测阻止危险shell命令 轻量shell tokenizer实现
typedef struct {
    char **items;
    int count;
    int cap;
} WordList;

static void words_init(WordList *words) {
    words->items = NULL;
    words->count = 0;
    words->cap = 0;
}

static void words_clear(WordList *words) {
    for (int i = 0; i < words->count; i++)
        free(words->items[i]);
    words->count = 0;
}

static void words_free(WordList *words) {
    words_clear(words);
    free(words->items);
    words->items = NULL;
    words->cap = 0;
}

static void words_add(WordList *words, const char *buf, size_t len) {
    if (len == 0)
        return;
    if (words->count == words->cap) {
        words->cap = words->cap ? words->cap * 2 : 8;
        words->items = xrealloc(words->items, (size_t)words->cap * sizeof(*words->items));
    }
    char *word = xmalloc(len + 1);
    memcpy(word, buf, len);
    word[len] = '\0';
    words->items[words->count++] = word;
}

static void wordbuf_add(char **buf, size_t *len, size_t *cap, char ch) {
    if (*len + 1 >= *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *buf = xrealloc(*buf, *cap);
    }
    (*buf)[(*len)++] = ch;
}

// 工具函数：解析路径的文件名
static const char *cmd_basename(const char *word) {
    const char *slash = strrchr(word, '/');
    return slash ? slash + 1 : word;
}

// 工具函数：检查是否为合法的标识符起始字符
static bool is_name_start(int ch) {
    return isalpha((unsigned char)ch) || ch == '_';
}

// 工具函数：检查是否为合法的标识符非起始字符
static bool is_name_char(int ch) {
    return isalnum((unsigned char)ch) || ch == '_';
}

// 工具函数：检查是否为合法的变量赋值语句
static bool is_assignment_word(const char *word) {
    if (!word || !is_name_start((unsigned char)word[0]))
        return false;
    const char *p = word + 1;
    while (*p && is_name_char((unsigned char)*p))
        p++;
    return *p == '=';
}

// 工具函数：检查是否有命令包装
static bool is_wrapper_command(const char *cmd) {
    return strcmp(cmd, "command") == 0 || strcmp(cmd, "builtin") == 0 ||
           strcmp(cmd, "exec") == 0 || strcmp(cmd, "nohup") == 0 ||
           strcmp(cmd, "time") == 0;
}

// 找到第一个真正执行的命令
static int command_index(char **words, int count) {
    int i = 0;
    // 跳过变量赋值
    while (i < count && is_assignment_word(words[i]))
        i++;

    for (;;) {
        if (i >= count)
            return -1;
        // 提取命令
        const char *cmd = cmd_basename(words[i]);
        // 跳过包装
        if (strcmp(cmd, "env") == 0) {
            i++;
            while (i < count && (is_assignment_word(words[i]) || words[i][0] == '-'))
                i++;
            continue;
        }
        if (strcmp(cmd, "sudo") == 0) {
            i++;
            while (i < count && words[i][0] == '-')
                i++;
            continue;
        }
        if (is_wrapper_command(cmd)) {
            i++;
            while (i < count && words[i][0] == '-')
                i++;
            continue;
        }
        return i;
    }
}

// 工具函数：检查是否含有通配符
static bool has_glob_metachar(const char *word) {
    return strpbrk(word, "*?[") != NULL;
}

// 工具函数：检查是否可能存在工作区外路径
static bool target_escapes_workspace_textually(const char *word) {
    return word[0] == '/' || strcmp(word, "..") == 0 ||
           strncmp(word, "../", 3) == 0 || strstr(word, "/../") != NULL ||
           strstr(word, "/..") != NULL;
}

// 工具函数：检查rm命令是否存在递归
static bool rm_option_is_recursive(const char *word) {
    if (strcmp(word, "--recursive") == 0)
        return true;
    if (word[0] != '-' || word[1] == '\0' || word[1] == '-')
        return false;
    for (const char *p = word + 1; *p; p++) {
        if (*p == 'r' || *p == 'R')
            return true;
    }
    return false;
}

// 检查rm命令的参数 拦截递归删除 根保护关闭 workspace逃逸路径 glob批量删除。
// 普通rm file.txt仍允许。
static char *inspect_rm_command(char **words, int count, int cmd_i) {
    bool after_double_dash = false;
    for (int i = cmd_i + 1; i < count; i++) {
        const char *word = words[i];
        if (!after_double_dash && strcmp(word, "--") == 0) {
            after_double_dash = true;
            continue;
        }
        if (!after_double_dash && word[0] == '-' && word[1] != '\0') {
            if (rm_option_is_recursive(word)) {
                return xasprintf(
                    "blocked unsafe command: recursive rm is not allowed (%s)",
                    word);
            }
            if (strcmp(word, "--no-preserve-root") == 0) {
                return xstrdup(
                    "blocked unsafe command: rm --no-preserve-root is not allowed");
            }
            continue;
        }
        if (target_escapes_workspace_textually(word)) {
            return xasprintf(
                "blocked unsafe command: rm target escapes the workspace (%s)",
                word);
        }
        if (has_glob_metachar(word)) {
            return xasprintf(
                "blocked unsafe command: rm glob target is not allowed (%s)",
                word);
        }
    }
    return NULL;
}

static char *sandbox_reject_words(char **words, int count, int depth);
static char *sandbox_reject_command_depth(const char *command, int depth);

// 识别会继续解释字符串命令的shell程序
static bool is_shell_command(const char *cmd) {
    return strcmp(cmd, "sh") == 0 || strcmp(cmd, "bash") == 0 ||
           strcmp(cmd, "dash") == 0 || strcmp(cmd, "zsh") == 0 ||
           strcmp(cmd, "ksh") == 0;
}

// 对sh/bash/... -c "..." 的子命令递归运行同一套危险命令检查 避免通过嵌套shell绕过检查
static char *inspect_shell_c(char **words, int count, int cmd_i, int depth) {
    if (depth <= 0)
        return xstrdup("blocked unsafe command: nested shell command too deep");
    for (int i = cmd_i + 1; i < count; i++) {
        const char *word = words[i];
        if (strcmp(word, "-c") == 0) {
            if (i + 1 < count)
                return sandbox_reject_command_depth(words[i + 1], depth);
            return NULL;
        }
        if (strncmp(word, "-c", 2) == 0 && word[2] != '\0')
            return sandbox_reject_command_depth(word + 2, depth);
    }
    return NULL;
}

// 拒绝find -delete类型命令
static char *inspect_find_command(char **words, int count, int cmd_i) {
    for (int i = cmd_i + 1; i < count; i++) {
        if (strcmp(words[i], "-delete") == 0)
            return xstrdup("blocked unsafe command: find -delete is not allowed");
    }
    return NULL;
}

// 拒绝明显的破坏系统命令
static char *inspect_system_command(const char *cmd) {
    if (strncmp(cmd, "mkfs", 4) == 0)
        return xasprintf("blocked unsafe command: %s is not allowed", cmd);
    if (strcmp(cmd, "shutdown") == 0 || strcmp(cmd, "reboot") == 0 ||
        strcmp(cmd, "poweroff") == 0 || strcmp(cmd, "halt") == 0)
        return xasprintf("blocked unsafe command: %s is not allowed", cmd);
    return NULL;
}

// 检查已经分词好的命令片段
static char *sandbox_reject_words(char **words, int count, int depth) {
    if (count == 0)
        return NULL;

    int cmd_i = command_index(words, count);
    if (cmd_i < 0)
        return NULL;

    const char *cmd = cmd_basename(words[cmd_i]);
    if (strcmp(cmd, "rm") == 0)
        return inspect_rm_command(words, count, cmd_i);
    if (strcmp(cmd, "find") == 0)
        return inspect_find_command(words, count, cmd_i);
    if (is_shell_command(cmd))
        return inspect_shell_c(words, count, cmd_i, depth - 1);
    return inspect_system_command(cmd);
}

static char *inspect_current_words(WordList *words, int depth) {
    char *err = sandbox_reject_words(words->items, words->count, depth);
    words_clear(words);
    return err;
}

// 核心检查函数
static char *sandbox_reject_command_depth(const char *command, int depth) {
    if (!command)
        return xstrdup("missing command");
    if (depth <= 0)
        return xstrdup("blocked unsafe command: nested shell command too deep");

    enum { QUOTE_NONE, QUOTE_SINGLE, QUOTE_DOUBLE } quote = QUOTE_NONE;
    WordList words;
    words_init(&words);
    char *buf = NULL;
    size_t len = 0, cap = 0;

    for (const char *p = command; *p; p++) {
        char ch = *p;
        if (quote == QUOTE_SINGLE) {
            if (ch == '\'')
                quote = QUOTE_NONE;
            else
                wordbuf_add(&buf, &len, &cap, ch);
            continue;
        }
        if (quote == QUOTE_DOUBLE) {
            if (ch == '"') {
                quote = QUOTE_NONE;
            } else if (ch == '\\' && p[1]) {
                wordbuf_add(&buf, &len, &cap, *++p);
            } else {
                wordbuf_add(&buf, &len, &cap, ch);
            }
            continue;
        }

        if (ch == '\'') {
            quote = QUOTE_SINGLE;
            continue;
        }
        if (ch == '"') {
            quote = QUOTE_DOUBLE;
            continue;
        }
        if (ch == '\\' && p[1]) {
            wordbuf_add(&buf, &len, &cap, *++p);
            continue;
        }
        if (isspace((unsigned char)ch) || ch == ';' || ch == '|' ||
            ch == '&' || ch == '(' || ch == ')') {
            words_add(&words, buf ? buf : "", len);
            len = 0;
            if (ch == ';' || ch == '|' || ch == '&' || ch == '\n' ||
                ch == '(' || ch == ')') {
                char *err = inspect_current_words(&words, depth);
                if (err) {
                    free(buf);
                    words_free(&words);
                    return err;
                }
                if ((ch == '|' || ch == '&') && p[1] == ch)
                    p++;
            }
            continue;
        }
        wordbuf_add(&buf, &len, &cap, ch);
    }

    words_add(&words, buf ? buf : "", len);
    free(buf);
    char *err = inspect_current_words(&words, depth);
    words_free(&words);
    return err;
}

// 外部调用函数
char *sandbox_reject_unsafe_command(const char *command) {
    return sandbox_reject_command_depth(command, 4); // 嵌套递归深度设为4避免太复杂的命令
}
