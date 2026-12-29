#!/bin/sh
# Car-side watchdog for native Tesla MCU2 CarPlay.
#
# Restarts carplayd automatically if it is killed (kill -9, OOM, crash) while the car
# is still booted. Everything lives in /run (tmpfs), so the watchdog disappears on a
# cold reboot together with the WebApp bind-mount; just run start-carplay.sh again
# after a reboot and it re-arms this watchdog.
#
# State machine:
#   healthy            pidfile exists and that PID is a live carplayd  -> idle
#   killed / crashed   pidfile exists but the PID is gone (or reused)  -> start-carplay.sh
#   intentional stop   stop-carplay.sh removes the pidfile             -> idle
#   paused             /run/thirdparty/carplay/watchdog.pause exists   -> idle
#
# Usage:
#   sh carplay-watchdog.sh --daemon     # arm in background (also done by start-carplay.sh)
#   sh carplay-watchdog.sh --run        # foreground loop (internal)
#   sh carplay-watchdog.sh --status     # show state
#   sh carplay-watchdog.sh --stop       # disarm
#
# Env:
#   CARPLAY_WATCHDOG_INTERVAL   poll interval seconds (default 5)
#   CARPLAY_NO_WATCHDOG=1       set by start-carplay.sh when called from this watchdog

set -u

PERSIST="/home/thirdparty/carplay"
RUN="/run/thirdparty/carplay"
PIDFILE="$RUN/carplayd.pid"
WDPID="$RUN/watchdog.pid"
WDLOG="$RUN/watchdog.log"
PAUSE="$RUN/watchdog.pause"
INTERVAL="${CARPLAY_WATCHDOG_INTERVAL:-5}"
MAX_BACKOFF=30

log() {
    printf '%s [watchdog] %s\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo ?)" "$*" >> "$WDLOG" 2>/dev/null || true
}

rotate_log() {
    [ -f "$WDLOG" ] || return 0
    size=$(wc -c < "$WDLOG" 2>/dev/null || echo 0)
    if [ "${size:-0}" -gt 65536 ]; then
        mv -f "$WDLOG" "$WDLOG.1" 2>/dev/null || true
    fi
}

# Echo the PID only if $1 is a live carplayd process (guards against PID reuse).
live_carplayd() {
    _p="$1"
    case "$_p" in ''|*[!0-9]*) return 1 ;; esac
    [ -r "/proc/$_p/comm" ] || return 1
    [ "$(cat "/proc/$_p/comm" 2>/dev/null)" = "carplayd" ] || return 1
    return 0
}

current_pid() {
    [ -f "$PIDFILE" ] || return 1
    _p=$(tr -dc '0-9' < "$PIDFILE" 2>/dev/null || true)
    live_carplayd "$_p" || return 1
    echo "$_p"
}

daemon_pid() {
    [ -f "$WDPID" ] || return 1
    _p=$(tr -dc '0-9' < "$WDPID" 2>/dev/null || true)
    case "$_p" in ''|*[!0-9]*) return 1 ;; esac
    [ -r "/proc/$_p/cmdline" ] || return 1
    tr '\0' ' ' < "/proc/$_p/cmdline" 2>/dev/null | grep -q 'carplay-watchdog' || return 1
    echo "$_p"
}

