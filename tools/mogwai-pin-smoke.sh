#!/bin/bash
# Manual local smoke probe, not CI. Keeps XFCE and autostart state separate.
set -euo pipefail
ulimit -c 0
if [[ $# -lt 1 || $# -gt 2 || ! -x $1/bin/xfce4-panel || ( $# == 2 && $2 != check-maximized ) ]]; then
  printf 'Usage: bash %s BUILD_PREFIX [check-maximized]\n' "$0" >&2
  exit 2
fi
if [[ ${XFCE_PIN_TEST_ISOLATED:-0} != 1 ]]; then
  stage=$(mktemp -d /tmp/xfce-pin-smoke.XXXXXX)
  export XDG_CONFIG_HOME="$stage/config" XDG_CACHE_HOME="$stage/cache" XDG_DATA_HOME="$stage/data"
  export XDG_RUNTIME_DIR="$stage/runtime" XFCE_PIN_TEST_ISOLATED=1 LC_ALL=C.UTF-8
  mkdir -m 700 "$XDG_RUNTIME_DIR"
  unset SESSION_MANAGER AT_SPI_BUS_ADDRESS NO_AT_BRIDGE
  exec xvfb-run -a dbus-run-session -- bash "$0" "$@"
fi

panel="$1/bin/xfce4-panel"
xfconf-query -c xfce4-panel -p /configver -n -t int -s 2
xfconf-query -c xfce4-panel -p /panels -n -a -t int -s 1
xfconf-query -c xfce4-panel -p /panels/panel-1/position -n -t string -s 'p=10;x=0;y=0'
xfconf-query -c xfce4-panel -p /panels/panel-1/size -n -t uint -s 32
xfconf-query -c xfce4-panel -p /panels/panel-1/length -n -t uint -s 100
xfconf-query -c xfce4-panel -p /panels/panel-1/plugin-ids -n -a -t int -s 1
xfconf-query -c xfce4-panel -p /plugins/plugin-1 -n -t string -s tasklist
xfwm4 --compositor=off &
wm=$!
trap 'timeout 3 "$panel" --quit >/dev/null 2>&1 || :; kill "$wm" 2>/dev/null || :' EXIT
for i in {1..30}; do
  if wmctrl -m >/dev/null 2>&1; then break; fi
  sleep .1
done
"$panel" --disable-wm-check &
if [[ ${2:-} == check-maximized ]]; then
  /usr/bin/python3 "$(dirname "$0")/mogwai-pin-smoke.py" check-maximized
  exit
fi
/usr/bin/python3 "$(dirname "$0")/mogwai-pin-smoke.py"
test "$(stat -c '%a' "$XDG_CONFIG_HOME/xfce4/panel/tasklist-1.rc")" = 600
test ! -e "$XDG_CONFIG_HOME/xfce4/panel/tasklist-1.rc.pins"
grep -q '^Exec=.*--working-directory=/tmp' "$XDG_CONFIG_HOME"/autostart/xfce-panel-pin-*.desktop
grep -q '^Exec=.*--font=.*14.*--icon=utilities-terminal' "$XDG_CONFIG_HOME"/autostart/xfce-panel-pin-*.desktop
grep -q '^Icon=utilities-terminal$' "$XDG_CONFIG_HOME"/autostart/xfce-panel-pin-*.desktop
test "$(stat -c '%a' "$XDG_CONFIG_HOME"/autostart/xfce-panel-pin-*.desktop)" = 600
timeout 3 "$panel" --quit
wait "$!" || true
"$panel" --disable-wm-check &
/usr/bin/python3 "$(dirname "$0")/mogwai-pin-smoke.py" check-pin
