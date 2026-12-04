#!/usr/bin/env python3
"""Manual GUI smoke test; run only inside an isolated XFCE display/session."""
import configparser
import os
from pathlib import Path
import subprocess
import sys
import time

import pyatspi
from gi.repository import GLib


PANEL_CLICK_TIP = "Tip: While this dialog is open, other panel clicks are blocked. Save or cancel to use the panel again."


def nodes(root):
    yield root
    for child in root:
        if child is not None:
            yield from nodes(child)


def find(name, role=None):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        try:
            for node in nodes(pyatspi.Registry.getDesktop(0)):
                if node.name == name and (role is None or node.getRoleName() == role):
                    return node
        except GLib.Error:
            pass  # The old panel can disappear while AT-SPI is enumerating it.
        time.sleep(0.1)
    seen = [(node.name, node.getRoleName()) for node in nodes(pyatspi.Registry.getDesktop(0)) if node.name]
    raise RuntimeError(f"Not found: {name!r} ({role}); visible accessibility tree: {seen}")


def click_node(node, button="1"):
    deadline = time.monotonic() + 3
    while True:
        x, y, w, h = node.queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
        if x >= 0 and y >= 0 and w > 0 and h > 0:
            break
        if time.monotonic() >= deadline:
            # GTK popovers can expose actions before AT-SPI reports their extents.
            assert button == "1" and node.queryAction().doAction(0), (node.name, x, y, w, h)
            return
        time.sleep(.05)
    subprocess.run(["xdotool", "mousemove", str(x + w // 2), str(y + h // 2), "click", button], check=True)


def click(name, role=None):
    click_node(find(name, role))


def fill(node, value):
    assert node.queryEditableText().setTextContents(value), node.name


def fields_in(dialog):
    fields = [node for node in nodes(dialog) if node.getRoleName() in {"text", "entry"}
              and node.getState().contains(pyatspi.STATE_SHOWING)]
    return sorted(fields, key=lambda node: node.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).y)


def config_file():
    path, = (Path(os.environ["XDG_CONFIG_HOME"]) / "xfce4" / "panel").glob("*.pins")
    config = configparser.ConfigParser(interpolation=None)
    config.read(path)
    return config


def persisted_titles():
    config = config_file()
    return [config[pin]["title"] for pin in config["Pins"]["order"].split(";") if pin]


def persisted_geometry(title):
    config = config_file()
    return next(config[pin].get("geometry") for pin in config["Pins"]["order"].split(";")
                if pin and config[pin]["title"] == title)


def add_terminal_pin(title, command):
    click("New application or terminal")
    dialog = find("New application", "dialog")
    click_node(next(node for node in nodes(dialog) if node.getRoleName() == "combo box"))
    subprocess.run(["xdotool", "key", "End", "Return"], check=True)
    fields = fields_in(dialog)
    assert len(fields) == 4, len(fields)
    for field, value in zip(fields, (title, command, "/tmp")):
        fill(field, value)
    click("Save", "push button")


def open_pin_editor(title):
    click_node(find(title, "push button"), "3")
    click("Edit…", "push button")
    find("Edit pinned application", "dialog")
    find(PANEL_CLICK_TIP, "label")


def window_geometry():
    info = subprocess.check_output(["wmctrl", "-lG"], text=True)
    return next((tuple(map(int, line.split()[2:6])) for line in info.splitlines()
                 if line.endswith(" Panel smoke terminal")), None)


if len(sys.argv) > 1 and sys.argv[1] == "check-pin":
    find("Panel smoke terminal", "push button")
    assert persisted_titles() == ["Panel smoke binary", "Panel smoke terminal"]
    print("Pins and drag order survived the panel restart.")
    add_terminal_pin("Second capture terminal", "sleep 30")
    click("Panel smoke terminal", "push button")
    find("Panel smoke terminal", "frame")
    click("Second capture terminal", "push button")
    find("Second capture terminal", "frame")
    assert persisted_geometry("Second capture terminal") is None
    open_pin_editor("Panel smoke terminal")
    click("Capture All Positions and Sizes", "push button")
    find("2 windows captured. Save to apply.", "label")
    click("Cancel", "push button")
    assert persisted_geometry("Second capture terminal") is None
    open_pin_editor("Panel smoke terminal")
    click("Capture All Positions and Sizes", "push button")
    find("2 windows captured. Save to apply.", "label")
    click("Save", "push button")
    assert persisted_geometry("Panel smoke terminal") and persisted_geometry("Second capture terminal")
    assert persisted_geometry("Panel smoke binary") is None
    print("Capture all saved both open pins, skipped the closed pin, and honored Cancel.")
    add_terminal_pin("Missing terminal command", "/nonexistent/xfce-pin-smoke")
    click("Missing terminal command", "push button")
    find("Terminal command failed", "label")
    find("Missing terminal command exited with status 127.", "label")
    print("Missing terminal command produced a visible error dialog.")
    sys.exit(0)

click("New application or terminal")
dialog = find("New application", "dialog")
find(PANEL_CLICK_TIP, "label")
combo = next(node for node in nodes(dialog) if node.getRoleName() == "combo box")
click_node(combo)
subprocess.run(["xdotool", "key", "End", "Return"], check=True)
time.sleep(.2)
fields = fields_in(dialog)
assert len(fields) == 4, len(fields)
for field, value in zip(fields, ("Panel smoke terminal", "pwd; sleep 20", "/tmp")):
    fill(field, value)
click("Start at login", "check box")
click("Save", "push button")
button = find("Panel smoke terminal", "push button")
closed_width = button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width
click("Panel smoke terminal", "push button")
find("Panel smoke terminal", "frame")
deadline = time.monotonic() + 5
while time.monotonic() < deadline:
    if button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width > closed_width + 10:
        print("Terminal opened and its pin expanded.")
        break
    time.sleep(.1)
else:
    subprocess.run(["xprop", "-name", "Panel smoke terminal", "WM_CLASS", "WM_WINDOW_ROLE", "_NET_WM_PID"], check=False)
    print(f"Pin width: collapsed={closed_width}; current={button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width}", flush=True)
    raise RuntimeError("The terminal opened, but its pin did not expand.")

subprocess.run(["wmctrl", "-r", "Panel smoke terminal", "-e", "0,140,110,640,420"], check=True)
time.sleep(.4)
original = window_geometry()
assert original is not None
click_node(button, "3")
click("Edit…", "push button")
find("Edit pinned application", "dialog")
click("Capture Position and Size", "push button")
click("Save", "push button")
config = config_file()
terminal_id = config["Pins"]["order"].split(";")[0]
snapshot = tuple(int(value) for value in config[terminal_id]["geometry"].split(";") if value)
assert len(snapshot) == 4 and snapshot[2] > 0 and snapshot[3] > 0, snapshot
print(f"Window metrics captured and saved: {snapshot}.")
button = find("Panel smoke terminal", "push button")
subprocess.run(["wmctrl", "-c", "Panel smoke terminal"], check=True)
deadline = time.monotonic() + 5
while window_geometry() is not None and time.monotonic() < deadline:
    time.sleep(.1)
assert window_geometry() is None, "Terminal did not close."
click_node(button)
deadline = time.monotonic() + 6
while time.monotonic() < deadline:
    restored = window_geometry()
    if restored is not None and all(abs(old - new) <= 8 for old, new in zip(original, restored)):
        print(f"Window reopened at the saved geometry: {restored}.")
        break
    time.sleep(.1)
else:
    raise RuntimeError(f"Window geometry was not restored: {original} -> {window_geometry()}")

window_id = subprocess.check_output(["xdotool", "search", "--name", "^Panel smoke terminal$"], text=True).split()[0]
expanded_width = button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width
subprocess.run(["xdotool", "windowminimize", window_id], check=True)
deadline = time.monotonic() + 5
while button.description != "Minimized" and time.monotonic() < deadline:
    time.sleep(.1)
assert button.description == "Minimized", "Pin did not update after minimizing its window."
assert button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width == expanded_width > closed_width + 10
click_node(button)
deadline = time.monotonic() + 5
while button.description == "Minimized" and time.monotonic() < deadline:
    time.sleep(.1)
assert button.description != "Minimized", "Pin did not restore its window."
print("Minimized pin stayed expanded and restored on click.")

click("New application or terminal")
fields = fields_in(find("New application", "dialog"))
assert len(fields) == 3, len(fields)
for field, value in zip(fields, ("Panel smoke binary", "/usr/bin/true")):
    fill(field, value)
click("Save", "push button")
source = find("Panel smoke binary", "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
target = button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
assert persisted_titles() == ["Panel smoke terminal", "Panel smoke binary"]
subprocess.run(["xdotool", "mousemove", str(source.x + source.width // 2), str(source.y + source.height // 2),
                "mousedown", "1", "sleep", ".1", "mousemove", str(source.x - 12), str(source.y + source.height // 2),
                "sleep", ".2", "mousemove", str(target.x + target.width // 2), str(target.y + target.height // 2),
                "sleep", ".3", "mouseup", "1"], check=True)
deadline = time.monotonic() + 3
while time.monotonic() < deadline:
    if persisted_titles() == ["Panel smoke binary", "Panel smoke terminal"]:
        print("Drag reordered both pins and saved their positions.")
        break
    time.sleep(.1)
else:
    raise RuntimeError("Drag did not change the saved order.")
