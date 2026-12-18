#!/bin/sh
# ALC256 quirks (with the WirePlumber ACP-off/soft-mixer rule in
# ~/.config/wireplumber/main.lua.d/51-internal-mic-fix.lua):
# - real internal mic is pin 0x1b ("Internal Mic 1", Capture Source
#   enum index 2); the default pin 0x13 is unconnected (silence)
# - internal mic boost (index 1) needs a sane level (2)
# - speaker DAC hardware volume (Master, numid 12) gets mapped to
#   56/87 by SPA soft-mixer, making speakers ~-23dB quieter; pin to 87
# Only writes when a value is wrong, so no steady-state mixer events.
while true; do
  idx=$(amixer -c 1 cget numid=6 2>/dev/null | tail -1 | awk '{print $NF}')
  if [ "$idx" != "2" ]; then
    amixer -c 1 cset numid=6 2 >/dev/null 2>&1
  fi
  boost=$(amixer -c 1 cget numid=11 2>/dev/null | grep -o 'values=[0-9,]*' | cut -d= -f2)
  if [ "$boost" != "2,2" ]; then
    amixer -c 1 cset numid=11 2,2 >/dev/null 2>&1
  fi
  master=$(amixer -c 1 cget numid=12 2>/dev/null | tail -1 | awk '{print $NF}')
  if [ "$master" != "87" ]; then
    amixer -c 1 cset numid=12 87 >/dev/null 2>&1
  fi
  sleep 5
done
