#!/usr/bin/env bash
set -euo pipefail

usage() {
  local cmd="${0##*/}"

  cat <<EOF
Usage:
  ${cmd} [options] [workspace]

Build and run the C agent against the official DeepSeek API.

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
  DEEPSEEK_API_KEY or API_KEY
  DEEPSEEK_MODEL_ID, DEEPSEEK_LLM_HOST, DEEPSEEK_LLM_PORT
  DEEPSEEK_LLM_PATH, DEEPSEEK_LLM_THINKING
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
  LLM_PROXY_TO=https://api.deepseek.com
  AGENT_ENV_FILE=/path/to/local/env/file

If project2/.agent.env exists, this script loads it before applying defaults.
EOF
}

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

port_open() {
  (exec 3<>"/dev/tcp/${LLM_HOST}/${LLM_PORT}") >/dev/null 2>&1
}

is_local_host() {
  case "$LLM_HOST" in
    127.0.0.1|localhost|0.0.0.0) return 0 ;;
    *) return 1 ;;
  esac
}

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

cleanup() {
  if [[ -n "$LLM_SERVICE_PID" ]]; then
    echo
    echo "[run-agent] stopping LLM service pid $LLM_SERVICE_PID"
    kill "$LLM_SERVICE_PID" >/dev/null 2>&1 || true
    wait "$LLM_SERVICE_PID" >/dev/null 2>&1 || true
  fi
}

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
    echo "[run-agent] caddy not found. Install Caddy or start your DeepSeek proxy manually." >&2
    return 1
  fi

  if [[ "$API_KEY" == "none" || -z "$API_KEY" ]]; then
    echo "[run-agent] warning: API_KEY is not set; real LLM requests will likely fail."
  fi

  echo "[run-agent] starting Caddy proxy: :${LLM_PORT} -> ${LLM_PROXY_TO}"
  echo "[run-agent] Caddy log: ${LLM_LOG}"
  CADDY_CONFIG="${CADDY_CONFIG:-/tmp/c-agent-deepseek-${LLM_PORT}.Caddyfile}"
  cat >"$CADDY_CONFIG" <<EOF_CADDY
:${LLM_PORT} {
  reverse_proxy ${LLM_PROXY_TO} {
    header_up Host ${LLM_PROXY_HOST}
  }
}
EOF_CADDY
  "$caddy_bin" run --config "$CADDY_CONFIG" --adapter caddyfile \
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

for arg in "$@"; do
  if [[ "$arg" == "-h" || "$arg" == "--help" ]]; then
    usage
    exit 0
  fi
done

SCRIPT_DIR="$(resolve_script_path)"
AGENT_ENV_FILE="${AGENT_ENV_FILE:-$SCRIPT_DIR/.agent.env}"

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

WORKSPACE="${WORKSPACE:-$PWD}"

if [[ ! -d "$WORKSPACE" ]]; then
  echo "run-agent: workspace is not a directory: $WORKSPACE" >&2
  exit 1
fi

WORKSPACE="$(cd -- "$WORKSPACE" && pwd -P)"

if is_system_workspace "$WORKSPACE"; then
  echo "run-agent: refusing to use a system directory as workspace: $WORKSPACE" >&2
  echo "run-agent: run this from a project directory under your home directory, or pass one explicitly." >&2
  exit 1
fi

export MODEL_ID="${DEEPSEEK_MODEL_ID:-deepseek-v4-flash}"
export LLM_HOST="${DEEPSEEK_LLM_HOST:-127.0.0.1}"
export LLM_PORT="${DEEPSEEK_LLM_PORT:-18081}"
export LLM_PATH="${DEEPSEEK_LLM_PATH:-/chat/completions}"
export LLM_THINKING="${DEEPSEEK_LLM_THINKING:-disabled}"
export API_KEY="${DEEPSEEK_API_KEY:-${API_KEY:-none}}"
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
export AGENT_LLM_MIN_INTERVAL_MS="${AGENT_LLM_MIN_INTERVAL_MS:-1500}"
export AGENT_BINARY="${AGENT_BINARY:-$SCRIPT_DIR/build/c-agent}"
export LLM_SERVICE="${LLM_SERVICE:-caddy}"
export CADDY_BIN="${CADDY_BIN:-}"
export LLM_PROXY_TO="${LLM_PROXY_TO:-https://api.deepseek.com}"
export LLM_PROXY_HOST="${LLM_PROXY_HOST:-api.deepseek.com}"
export LLM_LOG="${LLM_LOG:-/tmp/c-agent-deepseek-caddy-${LLM_PORT}.log}"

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

echo "[run-agent] building agent in $SCRIPT_DIR"
make -C "$SCRIPT_DIR"

ensure_llm_service

echo "[run-agent] workspace: $WORKSPACE"
echo "[run-agent] llm: ${MODEL_ID} at ${LLM_HOST}:${LLM_PORT}"
echo "[run-agent] llm path: ${LLM_PATH}"
echo "[run-agent] thinking: ${LLM_THINKING:-default}"
echo "[run-agent] session: ${AGENT_SESSION_MODE}${AGENT_SESSION_ID:+ ($AGENT_SESSION_ID)}"
echo "[run-agent] memory: ${AGENT_MEMORY}"
echo "[run-agent] subagent: ${AGENT_SUBAGENT}"
echo "[run-agent] discovery tools: ${AGENT_DISCOVERY_TOOLS}"
echo "[run-agent] line tools: ${AGENT_LINE_TOOLS}"
echo "[run-agent] delete tool: ${AGENT_DELETE_TOOL}"
echo "[run-agent] llm min interval: ${AGENT_LLM_MIN_INTERVAL_MS}ms"
echo

cd -- "$WORKSPACE"
set +e
"$AGENT_BINARY"
rc=$?
set -e
exit "$rc"
