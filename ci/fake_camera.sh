#!/bin/bash
# Fake cameras for the Linux CI job: v4l2loopback devices that ffmpeg feeds a
# still picture.
#
#   fake_camera.sh start DEVICE yuyv422|uyvy422 WIDTH HEIGHT FPS COLOR [COLOR2]
#       Feeds DEVICE a picture that is all COLOR, or COLOR on the left half and
#       COLOR2 on the right (red, green or blue, BT.601).
#   fake_camera.sh check   Restarts any camera whose feeder died, with a warning.
#   fake_camera.sh stop    Stops every feeder.
#   fake_camera.sh logs    Prints the state and log of every camera so far.
#
# The feeder must be one that hands frames over with write(), as ffmpeg does.
# GStreamer's v4l2sink queues buffers instead, and with Ubuntu's v4l2loopback
# 0.15.3-1ubuntu2 an app that opens the camera (REQBUFS) empties that queue. If
# that lands between the feeder's QBUF and DQBUF, v4l2sink loses its buffers and
# exits with "streaming stopped, reason error (-5)".
set -euo pipefail
shopt -s nullglob

state=${RUNNER_TEMP:-/tmp}/fake-cameras

stamp() { while IFS= read -r line; do echo "$(date -u +%T.%3N) $line"; done; }

alive() { [ -s "$1/pid" ] && kill -0 "$(cat "$1/pid")" 2> /dev/null; }

# With exclusive_caps=1 a device is only a camera while something feeds it.
is_camera() { v4l2-ctl -d "$1" --all 2> /dev/null | grep "Video Capture" > /dev/null; }

feed() {
  local dir=$1 device=$2 format=$3 width=$4 height=$5 fps=$6
  # ffmpeg does not set the device's frame rate.
  v4l2-ctl -d "$device" --set-output-parm "$fps" 2>&1 | stamp >> "$dir/log"
  rm -f "$dir/pid"
  # readrate_catchup: by default ffmpeg runs 5% fast at first.
  (
    set +e
    # shellcheck disable=SC2016
    setsid sh -c 'echo $$ > "$0/pid"; exec "$@"' "$dir" \
      ffmpeg -nostdin -hide_banner -loglevel warning \
      -re -readrate_catchup 1 -stream_loop -1 -f rawvideo -pixel_format "$format" \
      -video_size "${width}x$height" -framerate "$fps" -i "$dir/frames" \
      -c copy -f v4l2 "$device" 2>&1 | stamp >> "$dir/log"
    echo "feeder of $device ended, exit code ${PIPESTATUS[0]}" | stamp >> "$dir/log"
  ) < /dev/null > /dev/null 2>&1 &
  for _ in $(seq 1 100); do
    if alive "$dir" && is_camera "$device"; then
      echo "feeder of $device started, pid $(cat "$dir/pid")" | stamp | tee -a "$dir/log"
      return 0
    fi
    sleep 0.1
  done
  echo "::error::$device is not producing frames"
  cat "$dir/log"
  return 1
}

case ${1:-} in
  start)
    shift
    dir=$state/$(basename "$1")
    mkdir -p "$dir"
    printf '%s\n' "$@" > "$dir/args"
    # One second of frames, which ffmpeg repeats.
    python3 - "$dir/frames" "${@:2}" << 'PY'
import sys
path, layout, width, height, fps, *colors = sys.argv[1:]
yuv = {"red": (81, 90, 240), "green": (145, 54, 34), "blue": (41, 240, 110)}
pairs = b""
for color in (colors * 2)[:2]:
    y, u, v = yuv[color]
    pair = {"yuyv422": [y, u, y, v], "uyvy422": [u, y, v, y]}[layout]
    pairs += bytes(pair) * (int(width) // 4)
open(path, "wb").write(pairs * int(height) * int(fps))
PY
    feed "$dir" "${@:1:5}"
    ;;
  check)
    for dir in "$state"/*/; do
      dir=${dir%/}
      [ -e "$dir/args" ] || continue
      mapfile -t args < "$dir/args"
      if alive "$dir" && is_camera "${args[0]}"; then
        echo "feeder of ${args[0]} is running"
      else
        echo "::warning::the feeder of ${args[0]} had died and was restarted"
        tail -n 20 "$dir/log"
        if alive "$dir"; then kill "$(cat "$dir/pid")"; sleep 1; fi
        feed "$dir" "${args[@]:0:5}"
      fi
    done
    ;;
  stop)
    for dir in "$state"/*/; do
      dir=${dir%/}
      if alive "$dir"; then
        echo "stopping the feeder, pid $(cat "$dir/pid")" | stamp >> "$dir/log"
        kill "$(cat "$dir/pid")"
        while alive "$dir"; do sleep 0.1; done
      fi
      rm -f "$dir/args" "$dir/pid"
    done
    ;;
  logs)
    date -u +"now %T"
    for dir in "$state"/*/; do
      dir=${dir%/}
      if alive "$dir"; then now=running; else now="not running"; fi
      echo "--- $(basename "$dir"): $now"
      cat "$dir/log"
    done
    sudo dmesg -T | grep -i v4l2 | tail -n 20 || true
    ;;
  *)
    sed -n '2,12p' "$0"
    exit 2
    ;;
esac
