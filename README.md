[![License](https://img.shields.io/badge/License-GPL%20v2-blue.svg)](https://gitlab.xfce.org/xfce/xfce4-panel/-/blob/master/COPYING)

# xfce4-panel


The Xfce Panel is part of the Xfce Desktop Environment and features 
application launchers, panel menus, a workspace switcher and more. Many 
aspects of the panel can be configured through the GUI, but also by GTK+ 
style properties and hidden Xfconf settings.

### LaunchPanel (experimental patch)

LaunchPanel adds a **+** button to **Window Buttons**. New app and terminal
pins appear to its right, can be reordered by dragging, and remember their
order. Right-click a pin to close its window, edit it, or remove it from
LaunchPanel. Closing a window keeps its pin. You can
still use the taskbar and open existing pins while the editor is open.
Right-click a running window in Window Buttons and choose **Add to LaunchPanel…**
to prefill its title and launcher. Review the fields and save to add the pin.

App pins accept a desktop ID or executable path, with an optional launch
wrapper. Use a window title pattern to distinguish windows of the same app.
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

