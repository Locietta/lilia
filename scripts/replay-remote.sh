#!/usr/bin/env bash
# Runs `lilia replay` from the remote test tree (pixi run test-remote-linux
# builds it) with the live config and secrets, so API keys never leave the
# host. Usage: replay-remote.sh <log.jsonl relative to the repo> [persona.md]
# LILIA_REPLAY_CONFIG selects another config (e.g. a different chat model).
set -euo pipefail
tree="$HOME/.cache/lilia-ci/worktrees/normal"
binary=$(find "$tree"/build/linux/x86_64 -maxdepth 2 -type f -name lilia -printf '%T@ %p\n' | sort -nr | head -1 | cut -d' ' -f2-)
if [ -z "$binary" ]; then
    echo "replay-remote: no lilia binary found under $tree/build/linux/x86_64" >&2
    exit 1
fi
log=$(mktemp "${TMPDIR:-/tmp}/lilia-replay.XXXXXX.log")
trap 'rm -f "$log"' EXIT
set -a
. "$HOME/.config/lilia/secrets.env"
set +a
args=(replay "$tree/$1" --config "${LILIA_REPLAY_CONFIG:-$HOME/.config/lilia/config.json}")
[ -n "${2:-}" ] && args+=(--persona "$tree/$2")
"$binary" "${args[@]}" 2>"$log"
echo "--- model calls:"
(grep -E "call for|failed|warn" "$log" || true) | sed -E 's/^<[0-9]>//' | tail -40
