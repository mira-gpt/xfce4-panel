#!/bin/bash
# Replace only Mogwai's native tasklist module, then restart Gizmore's panel.
set -euo pipefail
if [[ $# != 2 || ! -f $1 || ! -x $2 || $(hostname -s) != mogwai ]]; then
  printf 'Usage on Mogwai: bash %s BUILT_LIBTASKLIST PATCHELF\n' "$0" >&2
  exit 2
fi
target=/usr/lib/x86_64-linux-gnu/xfce4/panel/plugins/libtasklist.so
next=/usr/lib/x86_64-linux-gnu/xfce4/panel/plugins/.libtasklist-mira.new
[[ -f $target && ! -L $target && ! -e $next && ! -L $next ]]
stage=$(mktemp -d /tmp/xfce-tasklist-deploy.XXXXXX)
install -m 0644 -- "$1" "$stage/libtasklist.so"
"$2" --remove-rpath "$stage/libtasklist.so"
checks=$(ldd -r "$stage/libtasklist.so" 2>&1)
if [[ $checks == *'not found'* || $checks == *'undefined symbol'* ]]; then
  printf '%s\n' "$checks" >&2
  exit 1
fi

desktop() {
  sudo -n -u gizmore -- env DISPLAY=:0 XAUTHORITY=/home/gizmore/.Xauthority \
    XDG_RUNTIME_DIR=/run/user/1000 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus "$@"
}
desktop xset q >/dev/null
desktop xfconf-query -c xfce4-panel -p /plugins/plugin-6 | grep -Fxq tasklist
backup=$(sudo -n mktemp -d /var/backups/xfce-tasklist.XXXXXX)
sudo -n install -m 0644 -- "$target" "$backup/libtasklist.so"
printf 'Rollback copy: %s/libtasklist.so\n' "$backup"

replace() {
  sudo -n install -m 0644 -- "$1" "$next"
  sudo -n mv -T -- "$next" "$target"
}
replace "$stage/libtasklist.so"

panel_running() {
  local pid
  while IFS= read -r pid; do
    if [[ $(sudo -n readlink "/proc/$pid/exe" 2>/dev/null || true) == /usr/bin/xfce4-panel ]]; then
      return 0
    fi
  done < <(pgrep -u gizmore -x xfce4-panel || true)
  return 1
}

start_panel() {
  desktop nohup /usr/bin/xfce4-panel --disable-wm-check >"$stage/panel.log" 2>&1 </dev/null &
}

timeout 8 sudo -n -u gizmore -- env DISPLAY=:0 XAUTHORITY=/home/gizmore/.Xauthority \
  XDG_RUNTIME_DIR=/run/user/1000 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus \
  /usr/bin/xfce4-panel --restart || true
for attempt in 1 2; do
  for i in {1..40}; do
    while IFS= read -r pid; do
      maps=$(sudo -n grep -F "$target" "/proc/$pid/maps" 2>/dev/null || true)
      if [[ -n $maps && $maps != *'(deleted)'* && $(sudo -n readlink "/proc/$pid/exe") == /usr/bin/xfce4-panel ]]; then
        printf 'Patched module loaded by Gizmore’s panel (PID %s).\n' "$pid"
        exit 0
      fi
    done < <(pgrep -u gizmore -x xfce4-panel || true)
    sleep .25
  done
  if ! panel_running && [[ $attempt == 1 ]]; then start_panel; else break; fi
done

printf 'The patched panel did not load. Restoring %s.\n' "$backup/libtasklist.so" >&2
replace "$backup/libtasklist.so"
if panel_running; then desktop /usr/bin/xfce4-panel --restart || true; else start_panel; fi
exit 1
