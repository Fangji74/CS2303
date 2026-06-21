#!/usr/bin/env bash
set -euo pipefail

# 打印脚本用法和可配置环境变量
usage() {
  local cmd="${0##*/}"

  cat <<EOF
Usage:
  ${cmd} [options] [workspace]

Build and run the C agent.

If workspace is omitted, the current directory is used as the agent workspace.
The workspace controls which files read_file/write_file/edit_file may access.

Options:
  --new              Start a fresh workspace-bound session (default).
  --resume          Resume the latest session for this workspace.
  --resume=ID       Resume a specific session id for this workspace.
  --no-session      Disable session logging and snapshots.
  --list-sessions   List sessions for this workspace and exit.

Common examples:
  ${cmd}
  ${cmd} --resume
  ${cmd} /home/foggy/cs2310/project1

Environment variables may override defaults:
  MODEL_ID, LLM_HOST, LLM_PORT, API_KEY
  CONTEXT_WINDOW, OFFLOAD_THRESHOLD, SUMMARY_THRESHOLD, MAX_TOKENS
  AGENT_SESSION_MODE=new|resume|off
  AGENT_SESSION_ID=session-id
  AGENT_MEMORY=0|1
  AGENT_SUBAGENT=0|1
  AGENT_DISCOVERY_TOOLS=0|1
  AGENT_LINE_TOOLS=0|1
  AGENT_DELETE_TOOL=0|1
  AGENT_LLM_MIN_INTERVAL_MS=milliseconds
  LLM_SERVICE=auto|caddy|none
  CADDY_BIN=/path/to/caddy
  LLM_PROXY_TO=https://models.sjtu.edu.cn
  AGENT_ENV_FILE=/path/to/local/env/file

If project2/.agent.env exists, this script loads it before applying defaults.
EOF
}

