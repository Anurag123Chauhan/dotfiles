#!/bin/sh
# ALC256 quirk: real internal mic is pin 0x1b ("Internal Mic 1",
# Capture Source enum index 2); the default pin 0x13 is unconnected
# (digital silence). ACP path-file edits are not honored by this
# PipeWire build, so (with the WirePlumber ACP-off/soft-mixer rule in
# ~/.config/wireplumber/main.lua.d/51-internal-mic-fix.lua) re-assert
# the live pin + a sane boost level here. Only writes when wrong,
# so it generates no mixer events in steady state.
while true; do
  idx=$(amixer -c 1 cget numid=6 2>/dev/null | tail -1 | awk '{print $NF}')
  if [ "$idx" != "2" ]; then
    amixer -c 1 cset numid=6 2 >/dev/null 2>&1
  fi
  boost=$(amixer -c 1 cget numid=11 2>/dev/null | grep -o 'values=[0-9,]*' | cut -d= -f2)
  if [ "$boost" != "2,2" ]; then
    amixer -c 1 cset numid=11 2,2 >/dev/null 2>&1
  fi
  sleep 5
done
