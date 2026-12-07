#!/bin/sh
set -eu
umask 077

server_dir="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
set -a
. "$HOME/.config/voice-planner.env"
set +a

export PLANNER_REQUIRE_AUTH=1
export PLANNER_DATA_DIR="$HOME/voice-planner-data"
exec "$HOME/.venvs/voice-planner/bin/python" -m uvicorn main:app \
    --app-dir "$server_dir" --host "${IP:?}" --port "${PORT:?}" --no-access-log