# 解析脚本真实所在目录 兼容脚本本身是symlink的情况
resolve_script_path() {
  local source="${BASH_SOURCE[0]}"
  local dir
  while [[ -L "$source" ]]; do
    dir="$(cd -- "$(dirname -- "$source")" && pwd -P)"
    source="$(readlink "$source")"
    [[ "$source" == /* ]] || source="$dir/$source"
  done
  cd -- "$(dirname -- "$source")" && pwd -P
}

# 拒绝把系统目录当成workspace 避免agent工具误操作系统路径
is_system_workspace() {
  case "$1" in
    /|/bin|/bin/*|/boot|/boot/*|/dev|/dev/*|/etc|/etc/*|/lib|/lib/*|/lib64|/lib64/*|/opt|/opt/*|/proc|/proc/*|/run|/run/*|/sbin|/sbin/*|/snap|/snap/*|/sys|/sys/*|/usr|/usr/*|/var|/var/*)
      return 0
      ;;
    *)
      return 1
      ;;
  esac
}

# 检查当前LLM_HOST:LLM_PORT是否已经有服务监听
port_open() {
  (exec 3<>"/dev/tcp/${LLM_HOST}/${LLM_PORT}") >/dev/null 2>&1
}

# 判断LLM服务地址是否是本机 只有本机端口才尝试自动启动Caddy
is_local_host() {
  case "$LLM_HOST" in
    127.0.0.1|localhost|0.0.0.0) return 0 ;;
    *) return 1 ;;
  esac
}

# 查找可用的caddy命令 支持用户通过CADDY_BIN显式指定
find_caddy_bin() {
  if [[ -n "${CADDY_BIN:-}" ]]; then
    if [[ -x "$CADDY_BIN" ]]; then
      printf '%s\n' "$CADDY_BIN"
      return 0
    fi
    echo "[run-agent] CADDY_BIN is not executable: $CADDY_BIN" >&2
    return 1
  fi

  local caddy_bin
  caddy_bin="$(command -v caddy || true)"
  if [[ -z "$caddy_bin" ]]; then
    return 1
  fi

  local caddy_target
  caddy_target="$(readlink -f "$caddy_bin" 2>/dev/null || printf '%s\n' "$caddy_bin")"
  if [[ "$caddy_target" == "/usr/bin/snap" && -x "/snap/caddy/current/usr/bin/caddy" ]]; then
    echo "[run-agent] using /snap/caddy/current/usr/bin/caddy to bypass the root-only snap wrapper" >&2
    printf '%s\n' "/snap/caddy/current/usr/bin/caddy"
    return 0
  fi

  printf '%s\n' "$caddy_bin"
}

LLM_SERVICE_PID=""

# 脚本退出时关闭本脚本启动的LLM代理服务
cleanup() {
  if [[ -n "$LLM_SERVICE_PID" ]]; then
    echo
    echo "[run-agent] stopping LLM service pid $LLM_SERVICE_PID"
    kill "$LLM_SERVICE_PID" >/dev/null 2>&1 || true
    wait "$LLM_SERVICE_PID" >/dev/null 2>&1 || true
  fi
}

# 启动Caddy反向代理 将本地端口转发到模型服务
start_caddy_proxy() {
  if port_open; then
    echo "[run-agent] LLM service already listening at ${LLM_HOST}:${LLM_PORT}"
    return 0
  fi

  if ! is_local_host; then
    echo "[run-agent] LLM_HOST is not local (${LLM_HOST}); not starting Caddy" >&2
    return 1
  fi

  local caddy_bin
  if ! caddy_bin="$(find_caddy_bin)"; then
    echo "[run-agent] caddy not found. Install Caddy or start your LLM service manually." >&2
    echo "[run-agent] expected command from the handout:" >&2
    echo "  caddy reverse-proxy --from :${LLM_PORT} --to ${LLM_PROXY_TO}" >&2
    return 1
  fi

  if [[ "$API_KEY" == "none" || -z "$API_KEY" ]]; then
    echo "[run-agent] warning: API_KEY is not set; real LLM requests will likely fail."
  fi

  echo "[run-agent] starting Caddy proxy: :${LLM_PORT} -> ${LLM_PROXY_TO}"
  echo "[run-agent] Caddy log: ${LLM_LOG}"
  "$caddy_bin" reverse-proxy --from ":${LLM_PORT}" --to "$LLM_PROXY_TO" \
    >"$LLM_LOG" 2>&1 &
  LLM_SERVICE_PID=$!
  trap cleanup EXIT

  for _ in {1..50}; do
    if port_open; then
      echo "[run-agent] LLM service is ready at ${LLM_HOST}:${LLM_PORT}"
      return 0
    fi
    if ! kill -0 "$LLM_SERVICE_PID" >/dev/null 2>&1; then
      echo "[run-agent] Caddy exited before becoming ready. Last log lines:" >&2
      tail -n 20 "$LLM_LOG" >&2 || true
      return 1
    fi
    sleep 0.1
  done

  echo "[run-agent] timed out waiting for Caddy. Last log lines:" >&2
  tail -n 20 "$LLM_LOG" >&2 || true
  return 1
}

# 根据LLM_SERVICE策略确认模型服务是否可用
ensure_llm_service() {
  case "$LLM_SERVICE" in
    auto)
      if port_open; then
        echo "[run-agent] LLM service already listening at ${LLM_HOST}:${LLM_PORT}"
      else
        start_caddy_proxy
      fi
      ;;
    caddy)
      start_caddy_proxy
      ;;
    none)
      echo "[run-agent] LLM service auto-start disabled"
      ;;
    *)
      echo "[run-agent] invalid LLM_SERVICE=${LLM_SERVICE}; expected auto, caddy, or none" >&2
      return 2
      ;;
  esac
}

# 提前处理-h/--help 这样还没加载env也能直接看帮助
for arg in "$@"; do
  if [[ "$arg" == "-h" || "$arg" == "--help" ]]; then
    usage
    exit 0
  fi
done

SCRIPT_DIR="$(resolve_script_path)"
AGENT_ENV_FILE="${AGENT_ENV_FILE:-$SCRIPT_DIR/.agent.env}"

# 加载本地环境配置文件 常用于保存API_KEY和本机默认配置
if [[ -f "$AGENT_ENV_FILE" ]]; then
  echo "[run-agent] loading env from $AGENT_ENV_FILE"
  set -a
  source "$AGENT_ENV_FILE"
  set +a
fi

SESSION_MODE_OPT=""
SESSION_ID_OPT=""
LIST_SESSIONS=0
WORKSPACE=""

# 解析命令行参数 session选项会覆盖环境变量默认值
while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    --new)
      SESSION_MODE_OPT="new"
      shift
      ;;
    --resume)
      SESSION_MODE_OPT="resume"
      shift
      ;;
    --resume=*)
      SESSION_MODE_OPT="resume"
      SESSION_ID_OPT="${1#--resume=}"
      if [[ -z "$SESSION_ID_OPT" ]]; then
        echo "run-agent: --resume=ID requires a non-empty ID" >&2
        exit 2
      fi
      shift
      ;;
    --no-session)
      SESSION_MODE_OPT="off"
      shift
      ;;
    --list-sessions)
      LIST_SESSIONS=1
      shift
      ;;
    -*)
      echo "run-agent: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      if [[ -n "$WORKSPACE" ]]; then
        echo "run-agent: multiple workspace arguments" >&2
        usage >&2
        exit 2
      fi
      WORKSPACE="$1"
      shift
      ;;
  esac
done

# 没有显式workspace时 默认使用当前目录
WORKSPACE="${WORKSPACE:-$PWD}"

if [[ ! -d "$WORKSPACE" ]]; then
  echo "run-agent: workspace is not a directory: $WORKSPACE" >&2
  exit 1
fi

# 规范化workspace路径 并拒绝危险的系统目录
WORKSPACE="$(cd -- "$WORKSPACE" && pwd -P)"

if is_system_workspace "$WORKSPACE"; then
  echo "run-agent: refusing to use a system directory as workspace: $WORKSPACE" >&2
  echo "run-agent: run this from a project directory under your home directory, or pass one explicitly." >&2
  exit 1
fi

# 设置模型、上下文、session和工具开关的默认环境变量
export MODEL_ID="${MODEL_ID:-qwen3coder}"
export LLM_HOST="${LLM_HOST:-127.0.0.1}"
export LLM_PORT="${LLM_PORT:-18080}"
export API_KEY="${API_KEY:-none}"
export MAX_TOKENS="${MAX_TOKENS:-8000}"
export CONTEXT_WINDOW="${CONTEXT_WINDOW:-32000}"
export OFFLOAD_THRESHOLD="${OFFLOAD_THRESHOLD:-0.8}"
export SUMMARY_THRESHOLD="${SUMMARY_THRESHOLD:-0.9}"
export AGENT_SESSION_MODE="${SESSION_MODE_OPT:-${AGENT_SESSION_MODE:-new}}"
export AGENT_SESSION_ID="${SESSION_ID_OPT:-${AGENT_SESSION_ID:-}}"
export AGENT_MEMORY="${AGENT_MEMORY:-1}"
export AGENT_SUBAGENT="${AGENT_SUBAGENT:-1}"
export AGENT_SUBAGENT_DEPTH="${AGENT_SUBAGENT_DEPTH:-0}"
export AGENT_DISCOVERY_TOOLS="${AGENT_DISCOVERY_TOOLS:-1}"
export AGENT_LINE_TOOLS="${AGENT_LINE_TOOLS:-1}"
export AGENT_DELETE_TOOL="${AGENT_DELETE_TOOL:-1}"
export AGENT_SKILLS="${AGENT_SKILLS:-1}"
export AGENT_LLM_MIN_INTERVAL_MS="${AGENT_LLM_MIN_INTERVAL_MS:-1500}"
export AGENT_BINARY="${AGENT_BINARY:-$SCRIPT_DIR/build/c-agent}"
export LLM_SERVICE="${LLM_SERVICE:-auto}"
export CADDY_BIN="${CADDY_BIN:-}"
export LLM_PROXY_TO="${LLM_PROXY_TO:-https://models.sjtu.edu.cn}"
export LLM_LOG="${LLM_LOG:-/tmp/c-agent-caddy-${LLM_PORT}.log}"

# 只列出当前workspace的session 不启动agent
if [[ "$LIST_SESSIONS" == "1" ]]; then
  SESSIONS_DIR="$WORKSPACE/.agent/sessions"
  if [[ ! -d "$SESSIONS_DIR" ]]; then
    echo "[run-agent] no sessions for $WORKSPACE"
    exit 0
  fi

  CURRENT_ID=""
  if [[ -f "$SESSIONS_DIR/current.json" ]]; then
    CURRENT_ID="$(python3 - "$SESSIONS_DIR/current.json" <<'PY' 2>/dev/null || true
import json, sys
with open(sys.argv[1], encoding="utf-8") as fh:
    print(json.load(fh).get("session_id", ""))
PY
)"
  fi

  echo "[run-agent] sessions for $WORKSPACE"
  for path in "$SESSIONS_DIR"/*; do
    [[ -d "$path" ]] || continue
    id="$(basename "$path")"
    if [[ "$id" == "$CURRENT_ID" ]]; then
      printf '  %s  (current)\n' "$id"
    else
      printf '  %s\n' "$id"
    fi
  done
  exit 0
fi

# 每次启动前先构建 确保运行的是最新代码
echo "[run-agent] building agent in $SCRIPT_DIR"
make -C "$SCRIPT_DIR"

# 确认LLM服务可用 必要时自动启动Caddy
ensure_llm_service

# 打印本次运行的关键配置
echo "[run-agent] workspace: $WORKSPACE"
echo "[run-agent] llm: ${MODEL_ID} at ${LLM_HOST}:${LLM_PORT}"
echo "[run-agent] session: ${AGENT_SESSION_MODE}${AGENT_SESSION_ID:+ ($AGENT_SESSION_ID)}"
echo "[run-agent] memory: ${AGENT_MEMORY}"
echo "[run-agent] subagent: ${AGENT_SUBAGENT}"
echo "[run-agent] discovery tools: ${AGENT_DISCOVERY_TOOLS}"
echo "[run-agent] line tools: ${AGENT_LINE_TOOLS}"
echo "[run-agent] delete tool: ${AGENT_DELETE_TOOL}"
echo "[run-agent] skills: ${AGENT_SKILLS}"
echo "[run-agent] llm min interval: ${AGENT_LLM_MIN_INTERVAL_MS}ms"
echo

# 切到workspace后启动agent 这样相对路径都以workspace为根
cd -- "$WORKSPACE"
set +e
"$AGENT_BINARY"
rc=$?
set -e
# 保留agent自身退出码 方便脚本调用者判断成功失败
exit "$rc"
