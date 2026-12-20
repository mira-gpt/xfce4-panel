#!/usr/bin/env python3
"""Manual GUI smoke test; run only inside an isolated XFCE display/session."""
import configparser
import os
from pathlib import Path
import subprocess
import sys
import time

import pyatspi
import gi

gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, GLib


PANEL_CLICK_TIP = "Tip 1: You can keep using the panel while this dialog is open. Save to apply your changes."
TITLE_PATTERN_TIP = "Tip 2: Apps and terminals can be matched against title patterns. Apps can be quirky; terminal titles are usually more predictable."
BINARY_TIP = "Tip 3: The binary file picker only accepts executable files (+x)."
ADD_PIN_TIP = "Tip 4: New pins are added at the end of LaunchPanel. Drag them to change their order."
ADD_BUTTON = "Add to LaunchPanel"
ADD_DIALOG = "LaunchPanel: Add app or terminal"
EDIT_BUTTON = "Edit LaunchPanel pin…"
EDIT_DIALOG = "LaunchPanel: Edit pin"
SHOW_DIVIDERS = "Show vertical dividers"
SHOW_WORKSPACES = "Show in workspaces"
UNREAD_COUNT_PATTERN = "Unread count pattern"
COLLAPSE_ON_MOUSEOUT = "Collapse on mouseout"
SIGNAL_EVENTS = "Signal events (blink)"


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


def visible(name, role):
    return any(node.name == name and node.getRoleName() == role
               and node.getState().contains(pyatspi.STATE_SHOWING)
               for node in nodes(pyatspi.Registry.getDesktop(0)))


def assert_visibility(name, role, expected):
    deadline = time.monotonic() + 4
    while visible(name, role) != expected:
        assert time.monotonic() < deadline, (name, role, expected)
        time.sleep(.1)


def fill(node, value):
    assert node.queryEditableText().setTextContents(value), node.name


def fields_in(dialog):
    fields = [node for node in nodes(dialog) if node.getRoleName() in {"text", "entry"}
              and node.name not in {SHOW_WORKSPACES, UNREAD_COUNT_PATTERN, "Pin icon", "Arguments"}
              and node.getState().contains(pyatspi.STATE_SHOWING)]
    return sorted(fields, key=lambda node: node.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).y)


def workspaces_field(dialog):
    return next(node for node in nodes(dialog) if node.name == SHOW_WORKSPACES
                and node.getRoleName() in {"text", "entry"})


def assert_centered(dialog):
    width, height = map(int, subprocess.check_output(["xdotool", "getdisplaygeometry"], text=True).split())
    deadline = time.monotonic() + 2
    while True:
        bounds = dialog.queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
        if (bounds.width > 0 and bounds.height > 0 and
                abs(bounds.x + bounds.width / 2 - width / 2) <= 40 and
                abs(bounds.y + bounds.height / 2 - height / 2) <= 40):
            return
        if time.monotonic() >= deadline:
            raise AssertionError(f"{dialog.name!r} is not centered: {bounds}")
        time.sleep(.05)


def config_file():
    path = Path(os.environ["XDG_CONFIG_HOME"]) / "xfce4" / "panel" / "tasklist-1.rc"
    config = configparser.ConfigParser(interpolation=None)
    config.read(path)
    return config


def persisted_titles():
    config = config_file()
    return [config[pin]["title"] for pin in config["Pins"]["order"].split(";") if pin]


