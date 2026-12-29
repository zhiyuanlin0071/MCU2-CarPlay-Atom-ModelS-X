#!/bin/sh
# Car-side launcher for native Tesla MCU2 CarPlay (carplayd)
# - Copies binary & MFi credentials from persistent /home/thirdparty/carplay (noexec)
#   to executable /run/thirdparty/carplay (tmpfs)
# - Ensures native tesla.carplay menu icon bind-mount is active
# - Pins carplayd strictly to CPU 0,2,3 (NEVER touches isolcpus=1 used by audiod)
#
# Usage:
#   sh /home/thirdparty/carplay/scripts/start-carplay.sh [--refresh-icon] [--audio-mode media1|media0] [--debug]

set -eu

PERSIST="/home/thirdparty/carplay"
RUN="/run/thirdparty/carplay"
PIDFILE="$RUN/carplayd.pid"
LOGFILE="$RUN/carplayd.log"

REFRESH_ICON=0
EXTRA_ARGS=""
while [ $# -gt 0 ]; do
    case "$1" in
        --refresh-icon) REFRESH_ICON=1 ;;
        *) EXTRA_ARGS="$EXTRA_ARGS $1" ;;
    esac
    shift
done

# 1. Stop any existing carplayd cleanly
if [ -f "$PIDFILE" ]; then
    OLD_PID=$(cat "$PIDFILE" 2>/dev/null || true)
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        echo "[carplay] Stopping previous carplayd (PID=$OLD_PID)..."
        kill -TERM "$OLD_PID" 2>/dev/null || true
        # Wireless has an access point and firewall rules to take down: normally a second or two.
        n=0
        while kill -0 "$OLD_PID" 2>/dev/null && [ "$n" -lt 40 ]; do
            n=$((n + 1))
            sleep 0.3
        done
        kill -KILL "$OLD_PID" 2>/dev/null || true
    fi
    rm -f "$PIDFILE"
fi

# 1b. Wireless CarPlay needs the BSA Data Gateway seccomp overlay (deploy/bsa-kafel-overlay/).
#     Applying it restarts the car's Bluetooth, so carplayd does that itself, and only when the
#     connection mode allows wireless.
if [ -f "$PERSIST/scripts/bsa-dg-overlay.sh" ]; then
    EXTRA_ARGS="--bt-overlay $PERSIST/scripts/bsa-dg-overlay.sh $EXTRA_ARGS"
fi

if [ -f "$PERSIST/scripts/send-feedback.sh" ]; then
    EXTRA_ARGS="--feedback-script $PERSIST/scripts/send-feedback.sh $EXTRA_ARGS"
fi

# 2. Ensure native CarPlay icon is mounted
if [ "$REFRESH_ICON" -eq 1 ] || [ ! -d "/usr/tesla/UI/assets/web-apps/tesla.carplay" ] || \
   [ ! -d "/usr/tesla/UI/assets/web-apps/tesla.carplayfull" ]; then
    sh "$PERSIST/scripts/mount-webapp.sh" mount
fi

# 3. Stage executable binaries and MFi credentials into tmpfs /run/thirdparty/carplay
mkdir -p "$RUN/mfi" "$PERSIST/state/pairings"
chmod 755 "$RUN"
chmod 700 "$RUN/mfi" "$PERSIST/state" "$PERSIST/state/pairings"
cp -f "$PERSIST/bin/carplayd" "$RUN/carplayd"
chmod 755 "$RUN/carplayd"
if [ -f "$PERSIST/bin/carplay-shell" ]; then
    cp -f "$PERSIST/bin/carplay-shell" "$RUN/carplay-shell"
    chmod 755 "$RUN/carplay-shell"
fi
cp -f "$PERSIST/mfi/certificate.p7b" "$RUN/mfi/certificate.p7b"
cp -f "$PERSIST/mfi/identity.pk8" "$RUN/mfi/identity.pk8"
chmod 600 "$RUN/mfi/identity.pk8"

