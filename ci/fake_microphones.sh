#!/bin/bash
# Two fake microphones for the Linux CI job, fake_mic_440 and fake_mic_1000,
# each carrying its own tone (in Hz), on a PulseAudio or PipeWire server.
#
#   fake_microphones.sh start pulseaudio|pipewire   Starts the server and both.
#   fake_microphones.sh default ID [OTHER]          Makes ID the default.
#   fake_microphones.sh unplug ID
#   fake_microphones.sh plug ID
#   fake_microphones.sh stop                        Stops the server too.
#   fake_microphones.sh logs
#
# integration_test/microphone_test.dart runs default, unplug and plug itself.
set -euo pipefail

state=${RUNNER_TEMP:-/tmp}/fake-microphones

# Starts a program of ours in the background: background NAME COMMAND...
background() {
  local name=$1
  shift
  setsid "$@" < /dev/null > "$state/$name.log" 2>&1 &
  echo $! > "$state/$name.pid"
}

plug() {
  pactl load-module module-remap-source "source_name=$1" \
    "master=${1/mic/feed}.monitor" \
    "source_properties=device.description=$1" > "$state/$1.module"
}

wait_for() {
  for _ in $(seq 1 100); do
    if "$@" > /dev/null 2>&1; then return 0; fi
    sleep 0.1
  done
  echo "::error::timed out waiting for: $*"
  tail -n 30 "$state"/*.log
  return 1
}

has_source() { pactl list short sources | cut -f 2 | grep -x "$1"; }

case ${1:-} in
  start)
    rm -rf "$state"
    mkdir -p "$state"
    case $2 in
      pulseaudio)
        pulseaudio --start --exit-idle-time=-1 --log-target="file:$state/pulseaudio.log"
        ;;
      pipewire)
        # wireplumber gives up when pipewire isn't there yet.
        background pipewire pipewire
        wait_for pw-cli info 0
        background wireplumber wireplumber
        background pipewire-pulse pipewire-pulse
        ;;
      *) exit 2 ;;
    esac
    wait_for pactl info
    for hz in 440 1000; do
      pactl load-module module-null-sink "sink_name=fake_feed_$hz" rate=48000
      wait_for has_source "fake_feed_$hz.monitor"
      background "tone$hz" gst-launch-1.0 audiotestsrc is-live=true \
        "freq=$hz" volume=0.4 ! audio/x-raw,rate=48000,channels=2 \
        ! pulsesink "device=fake_feed_$hz"
      plug "fake_mic_$hz"
      wait_for has_source "fake_mic_$hz"
    done
    pactl info | grep Server
    pactl list short sources
    ;;
  default) wait_for pactl set-default-source "$2" ;;
  unplug) pactl unload-module "$(cat "$state/$2.module")" ;;
  plug) plug "$2" ;;
  stop)
    pulseaudio --kill 2> /dev/null || true
    for pid in "$state"/*.pid; do
      kill "$(cat "$pid")" 2> /dev/null || true
      rm "$pid"
    done
    ;;
  logs) tail -n 40 "$state"/*.log ;;
  *)
    sed -n '2,13p' "$0"
    exit 2
    ;;
esac