run_loop() {
    mkdir -p "$RUN"
    echo $$ > "$WDPID"
    rotate_log
    log "armed (pid $$, interval ${INTERVAL}s, max backoff ${MAX_BACKOFF}s)"
    fail=0
    while :; do
        if [ -f "$PAUSE" ]; then
            fail=0
            sleep "$INTERVAL"
            continue
        fi
        if [ ! -f "$PIDFILE" ]; then
            # Clean stop (stop-carplay.sh removed the pidfile) or never started.
            fail=0
            sleep "$INTERVAL"
            continue
        fi
        if pid=$(current_pid); then
            if [ "$fail" -gt 0 ]; then
                log "carplayd healthy again (PID=$pid)"
            fi
            fail=0
            sleep "$INTERVAL"
            continue
        fi

        # pidfile exists but no live carplayd -> killed or crashed.
        stale=$(tr -dc '0-9' < "$PIDFILE" 2>/dev/null || true)
        if [ -n "$stale" ] && [ -d "/proc/$stale" ]; then
            # PID reused by some other process: clear it so start-carplay.sh does not kill it.
            log "stale pidfile: PID $stale is no longer carplayd, clearing"
            rm -f "$PIDFILE"
        fi

        fail=$((fail + 1))
        log "carplayd is gone (attempt $fail); restarting via start-carplay.sh"
        out=$(CARPLAY_NO_WATCHDOG=1 sh "$PERSIST/scripts/start-carplay.sh" 2>&1) || true
        { printf '%s\n' "$out" | head -n 12; } >> "$WDLOG" 2>/dev/null || true

        if newpid=$(current_pid); then
            log "restart OK: carplayd PID=$newpid"
            fail=0
            sleep "$INTERVAL"
        else
            case "$fail" in
                1) delay="$INTERVAL" ;;
                2) delay=10 ;;
                3) delay=20 ;;
                *) delay="$MAX_BACKOFF" ;;
            esac
            [ "$delay" -lt "$INTERVAL" ] && delay="$INTERVAL"
            log "restart FAILED (attempt $fail); next try in ${delay}s"
            sleep "$delay"
        fi
    done
}

start_daemon() {
    mkdir -p "$RUN"
    if old=$(daemon_pid); then
        echo "[watchdog] already running (PID=$old)"
        return 0
    fi
    rm -f "$WDPID"
    # A fresh arm means "watch again": clear any previous pause flag.
    rm -f "$PAUSE"
    rotate_log
    setsid sh -c '
        echo $$ > /sys/fs/cgroup/memory/tasks 2>/dev/null || true
        renice -n 0 $$ >/dev/null 2>&1 || true
        exec sh "$0" --run
    ' "$0" </dev/null >>"$WDLOG" 2>&1 &
    sleep 1
    if new=$(daemon_pid); then
        echo "[watchdog] armed PID=$new (log: $WDLOG)"
    else
        echo "[watchdog] FAILED to arm; see $WDLOG" >&2
        return 1
    fi
}

stop_daemon() {
    if old=$(daemon_pid); then
        kill -TERM "$old" 2>/dev/null || true
        n=0
        while kill -0 "$old" 2>/dev/null && [ "$n" -lt 20 ]; do
            n=$((n + 1))
            sleep 0.2
        done
        kill -KILL "$old" 2>/dev/null || true
        echo "[watchdog] stopped PID=$old"
    else
        echo "[watchdog] not running"
    fi
    rm -f "$WDPID"
}

show_status() {
    if p=$(daemon_pid); then
        echo "watchdog: RUNNING (PID=$p)"
    else
        echo "watchdog: not running"
    fi
    if [ -f "$PAUSE" ]; then
        echo "pause:    ON ($PAUSE exists, restarts suspended)"
    else
        echo "pause:    off"
    fi
    if p=$(current_pid); then
        echo "carplayd: RUNNING (PID=$p)"
    elif [ -f "$PIDFILE" ]; then
        echo "carplayd: DEAD (stale pidfile $(cat "$PIDFILE" 2>/dev/null))"
    else
        echo "carplayd: stopped (no pidfile)"
    fi
    echo "log:      $WDLOG"
    [ -f "$WDLOG" ] && tail -n 5 "$WDLOG" 2>/dev/null || true
}

cmd="${1:---daemon}"
case "$cmd" in
    --run)    run_loop ;;
    --daemon) start_daemon ;;
    --stop)   stop_daemon ;;
    --status) show_status ;;
    *) echo "usage: $0 [--daemon|--run|--status|--stop]" >&2; exit 2 ;;
esac