# 4. Launch carplayd pinned to CPU 0,2,3 (isolcpus=1 untouched) and OUTSIDE /udevd memcg!
# Portrait touch mapping for QtCar --touch "...,rotate:90,range:4096,invertX".
# Override on the command line if field calibration is needed:
#   CARPLAY_TOUCH_TRANSFORM=swap|swap_x|swap_y|direct|direct_x|direct_y|direct_xy
export CARPLAY_TOUCH_TRANSFORM="${CARPLAY_TOUCH_TRANSFORM:-swap_x}"
export DISPLAY=":0"
export MESA_SHADER_CACHE_DISABLE="true"
# Optional persistent picture tuning (also honoured when the watchdog respawns carplayd):
#   /home/thirdparty/carplay/video.env    KEY=VALUE per line, e.g. CARPLAY_VIDEO_GAMMA=1.08
# Variables: CARPLAY_VIDEO_BRIGHTNESS, CARPLAY_VIDEO_CONTRAST, CARPLAY_VIDEO_SATURATION,
#            CARPLAY_VIDEO_GAMMA, CARPLAY_VIDEO_RANGE=limited|full, CARPLAY_VIDEO_MATRIX=bt709|bt601
if [ -f "$PERSIST/video.env" ]; then
    set -a
    . "$PERSIST/video.env"
    set +a
fi
if [ -f "/home/tesla/.Xauthority" ]; then
    export XAUTHORITY="/home/tesla/.Xauthority"
fi

# Keep what the previous runs logged (in memory only, like all of $RUN); carplayd limits the size.
if [ -s "$LOGFILE" ]; then
    [ ! -f "$LOGFILE.1" ] || mv -f "$LOGFILE.1" "$LOGFILE.2"
    mv -f "$LOGFILE" "$LOGFILE.1"
fi
: > "$LOGFILE"
# Move new session leader out of /udevd (200MB memcg) into root memory cgroup
# and reset inherited sshd nice (+10) back to normal priority (0) before exec
setsid sh -c '
    echo $$ > /sys/fs/cgroup/memory/tasks 2>/dev/null || true
    renice -n 0 $$ >/dev/null 2>&1 || true
    exec taskset -c 0,2,3 "$@"
' carplayd-launcher "$RUN/carplayd" \
    --mfi-dir "$RUN/mfi" \
    --state-dir "$PERSIST/state" \
    --geom-file "/opt/games/run/i2v/chromium.touch-WebApp.tesla.carplay-cid.geometry" \
    --touch-dev "/dev/input/event1" \
    --font "/usr/share/fonts/noto/NotoSansCJKsc-Regular.otf" \
    $EXTRA_ARGS </dev/null >>"$LOGFILE" 2>&1 &

NEW_PID=$!
echo "$NEW_PID" > "$PIDFILE"
sleep 1
if kill -0 "$NEW_PID" 2>/dev/null; then
    echo "[carplay] STARTED carplayd PID=$NEW_PID (log: $LOGFILE)"
    head -n 20 "$LOGFILE"
else
    echo "[carplay] FAILED to start carplayd!" >&2
    cat "$LOGFILE" >&2
    exit 1
fi

# 5. Arm the restart watchdog (idempotent). If carplayd is later killed (kill -9 / OOM / crash)
#    while the car stays booted, the watchdog respawns it within ~5s by re-running this script.
#    Clean stop (stop-carplay.sh removes the pidfile) and cold reboot are not fought:
#    /run is tmpfs, so after a reboot run this script once to restore everything + the watchdog.
#    Skipped when called FROM the watchdog (CARPLAY_NO_WATCHDOG=1) or if the script is not installed.
if [ "${CARPLAY_NO_WATCHDOG:-0}" != "1" ] && [ -f "$PERSIST/scripts/carplay-watchdog.sh" ]; then
    sh "$PERSIST/scripts/carplay-watchdog.sh" --daemon || true
fi
