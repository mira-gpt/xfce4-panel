[![License](https://img.shields.io/badge/License-GPL%20v2-blue.svg)](https://gitlab.xfce.org/xfce/xfce4-panel/-/blob/master/COPYING)

# xfce4-panel


The Xfce Panel is part of the Xfce Desktop Environment and features 
application launchers, panel menus, a workspace switcher and more. Many 
aspects of the panel can be configured through the GUI, but also by GTK+ 
style properties and hidden Xfconf settings.

### LaunchPanel (experimental patch)

LaunchPanel adds a **+** button to **Window Buttons**. New app and terminal
pins appear at the end of LaunchPanel, can be reordered by dragging, and remember their
order. Right-click a pin to close its window, edit it, or remove it from
LaunchPanel. Closing a window keeps its pin. You can
still use the taskbar and open existing pins while the editor is open.
**Global → Show vertical dividers** puts separators between pins and at
both ends of the visible pin group, keeping each icon and title together.
It is enabled by default and saved per LaunchPanel instance.
**Global → Collapse on mouseout** keeps the icons visible and slides the
titles of running pins in together when the pointer enters LaunchPanel.
It slides them out when the pointer leaves, including when it moves to
the regular Window Buttons. Pins without a running window stay icon-only.
Starting a new app from a pin or switching workspaces also previews the
titles briefly; it does not open them periodically.
It is off by default, so running titles remain visible unless you opt in.
An already collapsed pin briefly lights up when its window closes.
**Global → Signal events (blink)** also highlights visible pins when their
windows request attention or change title. That option is off by default.
For apps such as Telegram that put a count in their window title, set a pin's
**Unread count pattern** to `\(([0-9]+)\)`. The first capture group supplies
the number. Positive counts stay visible beside the icon even when other
text is collapsed. A blank pattern, a missing match, or zero shows no count.

Pins, their order, and the Global options are stored in the standard Xfce
panel file `~/.config/xfce4/panel/tasklist-<id>.rc`, which Xfce Panel Profiles
includes with the panel layout. Back up `~/.config/autostart/xfce-panel-pin-*.desktop`
and any custom wrapper scripts separately. If upgrading an earlier local build,
copy its `.rc.pins` file to `.rc` once before starting the new panel; leave an
existing `.rc` in place.

**Prevent closing (sometimes)** blocks Window Buttons and LaunchPanel close actions for
windows matching a pin. It does not intercept the window manager's title bar
or shortcuts, app menus, crashes, or process termination.
**Show only in LaunchPanel** hides matching windows from this panel's normal
Window Buttons, including grouped entries. The expanded title is bold.
The pin and Alt+Tab still work.
**Show in workspaces** accepts workspace numbers starting at 1 (e.g.
`1,2,3`). Leave it blank to show the pin everywhere. This setting does not move
windows. If a pin is hidden on the current workspace, **Show only in
LaunchPanel** no longer hides its regular task button there.
Right-click a running window in Window Buttons and choose **Add to LaunchPanel…**
to prefill its title and launcher. Review the fields and save to add the pin.

App pins accept a desktop ID or executable path, with an optional launch
wrapper. The target identifies the application even when the wrapper starts
it. **Arguments** are passed to the wrapper if present, otherwise to the
binary or desktop entry's Exec command. Quote paths containing spaces.
There is no shell expansion. Leave blank for the original launch behavior.
Use a window title pattern to distinguish windows of the same app.
**Pin icon** accepts a theme name or absolute image path. **Select icon ▾**
searches open window icons first, then all icons in the current theme.
Selecting a window and saving the pin stores its icon as a PNG under
`$XDG_DATA_HOME/launchpanel/icons` so it survives closing the app. **Choose icon…**
opens the Xfce icon picker. Clear the field for automatic icons: direct and
wrapped apps use the matched window's icon, then the desktop entry's icon,
then a generic icon.
Custom icons override both and also apply to terminal windows and login entries.
**Font size** is per terminal pin, in points (0 inherits the terminal default).
Changes apply to newly launched terminals; existing shells stay open.
Terminal pins support a working directory, a command, and keeping the window
open after the command finishes. Saved window positions and sizes can be
captured one at a time or for all open pins. Run-as pins use the system's
existing sudo policy and cannot start automatically at login. A blank Run As
terminal command starts the target account's shell in the selected directory.

----

### Homepage

[Xfce4-panel documentation](https://docs.xfce.org/xfce/xfce4-panel/start)

### Changelog

See [NEWS](https://gitlab.xfce.org/xfce/xfce4-panel/-/blob/master/NEWS) for details on changes and fixes made in the current release.

### Source Code Repository

[Xfce4-panel source code](https://gitlab.xfce.org/xfce/xfce4-panel)

### Download a Release Tarball

[Xfce4-panel archive](https://archive.xfce.org/src/xfce/xfce4-panel)
    or
[Xfce4-panel tags](https://gitlab.xfce.org/xfce/xfce4-panel/-/tags)

### Installation

From source: 

    % cd xfce4-panel
    % ./autogen.sh
    % make
    % make install

From release tarball:

    % tar xf xfce4-panel-<version>.tar.bz2
    % cd xfce4-panel-<version>
    % ./configure
    % make
    % make install

### Reporting Bugs

Visit the [reporting bugs](https://docs.xfce.org/xfce/xfce4-panel/bugs) page to view currently open bug reports and instructions on reporting new bugs or submitting bugfixes.

