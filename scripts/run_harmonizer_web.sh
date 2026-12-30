#!/bin/zsh

set -euo pipefail

cd "${0:A:h:h}"

port="${HARMONIZER_WEB_PORT:-8794}"
watch="${HARMONIZER_WEB_WATCH:-1}"
binary="./build-backend-lab/harmonizer_web"
sources=(
  harmonizer_web.cpp
  harmonizer_rubberband_engine.hpp
  audio_stream_stop.hpp
  collier_effects.hpp
  input_channel_mix.hpp
  midi_voice_engine.hpp
  CMakeLists.txt
  scripts/build_backend_lab.sh
  backends/*.cpp
  backends/*.hpp
)
watcher="./watch_files_macos"
app_pid=""
watcher_pid=""
watch_fd=""
event_pipe="${TMPDIR:-/tmp}/harmonizer-web-watch.$$"

stop_app() {
  if [[ -n "$app_pid" ]] && kill -0 "$app_pid" 2>/dev/null; then
    kill "$app_pid" 2>/dev/null || true
    wait "$app_pid" 2>/dev/null || true
  fi
  app_pid=""
}

stop_watcher() {
  if [[ -n "${watch_fd:-}" ]]; then
    exec {watch_fd}<&- 2>/dev/null || true
    watch_fd=""
  fi
  if [[ -n "$watcher_pid" ]] && kill -0 "$watcher_pid" 2>/dev/null; then
    kill "$watcher_pid" 2>/dev/null || true
    wait "$watcher_pid" 2>/dev/null || true
  fi
  watcher_pid=""
  rm -f "$event_pipe"
}

start_watcher() {
  stop_watcher
  rm -f "$event_pipe"
  mkfifo "$event_pipe"
  "$watcher" "${sources[@]}" > "$event_pipe" &
  watcher_pid=$!
  exec {watch_fd}<"$event_pipe"
  rm -f "$event_pipe"
}

cleanup() {
  stop_watcher
  stop_app
  exit 0
}

binary_stamp() {
  stat -f '%N %m' ./build-backend-lab/harmonizer_web* 2>/dev/null || true
}

build_and_restart() {
  local before="$(binary_stamp)"
  printf "\n[%s] rebuilding harmonizer backends\n" "$(date '+%H:%M:%S')"
  if ! ./scripts/build_backend_lab.sh; then
    echo "build failed; keeping the current server process"
    return 1
  fi

  if [[ -n "$app_pid" ]] && kill -0 "$app_pid" 2>/dev/null; then
    if [[ "$(binary_stamp)" == "$before" ]]; then
      echo "nothing changed in the engine; keeping the current server process"
      return 0
    fi
    # The browser can switch pitch shifters, which replaces the process in
    # place. Restart whichever one is running now.
    local running="$(ps -o comm= -p "$app_pid")"
    [[ -x "$running" && "${running:t}" == harmonizer_web* ]] && binary="$running"
  fi

  stop_app
  printf "[%s] launching %s --port %s\n" "$(date '+%H:%M:%S')" "$binary" "$port"
  "$binary" --port "$port" &
  app_pid=$!
}

if [[ "$watch" == "0" || "$watch" == "false" ]]; then
  ./scripts/build_backend_lab.sh
  exec "$binary" --port "$port"
fi

trap 'cleanup' INT TERM EXIT

make watch_files_macos
echo "live mode: saving web/index.html refreshes the open page; saving native code rebuilds and restarts"
start_watcher
build_and_restart || true

while true; do
  if IFS= read -r _event <&$watch_fd; then
    # A failed build must not end the watcher; the next save tries again.
    build_and_restart || true
  else
    echo "file-event watcher exited; restarting watcher in 1 second"
    sleep 1
    start_watcher
  fi
done