def assert_pin_positions(*titles):
    positions = [find(title, "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS).x
                 for title in (ADD_BUTTON, *titles)]
    assert positions == sorted(set(positions)), positions


def pin_gap(left, right):
    a = find(left, "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
    b = find(right, "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
    return b.x - (a.x + a.width)


def assert_pin_gap(left, right, divided):
    deadline = time.monotonic() + 4
    while True:
        gap = pin_gap(left, right)
        matches = gap >= 4 if divided else gap == 0
        if matches:
            return
        assert time.monotonic() < deadline, (left, right, gap, divided)
        time.sleep(.1)


def assert_divider_contrast(left, right):
    a = find(left, "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
    x = a.x + a.width
    gap = pin_gap(left, right)
    deadline = time.monotonic() + 2
    while True:
        sample = Gdk.pixbuf_get_from_window(Gdk.get_default_root_window(),
                                            x, a.y + a.height // 2, gap, 1)
        pixels = sample.get_pixels()
        channels = sample.get_n_channels()
        background = pixels[:3]
        delta = max(abs(pixels[i + c] - background[c])
                    for i in range(0, gap * channels, channels) for c in range(3))
        if delta >= 48:
            return
        assert time.monotonic() < deadline, f"Divider contrast too low: {delta}"
        time.sleep(.04)


def assert_panel_divider_count(expected):
    deadline = time.monotonic() + 3
    panel = find("xfce4-panel", "application")
    while True:
        count = sum(node.getRoleName() == "separator" and node.getState().contains(pyatspi.STATE_SHOWING)
                    for node in nodes(panel))
        if count == expected:
            return
        assert time.monotonic() < deadline, (count, expected)
        time.sleep(.1)


def assert_pin_width(button, collapsed_width, expanded):
    deadline = time.monotonic() + 4
    while True:
        width = button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width
        matches = width > collapsed_width + 10 if expanded else width == collapsed_width
        if matches:
            return
        assert time.monotonic() < deadline, (button.name, collapsed_width, width, expanded)
        time.sleep(.1)


def pin_background(button):
    bounds = button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
    sample = Gdk.pixbuf_get_from_window(Gdk.get_default_root_window(), bounds.x + 2,
                                        bounds.y + bounds.height // 2, 2, 4)
    return bytes(sample.get_pixels())


def assert_pin_pulse(button, action):
    before = pin_background(button)
    action()
    deadline = time.monotonic() + 1
    while pin_background(button) == before:
        assert time.monotonic() < deadline, f"{button.name} did not light up"
        time.sleep(.02)
    deadline = time.monotonic() + 2
    while pin_background(button) != before:
        assert time.monotonic() < deadline, f"{button.name} did not stop pulsing"
        time.sleep(.04)


def persisted_geometry(title):
    config = config_file()
    return next(config[pin].get("geometry") for pin in config["Pins"]["order"].split(";")
                if pin and config[pin]["title"] == title)


def add_terminal_pin(title, command, pattern="", keep_open=False, run_as="", check_cwd_error=False):
    click(ADD_BUTTON)
    dialog = find(ADD_DIALOG, "dialog")
    click_node(next(node for node in nodes(dialog) if node.getRoleName() == "combo box"))
    subprocess.run(["xdotool", "key", "End", "Return"], check=True)
    fields = fields_in(dialog)
    assert len(fields) == 5, len(fields)
    for field, value in zip(fields, (title, command, "relative/path" if check_cwd_error else "/tmp", run_as, pattern)):
        fill(field, value)
    if check_cwd_error:
        click("Save", "push button")
        find("Working directory must be an absolute path", "label")
        click("Close", "push button")
        fill(fields[2], "/tmp")
    if keep_open:
        click("Keep terminal open after the command finishes", "check box")
    click("Save", "push button")


def open_pin_editor(title):
    click_node(find(title, "push button"), "3")
    click(EDIT_BUTTON, "push button")
    find(EDIT_DIALOG, "dialog")
    find(PANEL_CLICK_TIP, "label")
    find(TITLE_PATTERN_TIP, "label")


def add_wrapper_pin(title, window_title, pattern):
    wrapper = Path(os.environ["XDG_CONFIG_HOME"]) / (title.replace(" ", "-") + ".sh")
    wrapper.write_text('#!/bin/sh\nexec xfce4-terminal --disable-server --dynamic-title-mode=none --title="$1" --execute /bin/sleep 30\n')
    wrapper.chmod(0o700)
    click(ADD_BUTTON)
    fields = fields_in(find(ADD_DIALOG, "dialog"))
    assert len(fields) == 5, len(fields)
    for field, value in zip(fields, (title, "xfce4-terminal.desktop", "", str(wrapper), pattern)):
        fill(field, value)
    fill(find("Arguments"), f'"{window_title}"')
    if title == "Left app pin":
        fill(find("Pin icon"), "utilities-terminal")
    click("Save", "push button")


def window_geometry():
    info = subprocess.check_output(["wmctrl", "-lG"], text=True)
    return next((tuple(map(int, line.split()[2:6])) for line in info.splitlines()
                 if line.endswith(" Panel smoke terminal")), None)


def check_maximized_restore():
    title = "Maximized restore smoke"
    desktop_id = "launchpanel-maximized-smoke.desktop"
    desktop_file = Path(os.environ["XDG_DATA_HOME"]) / "applications" / desktop_id
    desktop_file.parent.mkdir(parents=True, exist_ok=True)
    desktop_file.write_text(
        "[Desktop Entry]\nType=Application\nName=Maximized restore smoke\n"
        f'Exec="{sys.executable}" "{Path(__file__).resolve()}" maximized-window\n'
        "StartupWMClass=LaunchPanelMaximizedSmoke\n"
    )
    click(ADD_BUTTON)
    dialog = find(ADD_DIALOG, "dialog")
    fields = fields_in(dialog)
    fill(fields[0], title)
    fill(fields[1], desktop_id)
    click("Restore window position and size", "check box")
    metrics = sorted((node for node in nodes(dialog) if node.getRoleName() == "spin button" and node.name != "Font size"),
                     key=lambda node: node.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).x)
    assert len(metrics) == 4, metrics
    wanted = (380, 240, 450, 320)
    for field, value in zip(metrics, wanted):
        field.queryValue().currentValue = value
    click("Save", "push button")
    assert persisted_geometry(title) == ";".join(map(str, wanted)) + ";"
    click(title, "push button")
    find(title, "frame")

    # The window manager must get a chance to process the unmaximize/move/maximize cycle.
    time.sleep(.6)
    state = subprocess.check_output(["xprop", "-name", title, "_NET_WM_STATE"], text=True)
    assert all(f"_NET_WM_STATE_MAXIMIZED_{axis}" in state for axis in ("HORZ", "VERT")), state
    subprocess.run(["wmctrl", "-r", title, "-b", "remove,maximized_vert,maximized_horz"], check=True)
    deadline = time.monotonic() + 4
    while True:
        info = subprocess.check_output(["wmctrl", "-lG"], text=True)
        xid, _, x, y, width, height, *_ = next(line.split() for line in info.splitlines()
                                              if line.endswith(f" {title}"))
        extents = subprocess.check_output(["xprop", "-id", xid, "_NET_FRAME_EXTENTS"], text=True)
        left, right, top, bottom = map(int, extents.split("=", 1)[1].split(","))
        # wmctrl reports client size, and adds the reparenting offset twice.
        actual = (int(x) - 2 * left, int(y) - 2 * top,
                  int(width) + left + right, int(height) + top + bottom)
        if all(abs(a - b) <= 8 for a, b in zip(actual, wanted)):
            print(f"A maximized window kept its state and restored the pin geometry: {actual}.")
            break
        assert time.monotonic() < deadline, (actual, wanted)
        time.sleep(.1)
    subprocess.run(["wmctrl", "-c", title], check=True)


if sys.argv[1:] == ["maximized-window"]:
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk

    window = Gtk.Window(title="Maximized restore smoke")
    window.set_wmclass("launchpanel-maximized-smoke", "LaunchPanelMaximizedSmoke")
    window.set_default_size(360, 250)
    window.maximize()
    window.connect("destroy", Gtk.main_quit)
    window.show_all()
    Gtk.main()
    sys.exit(0)

if sys.argv[1:] == ["check-maximized"]:
    check_maximized_restore()
    sys.exit(0)


if len(sys.argv) > 1 and sys.argv[1] == "check-pin":
    find("Panel smoke terminal", "push button")
    assert persisted_titles() == ["true", "Panel smoke terminal"]
    assert_pin_positions("true", "Panel smoke terminal")
    print("Pins and drag order survived the panel restart.")
    assert not config_file().getboolean("LaunchPanel", "show-dividers")
    assert not config_file().getboolean("LaunchPanel", "collapse-on-mouseout")
    assert not config_file().getboolean("LaunchPanel", "signal-events")
    assert_pin_gap("true", "Panel smoke terminal", False)
    open_pin_editor("true")
    assert not find(SHOW_DIVIDERS, "check box").getState().contains(pyatspi.STATE_CHECKED)
    click(SHOW_DIVIDERS, "check box")
    click(SIGNAL_EVENTS, "check box")
    click("Save", "push button")
    assert_pin_gap("true", "Panel smoke terminal", True)
    assert_pin_gap(ADD_BUTTON, "true", True)
    assert_divider_contrast("true", "Panel smoke terminal")
    assert_panel_divider_count(3)
    assert config_file().getboolean("LaunchPanel", "show-dividers")
    assert config_file().getboolean("LaunchPanel", "signal-events")
    print("The global divider setting survived restart and could be re-enabled from another pin.")
    add_terminal_pin("Second capture terminal", "sleep 30", "^second capture terminal$")
    click("Panel smoke terminal", "push button")
    find("Panel smoke terminal", "frame")
    click(ADD_BUTTON, "push button")
    find(ADD_DIALOG, "dialog")
    click("Second capture terminal", "push button")
    find("Second capture terminal", "frame")
    find(ADD_DIALOG, "dialog")
    click("Cancel", "push button")
    print("Another panel pin opened while the add dialog stayed open.")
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
    assert persisted_geometry("true") is None
    print("Capture all saved both open pins, skipped the closed pin, and honored Cancel.")
    add_wrapper_pin("Left app pin", "Left browser test", r"^left browser test(?: \([0-9]+\))?$")
    add_wrapper_pin("Right app pin", "Right browser test", "^right browser test$")
    for pin_name, window_title in (("Left app pin", "Left browser test"), ("Right app pin", "Right browser test")):
        click(pin_name, "push button")
        find(window_title, "frame")
    open_pin_editor("true")
    click(COLLAPSE_ON_MOUSEOUT, "check box")
    click("Save", "push button")
    subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
    time.sleep(.2)
    pins = [find(title, "push button") for title in ("Left app pin", "Right app pin", "true")]
    widths = [pin.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width for pin in pins]
    bounds = find(ADD_BUTTON, "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
    subprocess.run(["xdotool", "mousemove", str(bounds.x + bounds.width // 2),
                    str(bounds.y + bounds.height // 2)], check=True)
    for index, (pin, width) in enumerate(zip(pins, widths)):
        assert_pin_width(pin, width, index < 2)
    open_pin_editor("true")
    click(COLLAPSE_ON_MOUSEOUT, "check box")
    click("Save", "push button")
    print("Both running pins expanded together while the stopped pin stayed icon-only.")
    left_id = subprocess.check_output(["xdotool", "search", "--name", "^Left browser test$"], text=True).splitlines()[0]
    subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
    assert_pin_pulse(find("Left app pin", "push button"),
                     lambda: subprocess.run(["xdotool", "set_window", "--urgency", "1", left_id], check=True))
    subprocess.run(["xdotool", "set_window", "--urgency", "0", left_id], check=True)
    print("A window attention request pulsed its pin when Signal events was enabled.")
    open_pin_editor("Left app pin")
    fill(find(UNREAD_COUNT_PATTERN, "text"), r"\(([0-9]+)\)")
    click("Save", "push button")
    subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
    rename_left = lambda title: subprocess.run(["xdotool", "set_window", "--name", title, left_id], check=True)
    left_pin = find("Left app pin", "push button")
    base_width = left_pin.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width
    assert_pin_pulse(left_pin, lambda: rename_left("Left browser test (7)"))
    assert_pin_width(left_pin, base_width, True)
    assert "Unread: (7)" in left_pin.description, left_pin.description
    rename_left("Left browser test (0)")
    assert_pin_width(left_pin, base_width, False)
    assert "Unread:" not in left_pin.description, left_pin.description
    rename_left("Left browser test")
    print("A title change pulsed the pin and its optional unread count disappeared at zero.")
    click("Left app pin", "push button")
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        if subprocess.check_output(["xdotool", "getactivewindow", "getwindowname"], text=True).strip() == "Left browser test":
            break
        time.sleep(.1)
    else:
        raise RuntimeError("The left pin did not activate its own window.")
    wins = subprocess.check_output(["wmctrl", "-l"], text=True).splitlines()
    assert sum(line.endswith(" Left browser test") for line in wins) == 1, wins
    print("Wrappers launched two windows of the same app; the title pattern selected the right one without a duplicate.")
    subprocess.run(["wmctrl", "-n", "3"], check=True)
    subprocess.run(["xfconf-query", "-c", "xfce4-panel", "-p", "/plugins/plugin-1/include-all-workspaces",
                    "-n", "-t", "bool", "-s", "true"], check=True)
    open_pin_editor("Left app pin")
    workspace_entry = workspaces_field(find(EDIT_DIALOG, "dialog"))
    fill(workspace_entry, "1,0")
    click("Save", "push button")
    find("Invalid workspace list", "label")
    click("Close", "push button")
    fill(workspace_entry, "1, 3, 1")
    click("Select icon ▾")
    subprocess.run(["xdotool", "type", "Left browser test"], check=True)
    time.sleep(.4)
    click("Window: Left browser test", "table cell")
    click("Show only in LaunchPanel", "check box")
    click("Save", "push button")
    config = config_file()
    left_pin = next(pin for pin in config["Pins"]["order"].split(";")
                    if pin and config[pin]["title"] == "Left app pin")
    assert config[left_pin]["workspaces"] == "1,3"
    snapshot = Path(config[left_pin]["icon"])
    assert snapshot.parent == Path(os.environ["XDG_DATA_HOME"]) / "launchpanel" / "icons"
    assert snapshot.read_bytes().startswith(b"\x89PNG")
    assert config[left_pin]["arguments"] == '"Left browser test"'
    assert_visibility("Left app pin", "push button", True)
    assert find("Left app pin", "push button").description == "Only in LaunchPanel"
    assert_visibility("Left browser test", "toggle button", False)
    assert_visibility("Right browser test", "toggle button", True)
    subprocess.run(["wmctrl", "-s", "1"], check=True)  # EWMH is zero-based; this is workspace 2.
    assert_visibility("Left app pin", "push button", False)
    assert_visibility("Left browser test", "toggle button", True)
    assert_visibility("Right app pin", "push button", True)
    subprocess.run(["wmctrl", "-s", "2"], check=True)
    assert_visibility("Left app pin", "push button", True)
    assert_visibility("Left browser test", "toggle button", False)
    subprocess.run(["wmctrl", "-s", "0"], check=True)
    print("Workspace CSV rejected invalid input, filtered the pin, and kept its window reachable from Window Buttons.")
    left_id = subprocess.check_output(["xdotool", "search", "--name", "^Left browser test$"], text=True).splitlines()[0]
    subprocess.run(["xdotool", "windowminimize", left_id], check=True)
    deadline = time.monotonic() + 4
    while find("Left app pin", "push button").description != "Minimized; only in LaunchPanel":
        assert time.monotonic() < deadline
        time.sleep(.1)
    assert_visibility("Left browser test", "toggle button", False)
    click("Left app pin", "push button")
    deadline = time.monotonic() + 4
    while subprocess.check_output(["xdotool", "getactivewindow"], text=True).strip() != left_id:
        assert time.monotonic() < deadline
        time.sleep(.1)
    open_pin_editor("Left app pin")
    assert find("Show only in LaunchPanel", "check box").getState().contains(pyatspi.STATE_CHECKED)
    workspace_entry = workspaces_field(find(EDIT_DIALOG, "dialog"))
    assert workspace_entry.queryText().getText(0, -1) == "1,3"
    fill(workspace_entry, "")
    click("Show only in LaunchPanel", "check box")
    click("Save", "push button")
    assert_visibility("Left browser test", "toggle button", True)
    assert "workspaces" not in config_file()[left_pin]
    assert not find("Left app pin", "push button").description
    print("LaunchPanel-only hid just the matching task button; the minimized window restored from its pin.")
    open_pin_editor("Left app pin")
    click("Prevent closing (sometimes)", "check box")
    click("Save", "push button")
    config = config_file()
    left_id = next(pin for pin in config["Pins"]["order"].split(";")
                   if pin and config[pin]["title"] == "Left app pin")
    assert config[left_id].getboolean("prevent-close")
    click_node(find("Left app pin", "push button"), "3")
    menu = find("Left app pin", "dialog")
    assert not next(node for node in nodes(menu) if node.name == "Close").getState().contains(pyatspi.STATE_SENSITIVE)
    click_node(next(node for node in nodes(menu) if node.name == "Cancel"))
    subprocess.run(["xfconf-query", "-c", "xfce4-panel", "-p", "/plugins/plugin-1/middle-click",
                    "-n", "-t", "uint", "-s", "1"], check=True)
    click_node(find("Left browser test", "toggle button"), "2")
    time.sleep(.2)
    find("Left browser test", "frame")
    click_node(find("Left browser test", "toggle button"), "3")
    subprocess.run(["xdotool", "key", "--delay", "150", "End", "Return", "Escape", "Escape"], check=True)
    find("Left browser test", "frame")
    open_pin_editor("Left app pin")
    assert find("Prevent closing (sometimes)", "check box").getState().contains(pyatspi.STATE_CHECKED)
    click("Prevent closing (sometimes)", "check box")
    click("Save", "push button")
    print("Prevent closing disabled the pin action and blocked the XFCE task button's close actions.")
    click_node(find("Left app pin", "push button"), "3")
    menu = find("Left app pin", "dialog")
    click_node(next(node for node in nodes(menu) if node.name == "Close"))
    deadline = time.monotonic() + 4
    while True:
        wins = subprocess.check_output(["wmctrl", "-l"], text=True).splitlines()
        if not any(line.endswith(" Left browser test") for line in wins):
            break
        assert time.monotonic() < deadline, wins
        time.sleep(.1)
    assert any(line.endswith(" Right browser test") for line in wins), wins
    assert "Left app pin" in persisted_titles()
    click_node(find("Left app pin", "push button"), "3")
    menu = find("Left app pin", "dialog")
    assert not next(node for node in nodes(menu) if node.name == "Close").getState().contains(pyatspi.STATE_SENSITIVE)
    click_node(next(node for node in nodes(menu) if node.name == "Cancel"))
    print("Close only closed the matching window, kept the pin, and became disabled once it was closed.")
    add_terminal_pin("Hold terminal test", "true", keep_open=True)
    config = config_file()
    assert any(config[pin].getboolean("keep-open", fallback=False)
               for pin in config["Pins"]["order"].split(";") if pin and config[pin]["title"] == "Hold terminal test")
    click("Hold terminal test", "push button")
    find("Hold terminal test", "frame")
    time.sleep(.5)
    assert any(line.endswith(" Hold terminal test") for line in
               subprocess.check_output(["wmctrl", "-l"], text=True).splitlines())
    subprocess.run(["wmctrl", "-c", "Hold terminal test"], check=True)
    print("The hold checkbox persisted and kept the terminal open after its command exited.")
    desktop_id = "launchpanel-smoke-app.desktop"
    desktop_file = Path(os.environ["XDG_DATA_HOME"]) / "applications" / desktop_id
    desktop_file.parent.mkdir(parents=True, exist_ok=True)
    desktop_file.write_text(
        "[Desktop Entry]\nType=Application\nName=LaunchPanel smoke app\n"
        "Exec=xmessage -name LaunchPanelSmokeApp test\nStartupWMClass=LaunchPanelSmokeApp\n"
    )
    with subprocess.Popen(["xmessage", "-name", "LaunchPanelSmokeApp", "-title", "Pin this window", "test"]) as app:
        try:
            click_node(find("Pin this window", "toggle button"), "3")
            # Wnck's popup does not expose its items in the AT-SPI desktop tree.
            subprocess.run(["xdotool", "key", "--delay", "150", "Home", "Return"], check=True)
            dialog = find(ADD_DIALOG, "dialog")
            title, target = fields_in(dialog)[:2]
            assert title.queryText().getText(0, -1) == "Pin this window"
            assert target.queryText().getText(0, -1) == desktop_id
            click("Save", "push button")
            config = config_file()
            assert any(config[pin]["target"] == desktop_id and config[pin]["title"] == "Pin this window"
                       for pin in config["Pins"]["order"].split(";") if pin)
        finally:
            app.terminate()
    print("The running app’s right-click menu prefilled its title and desktop launcher and saved a pin.")
    entry = desktop_file.with_name("launchpanel-touch.desktop")
    entry.write_text("[Desktop Entry]\nType=Application\nName=Touch\nExec=/usr/bin/touch --\n")
    for label, target in (("Bin args", "/usr/bin/touch"), ("ID args", entry.name)):
        marker = Path(os.environ["XDG_CONFIG_HOME"]) / (label + " %f $USER")
        click(ADD_BUTTON)
        fields = fields_in(find(ADD_DIALOG, "dialog"))
        fill(fields[0], label)
        fill(fields[1], target)
        fill(find("Arguments"), f'"{marker}"')
        click("Save", "push button")
        click(label, "push button")
        deadline = time.monotonic() + 3
        while not marker.exists():
            assert time.monotonic() < deadline, marker
            time.sleep(.05)
    print("Binaries and desktop IDs preserved spaces, literal percent codes and dollar signs.")
    add_terminal_pin("Root shell configuration", "", run_as="root", check_cwd_error=True)
    config = config_file()
    pin_id = next(pin for pin in config["Pins"]["order"].split(";")
                  if pin and config[pin]["title"] == "Root shell configuration")
    assert (config[pin_id]["target"], config[pin_id]["run-as"], config[pin_id]["cwd"]) == ("", "root", "/tmp")
    print("The dialog explained the relative directory error and accepted a blank Run As command without launching it.")
    add_terminal_pin("Missing terminal command", "/nonexistent/xfce-pin-smoke")
    click("Missing terminal command", "push button")
    find("Terminal command failed", "label")
    find("Missing terminal command exited with status 127.", "label")
    print("Missing terminal command produced a visible error dialog.")
    sys.exit(0)

find(ADD_BUTTON, "push button")
assert_panel_divider_count(0)
click(ADD_BUTTON)
dialog = find(ADD_DIALOG, "dialog")
assert_centered(dialog)
find(PANEL_CLICK_TIP, "label")
find(BINARY_TIP, "label")
find(ADD_PIN_TIP, "label")
find("Global:", "label")
assert find(SHOW_DIVIDERS, "check box").getState().contains(pyatspi.STATE_CHECKED)
assert not find(COLLAPSE_ON_MOUSEOUT, "check box").getState().contains(pyatspi.STATE_CHECKED)
assert not find(SIGNAL_EVENTS, "check box").getState().contains(pyatspi.STATE_CHECKED)
click(COLLAPSE_ON_MOUSEOUT, "check box")
keep_open = find("Keep terminal open after the command finishes", "check box")
assert keep_open.getState().contains(pyatspi.STATE_SHOWING)
assert not keep_open.getState().contains(pyatspi.STATE_SENSITIVE)
combo = next(node for node in nodes(dialog) if node.getRoleName() == "combo box")
click_node(combo)
subprocess.run(["xdotool", "key", "End", "Return"], check=True)
time.sleep(.2)
assert keep_open.getState().contains(pyatspi.STATE_SENSITIVE)
assert not any(node.name == BINARY_TIP and node.getState().contains(pyatspi.STATE_SHOWING) for node in nodes(dialog))
fields = fields_in(dialog)
assert len(fields) == 5, len(fields)
for field, value in zip(fields, ("Panel smoke terminal", "pwd; sleep 20", "/tmp")):
    fill(field, value)
find("Font size", "spin button").queryValue().currentValue = 14
click("Select icon ▾")
subprocess.run(["xdotool", "type", "utilities-terminal"], check=True)
time.sleep(.4)
click("utilities-terminal", "table cell")
assert find("Pin icon").queryText().getText(0, -1) == "utilities-terminal"
click("Choose icon…", "push button")
find("Choose pin icon")
subprocess.run(["xdotool", "key", "Escape"], check=True)
time.sleep(.2)
fill(find("Pin icon"), "utilities-terminal")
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

assert config_file().getboolean("LaunchPanel", "collapse-on-mouseout")
subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
assert_pin_width(button, closed_width, False)
def hover_terminal_button(role):
    bounds = find("Panel smoke terminal", role).queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
    subprocess.run(["xdotool", "mousemove", str(bounds.x + bounds.width // 2),
                    str(bounds.y + bounds.height // 2)], check=True)


hover_terminal_button("toggle button")
time.sleep(.2)
assert_pin_width(button, closed_width, False)
hover_terminal_button("push button")
assert_pin_width(button, closed_width, True)
hover_terminal_button("toggle button")
assert_pin_width(button, closed_width, False)
print("Only LaunchPanel hover expanded the pin; moving to regular Window Buttons collapsed it.")
subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
assert_pin_width(button, closed_width, False)
assert_pin_pulse(button, lambda: subprocess.run(["wmctrl", "-c", "Panel smoke terminal"], check=True))
assert_pin_width(button, closed_width, False)
print("A window close pulsed its collapsed pin without changing its width.")
click_node(button)
subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
assert_pin_width(button, closed_width, True)
assert_pin_width(button, closed_width, False)
print("Starting a new window briefly opened the titles even after the pointer left.")
find("Panel smoke terminal", "frame")
open_pin_editor("Panel smoke terminal")
click(COLLAPSE_ON_MOUSEOUT, "check box")
click("Save", "push button")
button = find("Panel smoke terminal", "push button")
subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
assert_pin_width(button, closed_width, True)
print("Turning off collapse on mouseout kept the running title visible.")

subprocess.run(["wmctrl", "-r", "Panel smoke terminal", "-e", "0,140,110,640,420"], check=True)
time.sleep(.4)
original = window_geometry()
assert original is not None
click_node(button, "3")
click(EDIT_BUTTON, "push button")
assert_centered(find(EDIT_DIALOG, "dialog"))
click("Capture Position and Size", "push button")
click("Save", "push button")
config = config_file()
terminal_id = config["Pins"]["order"].split(";")[0]
assert config[terminal_id]["font-size"] == "14"
assert config[terminal_id]["icon"] == "utilities-terminal"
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

click(ADD_BUTTON)
fields = fields_in(find(ADD_DIALOG, "dialog"))
assert len(fields) == 5, len(fields)
click("Browse…", "push button")
find("Select an executable")
subprocess.run(["xdotool", "key", "ctrl+l", "sleep", ".4", "key", "ctrl+a", "type", "/usr/bin/true"], check=True)
time.sleep(.5)  # Let GTK finish resolving the typed path before accepting.
click("Select", "push button")
deadline = time.monotonic() + 5
while time.monotonic() < deadline:
    if fields[1].queryText().getText(0, -1) == "/usr/bin/true":
        break
    time.sleep(.1)
else:
    root = pyatspi.Registry.getDesktop(0)
    values = [(node.name, node.queryText().getText(0, -1)) for node in nodes(root)
              if node.getRoleName() in {"text", "entry"} and node.getState().contains(pyatspi.STATE_SHOWING)]
    subprocess.run(["wmctrl", "-l"], check=False)
    raise RuntimeError(f"The executable chooser did not fill the binary entry: {values}")
click("Test Path", "push button")
find("The file exists and is readable and executable.", "label")
click("Close", "push button")
probe = Path(os.environ["XDG_CONFIG_HOME"]) / "file-permissions-test"
probe.touch(mode=0o600)
fill(fields[1], str(probe))
click("Test Path", "push button")
find("The file is not executable (+x).", "label")
click("Close", "push button")
probe.chmod(0o100)
click("Test Path", "push button")
find("The file is not readable.", "label")
click("Close", "push button")
fill(fields[1], "/usr/bin/true")
print("Test Path checked read and execute permissions without launching the file.")
click("Save", "push button")
assert any(config_file()[pin].get("target") == "/usr/bin/true"
           for pin in config_file()["Pins"]["order"].split(";") if pin)
print("The file chooser saved the executable path and the blank title became 'true'.")
for previous, current in ((None, "Panel smoke terminal"), ("Panel smoke terminal", "true"),
                          ("true", "Panel smoke terminal")):
    click_node(find(current, "push button"), "3")
    assert_visibility(current, "dialog", True)
    if previous:
        assert_visibility(previous, "dialog", False)
click("Cancel", "push button")
assert_visibility("Panel smoke terminal", "dialog", False)
print("Right-clicking another pin replaced its predecessor's context dialog.")
source = find("true", "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
target = button.queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
assert persisted_titles() == ["Panel smoke terminal", "true"]
assert_pin_positions("Panel smoke terminal", "true")
assert_pin_gap("Panel smoke terminal", "true", True)
assert_pin_gap(ADD_BUTTON, "Panel smoke terminal", True)
assert_panel_divider_count(3)
print("The new pin went at the far right.")
subprocess.run(["xdotool", "mousemove", str(source.x + source.width // 2), str(source.y + source.height // 2),
                "mousedown", "1", "sleep", ".1", "mousemove", str(source.x - 12), str(source.y + source.height // 2),
                "sleep", ".2", "mousemove", str(target.x + target.width // 2), str(target.y + target.height // 2),
                "sleep", ".3", "mouseup", "1"], check=True)
deadline = time.monotonic() + 3
while time.monotonic() < deadline:
    if persisted_titles() == ["true", "Panel smoke terminal"]:
        assert_pin_positions("true", "Panel smoke terminal")
        print("Drag reordered both pins to the right of the fixed plus and saved their positions.")
        break
    time.sleep(.1)
else:
    raise RuntimeError("Drag did not change the saved order.")
assert_pin_gap("true", "Panel smoke terminal", True)
open_pin_editor("true")
click(SHOW_DIVIDERS, "check box")
click("Cancel", "push button")
assert_pin_gap("true", "Panel smoke terminal", True)
open_pin_editor("true")
click(SHOW_DIVIDERS, "check box")
click("Save", "push button")
assert_pin_gap("true", "Panel smoke terminal", False)
assert_panel_divider_count(0)
assert not config_file().getboolean("LaunchPanel", "show-dividers")
open_pin_editor("true")
click(COLLAPSE_ON_MOUSEOUT, "check box")
click("Save", "push button")
subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
time.sleep(.2)
pins = [find(title, "push button") for title in ("Panel smoke terminal", "true")]
widths = [pin.queryComponent().getExtents(pyatspi.DESKTOP_COORDS).width for pin in pins]
for title in (ADD_BUTTON, "Panel smoke terminal", "true"):
    bounds = find(title, "push button").queryComponent().getExtents(pyatspi.DESKTOP_COORDS)
    subprocess.run(["xdotool", "mousemove", str(bounds.x + bounds.width // 2),
                    str(bounds.y + bounds.height // 2)], check=True)
    for index, (pin, width) in enumerate(zip(pins, widths)):
        assert_pin_width(pin, width, index == 0)
subprocess.run(["xdotool", "mousemove", "400", "380"], check=True)
for pin, width in zip(pins, widths):
    assert_pin_width(pin, width, False)
subprocess.run(["wmctrl", "-n", "2"], check=True)
subprocess.run(["wmctrl", "-s", "1"], check=True)
for index, (pin, width) in enumerate(zip(pins, widths)):
    assert_pin_width(pin, width, index == 0)
for pin, width in zip(pins, widths):
    assert_pin_width(pin, width, False)
subprocess.run(["wmctrl", "-s", "0"], check=True)
print("Switching workspaces previewed running titles and kept stopped pins icon-only.")
open_pin_editor("true")
click(COLLAPSE_ON_MOUSEOUT, "check box")
click("Save", "push button")
