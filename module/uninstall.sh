#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2025-2026 jjh138792
# MirageForge: https://github.com/jjh138792/MirageForge

kill_pid_if_daemon() {
  PID_FILE="$1"
  [ -f "$PID_FILE" ] || return
  WPID=$(cat "$PID_FILE" 2>/dev/null | tr -dc '0-9')
  if [ -n "$WPID" ] && [ -r "/proc/$WPID/cmdline" ]; then
    CMDLINE=$(tr '\0' ' ' < "/proc/$WPID/cmdline" 2>/dev/null)
    case "$CMDLINE" in
      *mirageforge_cli*daemon*|*mirageforge_cli*watch-installs*)
        kill "$WPID" 2>/dev/null
        ;;
    esac
  fi
}

kill_pid_if_daemon "/data/adb/mirage_forge/daemon.pid"
kill_pid_if_daemon "/data/adb/mirage_forge/watch_installs.pid"
sleep 1

rm -rf /data/adb/mirage_forge
rm -rf /data/local/tmp/.st_ns /data/local/tmp/.rt_s
