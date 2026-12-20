/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <errno.h>
#include <exo/exo.h>
#include <xfconf/xfconf.h>
#include <pwd.h>
#include <stdlib.h>
#include <unistd.h>
#include <gio/gdesktopappinfo.h>
#include <glib/gstdio.h>
#include <libwnck/libwnck.h>
#include <common/panel-private.h>
#include "tasklist-pins.h"
#include "tasklist-widget.h"

typedef struct
{
  GtkWidget *box;
  GtkWidget *editor;
  GtkWidget *end_divider;
  GWeakRef tasklist;
  GPtrArray *items;
  GtkCssProvider *divider_style;
  gchar *path;
  WnckScreen *screen;
  gboolean show_dividers, collapse_on_mouseout, signal_events, taskbar_hovered;
  guint title_preview_timeout;
} Pins;

typedef struct
{
  Pins *pins;
  gchar *id, *title, *target, *cwd, *run_as;
  gchar *wrapper, *arguments, *title_pattern, *count_pattern;
  gboolean custom_icon;
  gchar *icon;
  gint font_size;
  GtkWidget *image;
  GIcon *base_icon;
  GRegex *title_regex, *count_regex;
  GArray *workspaces;
  gboolean terminal, keep_open, autostart, link_opened, prevent_close, launchpanel_only;
  gboolean restore_geometry, title_available;
  gint x, y, width, height;
  gint64 launching_until;
  gulong window_xid;
  gulong geometry_xid;
  WnckWindowState geometry_maximized;
  guint pulse_timeout;
  GSubprocess *process;
  GDesktopAppInfo *application;
  GtkWidget *button, *label, *title_revealer, *count_label, *divider;
} Pin;

static const GtkTargetEntry pin_drag[] = {{ "application/x-xfce-tasklist-pin", GTK_TARGET_SAME_APP, 0 }};
/* One context dialog across LaunchPanel instances in this panel process. */
static GtkWidget *pin_context_dialog;

static gboolean
is_web (const gchar *text)
{
  g_autoptr (GUri) uri = g_uri_parse (text, G_URI_FLAGS_NONE, NULL);
  return uri && g_uri_get_host (uri) && *g_uri_get_host (uri) && !g_uri_get_userinfo (uri)
         && (g_str_equal (g_uri_get_scheme (uri), "https") || g_str_equal (g_uri_get_scheme (uri), "http"));
}

static GDesktopAppInfo *
desktop_app (const gchar *id)
{
  if (!g_str_has_suffix (id, ".desktop") || !g_regex_match_simple ("^[A-Za-z0-9_.-]+[.]desktop$", id, 0, 0))
    return NULL;
  return g_desktop_app_info_new (id);
}

static gboolean
is_local_exec (const gchar *target)
{
  return g_path_is_absolute (target) && g_file_test (target, G_FILE_TEST_IS_EXECUTABLE)
         && g_file_test (target, G_FILE_TEST_IS_REGULAR);
}

static GDesktopAppInfo *
pin_app (Pin *pin)
{
  if (!g_path_is_absolute (pin->target))
    return desktop_app (pin->target);

  g_autofree gchar *target = realpath (pin->target, NULL);
  if (!target)
    return NULL;
  GDesktopAppInfo *result = NULL;
  GList *apps = g_app_info_get_all ();
  for (GList *item = apps; item; item = item->next)
    {
      GAppInfo *app = item->data;
      if (!G_IS_DESKTOP_APP_INFO (app))
        continue;
      const gchar *field = g_app_info_get_executable (app);
      g_autofree gchar *executable = field ? g_find_program_in_path (field) : NULL;
      g_autofree gchar *real = executable ? realpath (executable, NULL) : NULL;
      if (g_strcmp0 (real, target) == 0)
        {
          result = G_DESKTOP_APP_INFO (g_object_ref (app));
          break;
        }
    }
  g_list_free_full (apps, g_object_unref);
  return result;
}

static gchar *
terminal_role (Pin *pin)
{
  return g_strconcat ("xfce-panel-pin-", pin->id, NULL);
}

static gboolean
uses_terminal (const Pin *pin)
{
  return pin->terminal || pin->run_as != NULL;
}

static gchar **
account_shell_command (const gchar *username, GError **error)
{
  struct passwd entry, *account = NULL;
  g_autofree gchar *buffer = NULL;
  int result = ERANGE;
  for (gsize size = 1024; result == ERANGE && size <= 1024 * 1024; size *= 2)
    {
      buffer = g_realloc (buffer, size);
      result = getpwnam_r (username, &entry, buffer, size, &account);
    }
  if (result != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (result),
                   _("Could not look up the shell for “%s”: %s"), username, g_strerror (result));
      return NULL;
    }
  if (!account)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("No user account named “%s” was found."), username);
      return NULL;
    }
  const gchar *shell = account->pw_shell && *account->pw_shell ? account->pw_shell : "/bin/sh";
  if (!g_path_is_absolute (shell))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   _("The shell configured for “%s” is not an absolute path. Enter a command explicitly."), username);
      return NULL;
    }
  gchar **command = g_new0 (gchar *, 2);
  command[0] = g_strdup (shell);
  return command;
}

static gchar **
run_as_command (Pin *pin, GError **error)
{
  g_auto (GStrv) command = NULL;
  if (!g_regex_match_simple ("^[A-Za-z_][A-Za-z0-9_.-]*[$]?\\z", pin->run_as, 0, 0))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, _("Enter a valid user name."));
      return NULL;
    }
  if (pin->terminal)
    {
      g_autofree gchar *text = g_strdup (pin->target);
      if (!*g_strstrip (text))
        return account_shell_command (pin->run_as, error);
      if (!g_shell_parse_argv (pin->target, NULL, &command, error))
        return NULL;
    }
  else
    {
      command = g_new0 (gchar *, 2);
      command[0] = g_strdup (pin->target);
    }
  if (!command[0] || !g_path_is_absolute (command[0]))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           _("Start the Run As command with an absolute executable path, such as /bin/bash."));
      return NULL;
    }
  return g_steal_pointer (&command);
}

static gboolean
desktop_with_arguments (Pin *pin)
{
  return pin->arguments && !pin->wrapper && !uses_terminal (pin)
         && !g_path_is_absolute (pin->target) && !is_web (pin->target);
}

static gchar **
pin_argv (Pin *pin, const gchar *status_path, GError **error)
{
  g_auto (GStrv) extra = NULL;
  if (pin->arguments && !pin->terminal &&
      !g_shell_parse_argv (pin->arguments, NULL, &extra, error))
    return NULL;
  if (pin->wrapper && (uses_terminal (pin) || is_web (pin->target) || !is_local_exec (pin->wrapper)))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           _("Enter an absolute path to an executable wrapper. Wrappers are only available for apps without Run as."));
      return NULL;
    }
  g_auto (GStrv) command = pin->run_as ? run_as_command (pin, error) : NULL;
  if (pin->run_as && !command)
    return NULL;
  GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
  if (uses_terminal (pin))
    {
      g_ptr_array_add (argv, g_strdup ("xfce4-terminal"));
      g_ptr_array_add (argv, g_strdup ("--disable-server"));
      if (pin->font_size)
        {
          XfconfChannel *channel = xfconf_channel_get ("xfce4-terminal");
          g_autofree gchar *name = xfconf_channel_get_string (channel, "/font-name", "Monospace 10");
          PangoFontDescription *font = pango_font_description_from_string (name);
          pango_font_description_set_size (font, pin->font_size * PANGO_SCALE);
          g_autofree gchar *description = pango_font_description_to_string (font);
          pango_font_description_free (font);
          g_ptr_array_add (argv, g_strconcat ("--font=", description, NULL));
        }
      if (pin->icon)
        g_ptr_array_add (argv, g_strconcat ("--icon=", pin->icon, NULL));
      g_ptr_array_add (argv, g_strdup ("--dynamic-title-mode=none"));
      if (pin->terminal && pin->keep_open)
        g_ptr_array_add (argv, g_strdup ("--hold"));
      g_autofree gchar *role = terminal_role (pin);
      g_ptr_array_add (argv, g_strconcat ("--role=", role, NULL));
      g_ptr_array_add (argv, g_strconcat ("--title=", pin->title, NULL));
      g_ptr_array_add (argv, g_strconcat ("--working-directory=", pin->terminal ? pin->cwd : "/", NULL));
      if (*pin->target || pin->run_as)
        {
          g_ptr_array_add (argv, g_strdup ("--execute"));
          if (status_path)
            {
              g_ptr_array_add (argv, g_strdup ("/bin/sh"));
              g_ptr_array_add (argv, g_strdup ("-c"));
              g_ptr_array_add (argv, g_strdup ("report=$1; shift; \"$@\"; status=$?; "
                                               "printf '%s\\n' \"$status\" > \"$report\"; exit \"$status\""));
              g_ptr_array_add (argv, g_strdup ("xfce-panel-pin"));
              g_ptr_array_add (argv, g_strdup (status_path));
            }
          if (pin->run_as)
            {
              g_ptr_array_add (argv, g_strdup ("/usr/bin/sudo"));
              g_ptr_array_add (argv, g_strdup ("-u"));
              g_ptr_array_add (argv, g_strdup (pin->run_as));
              g_ptr_array_add (argv, g_strdup ("--"));
              for (guint i = 0; command[i]; i++)
                g_ptr_array_add (argv, g_strdup (command[i]));
            }
          else
            {
              g_ptr_array_add (argv, g_strdup ("/bin/sh"));
              g_ptr_array_add (argv, g_strdup ("-c"));
              g_ptr_array_add (argv, g_strdup (pin->target));
            }
        }
    }
  else if (pin->wrapper)
    g_ptr_array_add (argv, g_strdup (pin->wrapper));
  else
    {
      gboolean web = is_web (pin->target);
      if (!g_path_is_absolute (pin->target))
        g_ptr_array_add (argv, g_strdup (web ? "gio" : "gtk-launch"));
      if (web)
        g_ptr_array_add (argv, g_strdup ("open"));
      g_ptr_array_add (argv, g_strdup (pin->target));
    }
  for (guint i = 0; extra && extra[i]; i++)
    g_ptr_array_add (argv, g_strdup (extra[i]));
  g_ptr_array_add (argv, NULL);
  return (gchar **) g_ptr_array_free (argv, FALSE);
}

static WnckWindow *
find_pin_window (Pin *pin, WnckWindow *only)
{
  gboolean terminal = uses_terminal (pin);
  if ((!only && !pin->pins->screen) || (!terminal && is_web (pin->target))
      || (pin->title_pattern && !pin->title_regex))
    return NULL;

  GDesktopAppInfo *app = pin->application;
  const gchar *pid = pin->process ? g_subprocess_get_identifier (pin->process) : NULL;
  if (!terminal && !app && !pid && !pin->title_regex)
    return NULL;
  g_autofree gchar *role = terminal ? terminal_role (pin) : NULL;
  const gchar *id = app ? g_app_info_get_id (G_APP_INFO (app)) : NULL;
  g_autofree gchar *fallback = id && g_str_has_suffix (id, ".desktop") ? g_strndup (id, strlen (id) - strlen (".desktop")) : NULL;
  const gchar *expected = terminal ? "Xfce4-terminal" : app ? g_desktop_app_info_get_startup_wm_class (app) : NULL;
  if (!expected || !*expected)
    expected = fallback;

  WnckWindow *minimized = NULL;
  GList selected = { .data = only };
  GList *windows = only ? &selected : g_list_last (wnck_screen_get_windows_stacked (pin->pins->screen));
  for (GList *item = windows; item; item = item->prev)
    {
      WnckWindow *window = item->data;
      const gchar *klass = wnck_window_get_class_group_name (window);
      const gchar *instance = wnck_window_get_class_instance_name (window);
      const gchar *name = wnck_window_get_name (window);
      if (!wnck_window_is_skip_tasklist (window)
          && ((pid && wnck_window_get_pid (window) == g_ascii_strtoll (pid, NULL, 10))
              || (expected && ((klass && g_ascii_strcasecmp (klass, expected) == 0)
                               || (instance && g_ascii_strcasecmp (instance, expected) == 0)))
              || (!terminal && !expected && pin->title_regex))
          && (!pin->title_regex || (name && g_regex_match (pin->title_regex, name, 0, NULL)))
          && (!role || g_strcmp0 (role, wnck_window_get_role (window)) == 0))
        {
          if (only || !wnck_window_is_minimized (window))
            return window;
          if (!minimized)
            minimized = window;
        }
    }
  return minimized;
}

static WnckWindow *
pin_window (Pin *pin)
{
  return find_pin_window (pin, NULL);
}

static GArray *
parse_workspaces (const gchar *text)
{
  g_autoptr (GArray) numbers = g_array_new (FALSE, FALSE, sizeof (guint));
  g_autofree gchar *trimmed = g_strdup (text ? text : "");
  if (*g_strstrip (trimmed))
    {
      g_auto (GStrv) parts = g_strsplit (trimmed, ",", -1);
      for (guint i = 0; parts[i]; i++)
        {
          guint64 number;
          if (!g_ascii_string_to_unsigned (g_strstrip (parts[i]), 10, 1, G_MAXINT, &number, NULL))
            return NULL;
          guint index = (guint) number;
          gboolean duplicate = FALSE;
          for (guint j = 0; j < numbers->len; j++)
            if (g_array_index (numbers, guint, j) == index)
              {
                duplicate = TRUE;
                break;
              }
          if (!duplicate)
            g_array_append_val (numbers, index);
        }
    }
  return g_steal_pointer (&numbers);
}

static gchar *
workspace_csv (const Pin *pin)
{
  GString *csv = g_string_new (NULL);
  for (guint i = 0; pin->workspaces && i < pin->workspaces->len; i++)
    g_string_append_printf (csv, "%s%u", i ? "," : "", g_array_index (pin->workspaces, guint, i));
  return g_string_free (csv, FALSE);
}

static gboolean
pin_on_workspace (const Pin *pin, WnckWorkspace *workspace)
{
  if (!workspace || !pin->workspaces || !pin->workspaces->len)
    return TRUE;
  guint number = (guint) wnck_workspace_get_number (workspace) + 1;
  for (guint i = 0; i < pin->workspaces->len; i++)
    if (g_array_index (pin->workspaces, guint, i) == number)
      return TRUE;
  return FALSE;
}

gboolean
tasklist_pins_prevents_close (GtkWidget *box, WnckWindow *window)
{
  if (!window)
    return FALSE;
  Pins *pins = box ? g_object_get_data (G_OBJECT (box), "tasklist-pins") : NULL;
  for (guint i = 0; pins && i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      if (pin->prevent_close && find_pin_window (pin, window))
        return TRUE;
    }
  return FALSE;
}

gboolean
tasklist_pins_hide_from_tasklist (GtkWidget *box, WnckWindow *window)
{
  if (!window)
    return FALSE;
  Pins *pins = box ? g_object_get_data (G_OBJECT (box), "tasklist-pins") : NULL;
  WnckWorkspace *active = wnck_screen_get_active_workspace (wnck_window_get_screen (window));
  for (guint i = 0; pins && i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      if (pin->launchpanel_only && pin_on_workspace (pin, active) && find_pin_window (pin, window))
        return TRUE;
    }
  return FALSE;
}

gboolean
tasklist_pins_has_title_filter (GtkWidget *box)
{
  Pins *pins = box ? g_object_get_data (G_OBJECT (box), "tasklist-pins") : NULL;
  for (guint i = 0; pins && i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      if (pin->launchpanel_only && pin->title_regex)
        return TRUE;
    }
  return FALSE;
}

static void
refresh_tasklist (Pins *pins)
{
  g_autoptr (GObject) tasklist = g_weak_ref_get (&pins->tasklist);
  if (tasklist)
    xfce_tasklist_refresh_visibility (XFCE_TASKLIST (tasklist));
}

static void
refresh_pin_visibility (Pins *pins)
{
  WnckWorkspace *active = pins->screen ? wnck_screen_get_active_workspace (pins->screen) : NULL;
  gboolean has_visible_pin = FALSE;
  for (guint i = 0; i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      gboolean visible = pin_on_workspace (pin, active);
      gtk_widget_set_visible (pin->button, visible);
      gtk_widget_set_visible (pin->divider, visible && pins->show_dividers);
      has_visible_pin |= visible;
    }
  gtk_widget_set_visible (pins->end_divider, has_visible_pin && pins->show_dividers);
}

static void
workspace_layout_changed (WnckScreen *screen, WnckWorkspace *workspace, GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  refresh_pin_visibility (pins);
  refresh_tasklist (pins);
}

static void
update_pin_title (Pin *pin)
{
  Pins *pins = pin->pins;
  GtkRevealer *revealer = GTK_REVEALER (pin->title_revealer);
  gtk_revealer_set_transition_duration (revealer, pins->collapse_on_mouseout ? 120 : 0);
  gtk_revealer_set_reveal_child (revealer,
                                 pin->title_available
                                 && (!pins->collapse_on_mouseout || pins->taskbar_hovered
                                     || pins->title_preview_timeout));
}

static void
update_all_pin_titles (Pins *pins)
{
  for (guint i = 0; i < pins->items->len; i++)
    update_pin_title (g_ptr_array_index (pins->items, i));
}

static gboolean
end_title_preview (gpointer data)
{
  Pins *pins = data;
  pins->title_preview_timeout = 0;
  update_all_pin_titles (pins);
  return G_SOURCE_REMOVE;
}

static void
cancel_title_preview (Pins *pins)
{
  if (pins->title_preview_timeout)
    {
      g_source_remove (pins->title_preview_timeout);
      pins->title_preview_timeout = 0;
    }
}

static void
preview_pin_titles (Pins *pins)
{
  if (!pins->collapse_on_mouseout)
    return;
  cancel_title_preview (pins);
  pins->title_preview_timeout = g_timeout_add (800, end_title_preview, pins);
  update_all_pin_titles (pins);
}

static void
workspace_changed (WnckScreen *screen, WnckWorkspace *workspace, GtkWidget *box)
{
  workspace_layout_changed (screen, workspace, box);
  preview_pin_titles (g_object_get_data (G_OBJECT (box), "tasklist-pins"));
}

static void
set_taskbar_hovered (Pins *pins, gboolean hovered)
{
  if (pins->taskbar_hovered == hovered)
    return;
  pins->taskbar_hovered = hovered;
  if (pins->collapse_on_mouseout)
    update_all_pin_titles (pins);
}

static void
taskbar_pointer_position (GtkWidget *area, gdouble root_x, gdouble root_y, GtkWidget *box)
{
  GdkWindow *window = gtk_widget_get_window (area);
  if (!window)
    return;
  GtkAllocation allocation;
  gint x, y;
  gtk_widget_get_allocation (area, &allocation);
  gdk_window_get_origin (window, &x, &y);
  if (!gtk_widget_get_has_window (area))
    {
      x += allocation.x;
      y += allocation.y;
    }
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  set_taskbar_hovered (pins, root_x >= x && root_x < x + allocation.width
                            && root_y >= y && root_y < y + allocation.height);
}

static gboolean
taskbar_crossing (GtkWidget *area, GdkEventCrossing *event, GtkWidget *box)
{
  if (event->mode == GDK_CROSSING_NORMAL)
    taskbar_pointer_position (area, event->x_root, event->y_root, box);
  return FALSE;
}

static gboolean
taskbar_motion (GtkWidget *area, GdkEventMotion *event, GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  if (pins->collapse_on_mouseout && !pins->taskbar_hovered)
    taskbar_pointer_position (area, event->x_root, event->y_root, box);
  return FALSE;
}

static void
taskbar_unmapped (GtkWidget *area, GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  set_taskbar_hovered (pins, FALSE);
}

static void
apply_pin_geometry (Pin *pin, WnckWindow *window)
{
  wnck_window_set_geometry (window, WNCK_WINDOW_GRAVITY_STATIC,
                            WNCK_WINDOW_CHANGE_X | WNCK_WINDOW_CHANGE_Y
                            | WNCK_WINDOW_CHANGE_WIDTH | WNCK_WINDOW_CHANGE_HEIGHT,
                            pin->x, pin->y, pin->width, pin->height);
}

static const WnckWindowState maximized_axes = WNCK_WINDOW_STATE_MAXIMIZED_HORIZONTALLY
                                            | WNCK_WINDOW_STATE_MAXIMIZED_VERTICALLY;

static void
restore_pin_geometry (Pin *pin, WnckWindow *window)
{
  pin->launching_until = 0;
  WnckWindowState state = wnck_window_get_state (window) & maximized_axes;
  if (!state)
    {
      apply_pin_geometry (pin, window);
      return;
    }

  /* Xfwm may ignore geometry requests on maximized axes. Wait for its
   * state notification before moving, then maximize on the new monitor. */
  pin->geometry_xid = wnck_window_get_xid (window);
  pin->geometry_maximized = state;
  if (state == maximized_axes)
    wnck_window_unmaximize (window);
  else if (state & WNCK_WINDOW_STATE_MAXIMIZED_HORIZONTALLY)
    wnck_window_unmaximize_horizontally (window);
  else
    wnck_window_unmaximize_vertically (window);
}

static void
update_pin_status (Pin *pin, WnckWindow *window, gboolean minimized)
{
  const gchar *title = window && pin->count_regex ? wnck_window_get_name (window) : NULL;
  const gchar *status = pin->launchpanel_only
      ? (minimized ? _("Minimized; only in LaunchPanel") : _("Only in LaunchPanel"))
      : (minimized ? _("Minimized") : "");
  g_autofree gchar *description = NULL;
  g_autoptr (GMatchInfo) match = NULL;
  guint64 count = 0;
  if (title && g_regex_match (pin->count_regex, title, 0, &match))
    {
      g_autofree gchar *digits = g_match_info_fetch (match, 1);
      if (digits && *digits && digits[strspn (digits, "0123456789")] == '\0')
        g_ascii_string_to_unsigned (digits, 10, 0, G_MAXUINT64, &count, NULL);
    }

  if (count)
    {
      g_autofree gchar *text = count > 9999 ? g_strdup ("(9999+)")
                                          : g_strdup_printf ("(%" G_GUINT64_FORMAT ")", count);
      gtk_label_set_text (GTK_LABEL (pin->count_label), text);
      description = g_strdup_printf (_("Unread: %s%s%s"), text, *status ? "; " : "", status);
    }
  gtk_widget_set_visible (pin->count_label, count > 0);
  atk_object_set_description (gtk_widget_get_accessible (pin->button), description ? description : status);
}

static void
refresh_pins (GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  for (guint i = 0; i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      WnckWindow *window = pin_window (pin);
      gboolean minimized = window && wnck_window_is_minimized (window);
      if (!pin->custom_icon && !pin->terminal)
        {
          GdkPixbuf *live = window && !wnck_window_get_icon_is_fallback (window)
                            ? wnck_window_get_mini_icon (window) : NULL;
          GtkImage *image = GTK_IMAGE (pin->image);
          if (live)
            {
              if (gtk_image_get_storage_type (image) != GTK_IMAGE_PIXBUF || gtk_image_get_pixbuf (image) != live)
                gtk_image_set_from_pixbuf (image, live);
            }
          else if (gtk_image_get_storage_type (image) != GTK_IMAGE_GICON)
            gtk_image_set_from_gicon (image, pin->base_icon, GTK_ICON_SIZE_BUTTON);
        }
      pin->window_xid = window ? wnck_window_get_xid (window) : 0;
      pin->title_available = pin->link_opened || window != NULL;
      update_pin_title (pin);
      update_pin_status (pin, window, minimized);
      gtk_widget_set_opacity (pin->button, minimized ? 0.55 : 1.0);
      if (window && pin->launching_until > g_get_monotonic_time ())
        restore_pin_geometry (pin, window);
    }
}

static void
window_changed (WnckScreen *screen, WnckWindow *window, GtkWidget *box)
{
  refresh_pins (box);
}

static gboolean
clear_pin_pulse (gpointer data)
{
  Pin *pin = data;
  pin->pulse_timeout = 0;
  gtk_style_context_remove_class (gtk_widget_get_style_context (pin->button), "launchpanel-pulse");
  return G_SOURCE_REMOVE;
}

static void
pulse_pin (Pin *pin)
{
  if (pin->pulse_timeout)
    g_source_remove (pin->pulse_timeout);
  gtk_style_context_add_class (gtk_widget_get_style_context (pin->button), "launchpanel-pulse");
  pin->pulse_timeout = g_timeout_add (220, clear_pin_pulse, pin);
}

static void
pulse_window_pins (GtkWidget *box, WnckWindow *window, gboolean collapsed_only)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  gulong xid = wnck_window_get_xid (window);
  for (guint i = 0; i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      GtkRevealer *revealer = GTK_REVEALER (pin->title_revealer);
      if (!gtk_widget_get_mapped (pin->button)
          || (collapsed_only && (gtk_revealer_get_reveal_child (revealer)
                                 || gtk_revealer_get_child_revealed (revealer)))
          || (pin->window_xid != xid && !find_pin_window (pin, window)))
        continue;
      pulse_pin (pin);
    }
}

static void
window_closed (WnckScreen *screen, WnckWindow *window, GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  gulong xid = wnck_window_get_xid (window);
  for (guint i = 0; i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      if (pin->geometry_xid == xid)
        pin->geometry_xid = 0;
    }
  pulse_window_pins (box, window, TRUE);
  refresh_pins (box);
}

static void
window_state_changed (WnckWindow *window, WnckWindowState changed,
                      WnckWindowState state, GtkWidget *box)
{
  const WnckWindowState attention = WNCK_WINDOW_STATE_DEMANDS_ATTENTION | WNCK_WINDOW_STATE_URGENT;
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  if ((changed & maximized_axes) && !(state & maximized_axes))
    {
      gulong xid = wnck_window_get_xid (window);
      for (guint i = 0; i < pins->items->len; i++)
        {
          Pin *pin = g_ptr_array_index (pins->items, i);
          if (pin->geometry_xid != xid)
            continue;
          pin->geometry_xid = 0;
          apply_pin_geometry (pin, window);
          if (pin->geometry_maximized == maximized_axes)
            wnck_window_maximize (window);
          else if (pin->geometry_maximized & WNCK_WINDOW_STATE_MAXIMIZED_HORIZONTALLY)
            wnck_window_maximize_horizontally (window);
          else
            wnck_window_maximize_vertically (window);
        }
    }
  if (pins->signal_events && (state & attention) && !((state ^ changed) & attention))
    pulse_window_pins (box, window, FALSE);
  if (changed & WNCK_WINDOW_STATE_MINIMIZED)
    refresh_pins (box);
}

static void
window_name_changed (WnckWindow *window, GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  gboolean refreshed = FALSE;
  for (guint i = 0; i < pins->items->len; i++)
    if (((Pin *) g_ptr_array_index (pins->items, i))->title_regex)
      {
        refresh_pins (box);
        refreshed = TRUE;
        break;
      }
  gulong xid = wnck_window_get_xid (window);
  for (guint i = 0; i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      if (pin->window_xid != xid)
        continue;
      if (!refreshed && pin->count_regex)
        update_pin_status (pin, window, wnck_window_is_minimized (window));
      if (pins->signal_events && gtk_widget_get_mapped (pin->button))
        pulse_pin (pin);
    }
}

static void
watch_window (WnckWindow *window, GtkWidget *box)
{
  g_signal_connect_object (window, "state-changed", G_CALLBACK (window_state_changed), box, 0);
  g_signal_connect_object (window, "name-changed", G_CALLBACK (window_name_changed), box, 0);
  g_signal_connect_object (window, "icon-changed", G_CALLBACK (refresh_pins), box, G_CONNECT_SWAPPED);
}

static void
window_opened (WnckScreen *screen, WnckWindow *window, GtkWidget *box)
{
  watch_window (window, box);
  refresh_pins (box);
}

static void
watch_windows (GtkWidget *box, Pins *pins)
{
  if (pins->screen)
    return;
  pins->screen = panel_wnck_screen_get (panel_screen_get_number (gtk_widget_get_screen (box)));
  if (pins->screen)
    {
      for (GList *item = wnck_screen_get_windows (pins->screen); item; item = item->next)
        watch_window (item->data, box);
      g_signal_connect_object (pins->screen, "window-opened", G_CALLBACK (window_opened), box, 0);
      g_signal_connect_object (pins->screen, "window-closed", G_CALLBACK (window_closed), box, 0);
      g_signal_connect_object (pins->screen, "active-window-changed", G_CALLBACK (window_changed), box, 0);
      g_signal_connect_object (pins->screen, "active-workspace-changed", G_CALLBACK (workspace_changed), box, 0);
      g_signal_connect_object (pins->screen, "workspace-destroyed", G_CALLBACK (workspace_layout_changed), box, 0);
    }
  refresh_pin_visibility (pins);
  refresh_pins (box);
}

static void
show_widget_error (GtkWidget *widget, const gchar *summary, const gchar *detail)
{
  GtkWidget *toplevel = gtk_widget_get_toplevel (widget);
  GtkWidget *dialog = gtk_message_dialog_new (GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL,
      GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", summary);
  gtk_message_dialog_format_secondary_text (GTK_MESSAGE_DIALOG (dialog), "%s", detail);
  g_signal_connect_swapped (dialog, "response", G_CALLBACK (gtk_widget_destroy), dialog);
  gtk_widget_show (dialog);
}

static void
show_error (Pins *pins, const gchar *summary, const gchar *detail)
{
  show_widget_error (pins->box, summary, detail);
}

typedef struct
{
  GWeakRef button;
  gchar *title;
  gchar *status_path;
  gboolean terminal;
  gint64 deadline;
} PinLaunch;

static void
launch_finished (GObject *object, GAsyncResult *result, gpointer data)
{
  GSubprocess *process = G_SUBPROCESS (object);
  PinLaunch *launch = data;
  g_autoptr (GtkWidget) button = g_weak_ref_get (&launch->button);
  g_autofree gchar *status_text = NULL;
  gint status = 0;
  if (g_subprocess_wait_finish (process, result, NULL))
    {
      if (g_subprocess_get_if_exited (process))
        status = g_subprocess_get_exit_status (process);
      else if (g_subprocess_get_if_signaled (process) && !launch->terminal)
        status = 128 + g_subprocess_get_term_sig (process);
      if (launch->status_path && g_file_get_contents (launch->status_path, &status_text, NULL, NULL)
          && *status_text)
        status = (gint) g_ascii_strtoll (status_text, NULL, 10);
    }
  if (status && button && gtk_widget_get_parent (button) && g_get_monotonic_time () <= launch->deadline)
    {
      g_autofree gchar *detail = g_strdup_printf (_("%s exited with status %d."), launch->title, status);
      show_widget_error (button, launch->terminal ? _("Terminal command failed") : _("Application failed to start"), detail);
    }
  if (launch->status_path)
    g_unlink (launch->status_path);
  g_free (launch->status_path);
  g_free (launch->title);
  g_weak_ref_clear (&launch->button);
  g_free (launch);
}

static void append_exec_argument (GString *exec, const gchar *argument);

/* gtk-launch interprets additional arguments as URIs. Extend a private copy
 * of the desktop Exec instead, preserving the app's flags and field codes. */
static GKeyFile *
desktop_launch_file (Pin *pin, GError **error)
{
  g_autoptr (GDesktopAppInfo) app = desktop_app (pin->target);
  const gchar *path = app ? g_desktop_app_info_get_filename (app) : NULL;
  g_autoptr (GKeyFile) file = g_key_file_new ();
  if (!path)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("Desktop entry not found."));
      return NULL;
    }
  if (!g_key_file_load_from_file (file, path, G_KEY_FILE_NONE, error))
    return NULL;
  g_autofree gchar *command = g_key_file_get_string (file, "Desktop Entry", "Exec", error);
  g_auto (GStrv) args = NULL;
  if (!command || !g_shell_parse_argv (pin->arguments, NULL, &args, error))
    return NULL;
  g_autoptr (GString) exec = g_string_new (command);
  for (guint i = 0; args[i]; i++)
    append_exec_argument (exec, args[i]);
  g_key_file_set_string (file, "Desktop Entry", "Exec", exec->str);
  g_key_file_set_boolean (file, "Desktop Entry", "DBusActivatable", FALSE);
  return g_steal_pointer (&file);
}

static void
launch_pin (GtkButton *button, Pin *pin)
{
  if (pin->title_pattern && !pin->title_regex)
    {
      show_error (pin->pins, _("Invalid window title pattern"), _("Edit this pin and correct or clear its title pattern."));
      return;
    }
  WnckWindow *window = pin_window (pin);
  guint32 timestamp = gtk_get_current_event_time ();
  if (window)
    {
      WnckWorkspace *workspace = wnck_window_get_workspace (window);
      if (workspace && workspace != wnck_screen_get_active_workspace (pin->pins->screen))
        wnck_workspace_activate (workspace, timestamp);
      wnck_window_activate (window, timestamp);
      return;
    }

  g_autoptr (GError) error = NULL;
  gboolean terminal = uses_terminal (pin);
  gboolean web = !terminal && is_web (pin->target);
  gboolean started;
  if (pin->restore_geometry && !web)
    pin->launching_until = g_get_monotonic_time () + 15 * G_TIME_SPAN_SECOND;
  if (terminal || pin->wrapper || g_path_is_absolute (pin->target))
    {
      g_autofree gchar *status_path = NULL;
      if (terminal && (*pin->target || pin->run_as))
        {
          gint fd = g_file_open_tmp ("xfce-panel-pin-XXXXXX", &status_path, &error);
          if (fd >= 0)
            close (fd);
        }
      started = FALSE;
      if (!error)
        {
          g_auto (GStrv) argv = pin_argv (pin, status_path, &error);
          if (argv)
            {
              g_clear_object (&pin->process);
              pin->process = g_subprocess_newv ((const gchar *const *) argv, G_SUBPROCESS_FLAGS_NONE, &error);
              started = pin->process != NULL;
            }
        }
      if (started)
        {
          PinLaunch *launch = g_new0 (PinLaunch, 1);
          g_weak_ref_init (&launch->button, G_OBJECT (button));
          launch->title = g_strdup (pin->title);
          launch->terminal = terminal;
          launch->status_path = g_steal_pointer (&status_path);
          launch->deadline = pin->run_as ? G_MAXINT64 : g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
          g_subprocess_wait_async (pin->process, NULL, launch_finished, launch);
        }
      else if (status_path)
        g_unlink (status_path);
    }
  else
    {
      GdkDisplay *display = gtk_widget_get_display (GTK_WIDGET (button));
      g_autoptr (GdkAppLaunchContext) context = gdk_display_get_app_launch_context (display);
      gdk_app_launch_context_set_timestamp (context, timestamp);
      if (web)
        started = g_app_info_launch_default_for_uri (pin->target, G_APP_LAUNCH_CONTEXT (context), &error);
      else
        {
          g_autoptr (GKeyFile) file = desktop_with_arguments (pin) ? desktop_launch_file (pin, &error) : NULL;
          g_autoptr (GDesktopAppInfo) app = file ? g_desktop_app_info_new_from_keyfile (file)
                                                : error ? NULL : desktop_app (pin->target);
          started = app && g_app_info_launch (G_APP_INFO (app), NULL, G_APP_LAUNCH_CONTEXT (context), &error);
        }
    }
  if (!started)
    {
      pin->launching_until = 0;
      show_error (pin->pins, terminal ? _("Could not open terminal") : _("Could not open application"),
                  error ? error->message : _("The application is no longer installed."));
    }
  else
    {
      preview_pin_titles (pin->pins);
      if (web)
        {
          for (guint i = 0; i < pin->pins->items->len; i++)
            ((Pin *) g_ptr_array_index (pin->pins->items, i))->link_opened = FALSE;
          pin->link_opened = TRUE;
          refresh_pins (pin->pins->box);
        }
    }
}

static void
append_exec_argument (GString *exec, const gchar *argument)
{
  if (exec->len)
    g_string_append_c (exec, ' ');
  g_string_append_c (exec, '"');
  for (const gchar *c = argument; *c; c++)
    {
      if (*c == '%')
        g_string_append_c (exec, '%');
      if (strchr ("\"\\$`", *c))
        g_string_append_c (exec, '\\');
      g_string_append_c (exec, *c);
    }
  g_string_append_c (exec, '"');
}

static gboolean
save_private (GKeyFile *file, const gchar *path, GError **error)
{
  gsize length;
  g_autofree gchar *data = g_key_file_to_data (file, &length, error);
  return data && g_file_set_contents_full (path, data, length, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

static gboolean
set_autostart (Pin *pin, gboolean enabled, GError **error)
{
  g_autofree gchar *directory = g_build_filename (g_get_user_config_dir (), "autostart", NULL);
  g_autofree gchar *name = g_strdup_printf ("xfce-panel-pin-%s.desktop", pin->id);
  g_autofree gchar *path = g_build_filename (directory, name, NULL);
  if (enabled && pin->run_as)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, _("Run as pins cannot start automatically at login."));
      return FALSE;
    }
  if (!enabled)
    {
      if (g_unlink (path) == 0 || errno == ENOENT)
        return TRUE;
    }
  else if (g_mkdir_with_parents (directory, 0700) == 0)
    {
      g_autoptr (GKeyFile) file = g_key_file_new ();
      g_autoptr (GString) exec = g_string_new (NULL);
      if (desktop_with_arguments (pin))
        {
          g_autoptr (GKeyFile) desktop = desktop_launch_file (pin, error);
          if (!desktop)
            return FALSE;
          g_autofree gchar *line = g_key_file_get_string (desktop, "Desktop Entry", "Exec", NULL);
          g_string_append (exec, line);
          g_autofree gchar *cwd = g_key_file_get_string (desktop, "Desktop Entry", "Path", NULL);
          if (cwd)
            g_key_file_set_string (file, "Desktop Entry", "Path", cwd);
          if (g_key_file_get_boolean (desktop, "Desktop Entry", "Terminal", NULL))
            g_key_file_set_boolean (file, "Desktop Entry", "Terminal", TRUE);
        }
      else
        {
          g_auto (GStrv) argv = pin_argv (pin, NULL, error);
          if (!argv)
            return FALSE;
          for (guint i = 0; argv[i]; i++)
            append_exec_argument (exec, argv[i]);
        }
      g_key_file_set_string (file, "Desktop Entry", "Type", "Application");
      g_key_file_set_string (file, "Desktop Entry", "Name", pin->title);
      if (pin->icon)
        g_key_file_set_string (file, "Desktop Entry", "Icon", pin->icon);
      g_key_file_set_string (file, "Desktop Entry", "Exec", exec->str);
      g_key_file_set_string (file, "Desktop Entry", "OnlyShowIn", "XFCE;");
      return save_private (file, path, error);
    }
  g_set_error_literal (error, G_FILE_ERROR, g_file_error_from_errno (errno), g_strerror (errno));
  return FALSE;
}

static void
save_pins (Pins *pins)
{
  g_autoptr (GKeyFile) file = g_key_file_new ();
  g_key_file_set_boolean (file, "LaunchPanel", "show-dividers", pins->show_dividers);
  g_key_file_set_boolean (file, "LaunchPanel", "collapse-on-mouseout", pins->collapse_on_mouseout);
  g_key_file_set_boolean (file, "LaunchPanel", "signal-events", pins->signal_events);
  const gchar **order = g_new (const gchar *, pins->items->len + 1);
  for (guint i = 0; i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      order[i] = pin->id;
      g_key_file_set_string (file, pin->id, "title", pin->title);
      g_key_file_set_string (file, pin->id, "target", pin->target);
      g_key_file_set_string (file, pin->id, "cwd", pin->cwd);
      if (pin->icon)
        g_key_file_set_string (file, pin->id, "icon", pin->icon);
      if (pin->font_size)
        g_key_file_set_integer (file, pin->id, "font-size", pin->font_size);
      if (pin->run_as)
        g_key_file_set_string (file, pin->id, "run-as", pin->run_as);
      if (pin->wrapper)
        g_key_file_set_string (file, pin->id, "launch-wrapper", pin->wrapper);
      if (pin->arguments)
        g_key_file_set_string (file, pin->id, "arguments", pin->arguments);
      if (pin->title_pattern)
        g_key_file_set_string (file, pin->id, "title-pattern", pin->title_pattern);
      if (pin->count_pattern)
        g_key_file_set_string (file, pin->id, "unread-count-pattern", pin->count_pattern);
      g_key_file_set_boolean (file, pin->id, "terminal", pin->terminal);
      if (pin->terminal && pin->keep_open)
        g_key_file_set_boolean (file, pin->id, "keep-open", TRUE);
      if (pin->prevent_close)
        g_key_file_set_boolean (file, pin->id, "prevent-close", TRUE);
      if (pin->launchpanel_only)
        g_key_file_set_boolean (file, pin->id, "launchpanel-only", TRUE);
      if (pin->workspaces && pin->workspaces->len)
        {
          g_autofree gchar *csv = workspace_csv (pin);
          g_key_file_set_string (file, pin->id, "workspaces", csv);
        }
      g_key_file_set_boolean (file, pin->id, "autostart", pin->autostart);
      if (pin->restore_geometry)
        {
          gint geometry[] = { pin->x, pin->y, pin->width, pin->height };
          g_key_file_set_integer_list (file, pin->id, "geometry", geometry, G_N_ELEMENTS (geometry));
        }
    }
  g_key_file_set_string_list (file, "Pins", "order", order, pins->items->len);
  g_free (order);
  g_autoptr (GError) error = NULL;
  if (!save_private (file, pins->path, &error))
    show_error (pins, _("Could not save LaunchPanel pins"), error->message);
}

static void
layout_divider (GtkWidget *divider, gboolean horizontal)
{
  gtk_orientable_set_orientation (GTK_ORIENTABLE (divider),
                                  horizontal ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_margin_start (divider, horizontal ? 2 : 4);
  gtk_widget_set_margin_end (divider, horizontal ? 2 : 4);
  gtk_widget_set_margin_top (divider, horizontal ? 4 : 2);
  gtk_widget_set_margin_bottom (divider, horizontal ? 4 : 2);
}

static void
layout_pins (Pins *pins)
{
  gboolean horizontal = gtk_orientable_get_orientation (GTK_ORIENTABLE (pins->box)) == GTK_ORIENTATION_HORIZONTAL;
  for (guint i = 0; i < pins->items->len; i++)
    {
      Pin *pin = g_ptr_array_index (pins->items, i);
      layout_divider (pin->divider, horizontal);
      gtk_box_reorder_child (GTK_BOX (pins->box), pin->divider, 2 * i + 1);
      gtk_box_reorder_child (GTK_BOX (pins->box), pin->button, 2 * i + 2);
    }
  layout_divider (pins->end_divider, horizontal);
  gtk_box_reorder_child (GTK_BOX (pins->box), pins->end_divider, -1);
  refresh_pin_visibility (pins);
}

static void
pin_orientation_changed (GObject *box, GParamSpec *property, Pins *pins)
{
  layout_pins (pins);
}

static void
pin_free (gpointer data)
{
  Pin *pin = data;
  if (pin->pulse_timeout)
    g_source_remove (pin->pulse_timeout);
  g_free (pin->id);
  g_free (pin->title);
  g_free (pin->target);
  g_free (pin->cwd);
  g_free (pin->run_as);
  g_free (pin->wrapper);
  g_free (pin->arguments);
  g_free (pin->icon);
  g_clear_object (&pin->base_icon);
  g_free (pin->title_pattern);
  g_clear_pointer (&pin->title_regex, g_regex_unref);
  g_free (pin->count_pattern);
  g_clear_pointer (&pin->count_regex, g_regex_unref);
  g_clear_pointer (&pin->workspaces, g_array_unref);
  g_clear_object (&pin->process);
  g_clear_object (&pin->application);
  g_free (pin);
}

static void
drop_pin (GtkWidget *widget, GdkDragContext *context, gint x, gint y,
          GtkSelectionData *selection, guint info, guint time, Pin *target)
{
  GtkWidget *source = gtk_drag_get_source_widget (context);
  guint from, to;
  gboolean changed = FALSE;
  GPtrArray *items = target->pins->items;
  if (source && source != widget && gtk_widget_get_parent (source) == target->pins->box
      && g_ptr_array_find (items, target, &to))
    for (from = 0; from < items->len; from++)
      if (((Pin *) g_ptr_array_index (items, from))->button == source)
        {
          gpointer moved = g_ptr_array_steal_index (items, from);
          g_ptr_array_insert (items, to, moved);
          layout_pins (target->pins);
          save_pins (target->pins);
          changed = TRUE;
          break;
        }
  gtk_drag_finish (context, changed, FALSE, time);
}

static void
drag_pin (GtkWidget *widget, GdkDragContext *context, GtkSelectionData *selection,
          guint info, guint time, Pin *pin)
{
  gtk_selection_data_set (selection, gtk_selection_data_get_target (selection), 8,
                          (const guchar *) pin->id, strlen (pin->id));
}

static void make_button (Pin *pin);

static void
style_button (GtkWidget *button)
{
  g_autoptr (GtkCssProvider) css = gtk_css_provider_new ();
  gtk_css_provider_load_from_data (css,
      "button { min-height: 0; min-width: 0; padding: 0 4px; }"
      "button.launchpanel-pulse { background-image: none; background-color: alpha(currentColor, 0.26); }",
      -1, NULL);
  gtk_style_context_add_provider (gtk_widget_get_style_context (button), GTK_STYLE_PROVIDER (css),
                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  gtk_button_set_relief (GTK_BUTTON (button), GTK_RELIEF_NONE);
}

static GtkWidget *
entry (GtkGrid *grid, gint row, const gchar *name, const gchar *value)
{
  GtkWidget *label = gtk_label_new_with_mnemonic (name);
  GtkWidget *field = gtk_entry_new ();
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), field);
  gtk_entry_set_text (GTK_ENTRY (field), value);
  gtk_entry_set_activates_default (GTK_ENTRY (field), TRUE);
  gtk_widget_set_hexpand (field, TRUE);
  g_object_set_data (G_OBJECT (field), "pin-row-label", label);
  gtk_grid_attach (grid, label, 0, row, 1, 1);
  gtk_grid_attach (grid, field, 1, row, 1, 1);
  return field;
}

typedef struct
{
  Pin *pin;
  gint x, y, width, height;
} PinGeometry;

typedef struct
{
  Pins *pins;
  Pin *old;
  GtkWidget *icon, *font_box, *font_size, *arguments;
  GdkPixbuf *window_icon;
  GtkWidget *title, *binary, *binary_tools, *binary_tip, *command, *cwd, *wrapper, *enable, *metrics;
  GtkWidget *keep_open, *mode, *startup, *run_as, *pattern, *prevent_close, *launchpanel_only;
  GtkWidget *show_dividers, *collapse_on_mouseout, *signal_events, *workspaces, *count_pattern;
  GtkLabel *capture_status;
  GtkSpinButton *x, *y, *width, *height;
  GArray *captured;
} PinDialog;

static void edit_pin_response (GtkDialog *dialog, gint response, PinDialog *fields);

static void
pin_dialog_free (gpointer data)
{
  PinDialog *fields = data;
  g_clear_object (&fields->window_icon);
  g_array_unref (fields->captured);
  g_free (fields);
}

static void
clear_editor (GtkWidget *dialog, GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  if (pins && pins->editor == dialog)
    pins->editor = NULL;
}

static void
toggle_field (GtkWidget *field, gboolean shown)
{
  gtk_widget_set_visible (field, shown);
  gtk_widget_set_visible (g_object_get_data (G_OBJECT (field), "pin-row-label"), shown);
}

static void
toggle_mode (GtkComboBox *mode, PinDialog *fields)
{
  gboolean terminal = gtk_combo_box_get_active (mode) == 1;
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->title), terminal ? NULL :
      _("Binaries usually have a title. Leave blank for many apps."));
  toggle_field (fields->binary, !terminal);
  gtk_widget_set_visible (fields->binary_tools, !terminal);
  gtk_widget_set_visible (fields->binary_tip, !terminal);
  toggle_field (fields->command, terminal);
  toggle_field (fields->cwd, terminal);
  gtk_widget_set_visible (fields->font_box, terminal);
  gtk_widget_set_sensitive (fields->keep_open, terminal);
  toggle_field (fields->wrapper, !terminal);
  toggle_field (fields->arguments, !terminal && !(fields->old && is_web (fields->old->target)));
}

static gboolean
executable_filter (const GtkFileFilterInfo *info, gpointer data)
{
  return info->filename && (g_file_test (info->filename, G_FILE_TEST_IS_DIR) || is_local_exec (info->filename));
}

static void
choose_icon (GtkButton *button, GtkEntry *field)
{
  GtkWidget *dialog = exo_icon_chooser_dialog_new (_("Choose pin icon"),
      GTK_WINDOW (gtk_widget_get_toplevel (GTK_WIDGET (field))),
      _("_Cancel"), GTK_RESPONSE_CANCEL, _("_Select"), GTK_RESPONSE_ACCEPT, NULL);
  gtk_window_set_destroy_with_parent (GTK_WINDOW (dialog), TRUE);
  const gchar *current = gtk_entry_get_text (field);
  if (*current)
    exo_icon_chooser_dialog_set_icon (EXO_ICON_CHOOSER_DIALOG (dialog), current);
  if (gtk_dialog_run (GTK_DIALOG (dialog)) == GTK_RESPONSE_ACCEPT)
    {
      g_autofree gchar *icon = exo_icon_chooser_dialog_get_icon (EXO_ICON_CHOOSER_DIALOG (dialog));
      if (icon)
        gtk_entry_set_text (field, icon);
    }
  gtk_widget_destroy (dialog);
}

enum { ICON_IMAGE, ICON_LABEL, ICON_VALUE };

static void
icon_edited (GtkEntry *entry, PinDialog *fields)
{
  g_clear_object (&fields->window_icon);
  const gchar *text = gtk_entry_get_text (entry);
  if (gtk_icon_theme_has_icon (gtk_icon_theme_get_default (), text))
    gtk_entry_set_icon_from_icon_name (entry, GTK_ENTRY_ICON_PRIMARY, text);
  else
    gtk_entry_set_icon_from_icon_name (entry, GTK_ENTRY_ICON_PRIMARY, NULL);
}

static void
select_icon (GtkTreeView *view, GtkTreePath *path, GtkTreeViewColumn *column, PinDialog *fields)
{
  GtkTreeModel *model = gtk_tree_view_get_model (view);
  GtkTreeIter iter;
  if (!gtk_tree_model_get_iter (model, &iter, path))
    return;
  g_autofree gchar *value = NULL;
  g_autoptr (GIcon) image = NULL;
  gtk_tree_model_get (model, &iter, ICON_VALUE, &value, ICON_IMAGE, &image, -1);
  GtkEntry *entry = GTK_ENTRY (fields->icon);
  gtk_entry_set_text (entry, value);
  if (GDK_IS_PIXBUF (image))
    {
      g_set_object (&fields->window_icon, GDK_PIXBUF (image));
      g_autoptr (GdkPixbuf) preview = gdk_pixbuf_scale_simple (fields->window_icon, 16, 16, GDK_INTERP_BILINEAR);
      gtk_entry_set_icon_from_pixbuf (entry, GTK_ENTRY_ICON_PRIMARY, preview);
    }
  gtk_popover_popdown (GTK_POPOVER (gtk_widget_get_ancestor (GTK_WIDGET (view), GTK_TYPE_POPOVER)));
}

static gboolean
icon_matches (GtkTreeModel *model, GtkTreeIter *iter, gpointer data)
{
  const gchar *query = gtk_entry_get_text (GTK_ENTRY (data));
  if (!*query)
    return TRUE;
  g_autofree gchar *label = NULL;
  gtk_tree_model_get (model, iter, ICON_LABEL, &label, -1);
  g_autofree gchar *haystack = g_utf8_casefold (label, -1);
  g_autofree gchar *needle = g_utf8_casefold (query, -1);
  return g_strstr_len (haystack, -1, needle) != NULL;
}

static void
populate_icons (GtkPopover *popup, GtkListStore *store)
{
  WnckScreen *screen = panel_wnck_screen_get (panel_screen_get_number (gtk_widget_get_screen (GTK_WIDGET (popup))));
  gtk_list_store_clear (store);
  gtk_list_store_insert_with_values (store, NULL, -1, ICON_LABEL, _("Automatic"), ICON_VALUE, "", -1);
  for (GList *it = screen ? wnck_screen_get_windows (screen) : NULL; it; it = it->next)
    {
      WnckWindow *window = it->data;
      if (wnck_window_is_skip_tasklist (window) || wnck_window_get_icon_is_fallback (window))
        continue;
      GdkPixbuf *pixbuf = wnck_window_get_icon (window);
      if (!pixbuf)
        continue;
      g_autofree gchar *label = g_strdup_printf (_("Window: %s"), wnck_window_get_name (window));
      gtk_list_store_insert_with_values (store, NULL, -1, ICON_IMAGE, pixbuf, ICON_LABEL, label, ICON_VALUE, label, -1);
    }
  GList *names = gtk_icon_theme_list_icons (gtk_icon_theme_get_default (), NULL);
  names = g_list_sort (names, (GCompareFunc) g_ascii_strcasecmp);
  for (GList *it = names; it; it = it->next)
    {
      g_autoptr (GIcon) image = g_themed_icon_new (it->data);
      gtk_list_store_insert_with_values (store, NULL, -1, ICON_IMAGE, image, ICON_LABEL, it->data, ICON_VALUE, it->data, -1);
    }
  g_list_free_full (names, g_free);
}

static GtkWidget *
icon_menu (PinDialog *fields)
{
  GtkWidget *button = gtk_menu_button_new ();
  gtk_button_set_label (GTK_BUTTON (button), _("Select icon ▾"));
  GtkWidget *popup = gtk_popover_new (button);
  gtk_menu_button_set_popover (GTK_MENU_BUTTON (button), popup);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  GtkWidget *search = gtk_search_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (search), _("Search icons"));
  gtk_container_add (GTK_CONTAINER (popup), box);
  gtk_box_pack_start (GTK_BOX (box), search, FALSE, FALSE, 0);
  GtkWidget *scroll = gtk_scrolled_window_new (NULL, NULL);
  gtk_widget_set_size_request (scroll, 280, 240);
  gtk_box_pack_start (GTK_BOX (box), scroll, TRUE, TRUE, 0);
  g_autoptr (GtkListStore) store = gtk_list_store_new (3, G_TYPE_ICON, G_TYPE_STRING, G_TYPE_STRING);
  g_signal_connect_object (popup, "show", G_CALLBACK (populate_icons), store, 0);
  g_signal_connect_object (popup, "hide", G_CALLBACK (gtk_list_store_clear), store, G_CONNECT_SWAPPED);
  g_autoptr (GtkTreeModel) filtered = gtk_tree_model_filter_new (GTK_TREE_MODEL (store), NULL);
  gtk_tree_model_filter_set_visible_func (GTK_TREE_MODEL_FILTER (filtered), icon_matches, search, NULL);
  g_signal_connect_object (search, "search-changed", G_CALLBACK (gtk_tree_model_filter_refilter), filtered, G_CONNECT_SWAPPED);
  GtkWidget *view = gtk_tree_view_new_with_model (filtered);
  gtk_tree_view_set_headers_visible (GTK_TREE_VIEW (view), FALSE);
  gtk_tree_view_set_activate_on_single_click (GTK_TREE_VIEW (view), TRUE);
  GtkCellRenderer *image = gtk_cell_renderer_pixbuf_new ();
  GtkCellRenderer *label = gtk_cell_renderer_text_new ();
  gtk_cell_renderer_set_fixed_size (image, 36, 36);
  g_object_set (label, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
  GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes ("", image, "gicon", ICON_IMAGE, NULL);
  gtk_tree_view_column_pack_start (col, label, TRUE);
  gtk_tree_view_column_add_attribute (col, label, "text", ICON_LABEL);
  gtk_tree_view_column_set_sizing (col, GTK_TREE_VIEW_COLUMN_FIXED);
  gtk_tree_view_append_column (GTK_TREE_VIEW (view), col);
  gtk_tree_view_set_fixed_height_mode (GTK_TREE_VIEW (view), TRUE);
  gtk_container_add (GTK_CONTAINER (scroll), view);
  g_signal_connect (view, "row-activated", G_CALLBACK (select_icon), fields);
  gtk_widget_show_all (box);
  return button;
}

static void
test_binary_path (GtkButton *button, GtkEntry *field)
{
  g_autofree gchar *path = g_strdup (gtk_entry_get_text (field));
  g_strstrip (path);
  const gchar *error = NULL;
  if (!g_path_is_absolute (path))
    error = _("Enter an absolute path to a file.");
  else if (!g_file_test (path, G_FILE_TEST_IS_REGULAR))
    error = _("The path does not point to an existing regular file.");
  else if (g_access (path, R_OK) != 0)
    error = _("The file is not readable.");
  else if (g_access (path, X_OK) != 0)
    error = _("The file is not executable (+x).");

  GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (button));
  GtkWidget *dialog = gtk_message_dialog_new (GTK_WINDOW (toplevel), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
      error ? GTK_MESSAGE_ERROR : GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "%s",
      error ? error : _("The file exists and is readable and executable."));
  gtk_window_set_title (GTK_WINDOW (dialog), _("Test Path"));
  gtk_dialog_run (GTK_DIALOG (dialog));
  gtk_widget_destroy (dialog);
}

static void
browse_binary (GtkButton *button, GtkEntry *field)
{
  GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (button));
  GtkWidget *dialog = gtk_file_chooser_dialog_new (_("Select an executable"), GTK_WINDOW (toplevel),
      GTK_FILE_CHOOSER_ACTION_OPEN, _("_Cancel"), GTK_RESPONSE_CANCEL, _("_Select"), GTK_RESPONSE_ACCEPT, NULL);
  GtkFileChooser *chooser = GTK_FILE_CHOOSER (dialog);
  gtk_window_set_destroy_with_parent (GTK_WINDOW (dialog), TRUE);
  gtk_dialog_set_default_response (GTK_DIALOG (dialog), GTK_RESPONSE_ACCEPT);
  gtk_file_chooser_set_local_only (chooser, TRUE);

  GtkFileFilter *filter = gtk_file_filter_new ();
  gtk_file_filter_set_name (filter, _("Executable files"));
  gtk_file_filter_add_custom (filter, GTK_FILE_FILTER_FILENAME, executable_filter, NULL, NULL);
  gtk_file_chooser_add_filter (chooser, filter);

  const gchar *current = gtk_entry_get_text (field);
  if (!is_local_exec (current) || !gtk_file_chooser_set_filename (chooser, current))
    gtk_file_chooser_set_current_folder (chooser, "/usr/bin");

  GtkWidget *warning = gtk_label_new (_("Choose an existing executable file."));
  gtk_file_chooser_set_extra_widget (chooser, warning);
  gtk_widget_hide (warning);
  while (gtk_dialog_run (GTK_DIALOG (dialog)) == GTK_RESPONSE_ACCEPT)
    {
      g_autofree gchar *path = gtk_file_chooser_get_filename (chooser);
      if (path && is_local_exec (path))
        {
          gtk_entry_set_text (field, path);
          break;
        }
      gtk_widget_show (warning);
    }
  gtk_widget_destroy (dialog);
}

static GtkSpinButton *
metric (GtkGrid *grid, gint col, const gchar *name, gint initial, gint minimum)
{
  GtkWidget *label = gtk_label_new_with_mnemonic (name);
  GtkWidget *spin = gtk_spin_button_new_with_range (minimum, 32767, 1);
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), spin);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (spin), initial);
  gtk_grid_attach (grid, label, col, 0, 1, 1);
  gtk_grid_attach (grid, spin, col, 1, 1, 1);
  return GTK_SPIN_BUTTON (spin);
}

static gboolean
capture_geometry (Pin *pin, PinGeometry *geometry)
{
  WnckWindow *window = pin_window (pin);
  if (!window)
    return FALSE;
  geometry->pin = pin;
  wnck_window_get_geometry (window, &geometry->x, &geometry->y, &geometry->width, &geometry->height);
  return geometry->width > 0 && geometry->height > 0;
}

static void
show_captured_geometry (PinDialog *fields, const PinGeometry *geometry)
{
  gtk_spin_button_set_value (fields->x, geometry->x);
  gtk_spin_button_set_value (fields->y, geometry->y);
  gtk_spin_button_set_value (fields->width, geometry->width);
  gtk_spin_button_set_value (fields->height, geometry->height);
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (fields->enable), TRUE);
}

static void
capture_pin_geometry (GtkButton *button, PinDialog *fields)
{
  PinGeometry geometry;
  if (capture_geometry (fields->old, &geometry))
    show_captured_geometry (fields, &geometry);
  else
    show_widget_error (GTK_WIDGET (button), _("No window to capture"), _("Open this pinned application or terminal first."));
}

static void
capture_all_geometry (GtkButton *button, PinDialog *fields)
{
  Pins *pins = fields->old->pins;
  g_array_set_size (fields->captured, 0);
  guint count = 0;
  for (guint i = 0; i < pins->items->len; i++)
    {
      PinGeometry geometry;
      if (!capture_geometry (g_ptr_array_index (pins->items, i), &geometry))
        continue;
      count++;
      if (geometry.pin == fields->old)
        show_captured_geometry (fields, &geometry);
      else
        g_array_append_val (fields->captured, geometry);
    }
  g_autofree gchar *status = count ? g_strdup_printf (ngettext ("%u window captured. Save to apply.",
                                                                "%u windows captured. Save to apply.", count), count)
                                   : g_strdup (_("No open pinned windows to capture."));
  gtk_label_set_text (fields->capture_status, status);
}

static void
run_as_changed (GtkEditable *field, GtkToggleButton *startup)
{
  g_autofree gchar *name = g_strdup (gtk_entry_get_text (GTK_ENTRY (field)));
  gboolean enabled = *g_strstrip (name) != '\0';
  if (enabled)
    gtk_toggle_button_set_active (startup, FALSE);
  gtk_widget_set_sensitive (GTK_WIDGET (startup), !enabled);
}

static void
edit_pin (Pins *pins, Pin *old, const Pin *suggestion)
{
  if (pins->editor)
    {
      gtk_window_present (GTK_WINDOW (pins->editor));
      return;
    }
  GtkWidget *toplevel = gtk_widget_get_toplevel (pins->box);
  GtkWidget *dialog = gtk_dialog_new_with_buttons (old ? _("LaunchPanel: Edit pin") : _("LaunchPanel: Add app or terminal"),
      GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL, GTK_DIALOG_DESTROY_WITH_PARENT,
      _("_Cancel"), GTK_RESPONSE_CANCEL, _("_Save"), GTK_RESPONSE_ACCEPT, NULL);
  GtkWidget *grid = gtk_grid_new ();
  gtk_grid_set_row_spacing (GTK_GRID (grid), 8);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 12);
  gtk_container_set_border_width (GTK_CONTAINER (grid), 12);
  GtkWidget *content = gtk_dialog_get_content_area (GTK_DIALOG (dialog));
  GtkWidget *global_options = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *global_label = gtk_label_new (_("Global:"));
  GtkWidget *show_dividers = gtk_check_button_new_with_mnemonic (_("Show vertical _dividers"));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (show_dividers), pins->show_dividers);
  GtkWidget *collapse_on_mouseout = gtk_check_button_new_with_mnemonic (_("Collapse on _mouseout"));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (collapse_on_mouseout), pins->collapse_on_mouseout);
  gtk_widget_set_tooltip_text (collapse_on_mouseout, _("Show running pin titles together while the pointer is over LaunchPanel."));
  GtkWidget *signal_events = gtk_check_button_new_with_mnemonic (_("_Signal events (blink)"));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (signal_events), pins->signal_events);
  gtk_widget_set_tooltip_text (signal_events, _("Briefly highlight a pin when its window requests attention."));
  gtk_widget_set_margin_start (global_options, 12);
  gtk_widget_set_margin_end (global_options, 12);
  gtk_widget_set_margin_top (global_options, 8);
  gtk_widget_set_margin_bottom (global_options, 8);
  gtk_box_pack_start (GTK_BOX (global_options), global_label, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (global_options), show_dividers, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (global_options), collapse_on_mouseout, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (global_options), signal_events, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (content), global_options, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (content), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (content), grid, TRUE, TRUE, 0);
  gtk_window_set_default_size (GTK_WINDOW (dialog), 480, -1);
  gtk_window_set_position (GTK_WINDOW (dialog), GTK_WIN_POS_CENTER);
  gtk_dialog_set_default_response (GTK_DIALOG (dialog), GTK_RESPONSE_ACCEPT);
  GtkWidget *mode = gtk_combo_box_text_new ();
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (mode), _("Application (binary)"));
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (mode), _("Terminal"));
  gtk_combo_box_set_active (GTK_COMBO_BOX (mode), old && old->terminal ? 1 : 0);
  gtk_widget_set_sensitive (mode, old == NULL);
  GtkWidget *type_label = gtk_label_new_with_mnemonic (_("T_ype"));
  gtk_label_set_xalign (GTK_LABEL (type_label), 0);
  gtk_label_set_mnemonic_widget (GTK_LABEL (type_label), mode);
  gtk_grid_attach (GTK_GRID (grid), type_label, 0, 0, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), mode, 1, 0, 1, 1);

  PinDialog *fields = g_new0 (PinDialog, 1);
  fields->pins = pins;
  fields->old = old;
  fields->mode = mode;
  fields->show_dividers = show_dividers;
  fields->collapse_on_mouseout = collapse_on_mouseout;
  fields->signal_events = signal_events;
  fields->captured = g_array_new (FALSE, FALSE, sizeof (PinGeometry));
  pins->editor = dialog;
  g_object_set_data_full (G_OBJECT (dialog), "launchpanel-editor", fields, pin_dialog_free);
  g_signal_connect_object (dialog, "destroy", G_CALLBACK (clear_editor), pins->box, 0);
  g_signal_connect_object (pins->box, "destroy", G_CALLBACK (gtk_widget_destroy), dialog, G_CONNECT_SWAPPED);
  g_signal_connect (dialog, "response", G_CALLBACK (edit_pin_response), fields);
  const Pin *initial = old ? old : suggestion;
  fields->title = entry (GTK_GRID (grid), 1, _("_Title"), initial ? initial->title : "");
  fields->binary = entry (GTK_GRID (grid), 2, _("_Executable or desktop ID"), initial && !initial->terminal ? initial->target : "");
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->binary), _("/usr/bin/application or application.desktop"));
  if (suggestion && !*suggestion->target)
    gtk_widget_set_tooltip_text (fields->binary, _("The executable could not be identified. Choose it or enter its desktop ID."));
  fields->binary_tools = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *browse = gtk_button_new_with_mnemonic (_("_Browse…"));
  GtkWidget *test_path = gtk_button_new_with_mnemonic (_("_Test Path"));
  gtk_widget_set_tooltip_text (browse, _("Choose an existing executable file"));
  gtk_widget_set_tooltip_text (test_path, _("Check whether the path is readable and executable without launching it"));
  gtk_box_pack_start (GTK_BOX (fields->binary_tools), browse, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (fields->binary_tools), test_path, FALSE, FALSE, 0);
  gtk_grid_attach (GTK_GRID (grid), fields->binary_tools, 2, 2, 1, 1);
  g_signal_connect (browse, "clicked", G_CALLBACK (browse_binary), fields->binary);
  g_signal_connect (test_path, "clicked", G_CALLBACK (test_binary_path), fields->binary);
  fields->command = entry (GTK_GRID (grid), 3, _("_Command"), old && old->terminal ? old->target : "");
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->command), _("Leave blank to use the account’s default shell"));
  fields->cwd = entry (GTK_GRID (grid), 4, _("Working _directory"), old && old->terminal ? old->cwd : g_get_home_dir ());
  fields->font_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  fields->font_size = gtk_spin_button_new_with_range (0, 96, 1);
  atk_object_set_name (gtk_widget_get_accessible (fields->font_size), _("Font size"));
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (fields->font_size), old ? old->font_size : 0);
  gtk_widget_set_tooltip_text (fields->font_size, _("Points. Zero keeps the terminal default."));
  GtkWidget *font_label = gtk_label_new_with_mnemonic (_("_Font size"));
  gtk_label_set_mnemonic_widget (GTK_LABEL (font_label), fields->font_size);
  gtk_container_add (GTK_CONTAINER (fields->font_box), font_label);
  gtk_container_add (GTK_CONTAINER (fields->font_box), fields->font_size);
  gtk_grid_attach (GTK_GRID (grid), fields->font_box, 2, 4, 1, 1);
  fields->wrapper = entry (GTK_GRID (grid), 10, _("Launch _wrapper"), old && old->wrapper ? old->wrapper : "");
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->wrapper), _("Optional absolute executable path"));
  gtk_widget_set_tooltip_text (fields->wrapper, _("Launch this executable instead of the app. The app still supplies the window identity and icon. Not available with Run as."));
  GtkWidget *pattern = entry (GTK_GRID (grid), 11, _("Window title _pattern"), initial && initial->title_pattern ? initial->title_pattern : "");
  fields->pattern = pattern;
  gtk_entry_set_placeholder_text (GTK_ENTRY (pattern), _("Optional case-insensitive regular expression"));
  gtk_widget_set_tooltip_text (pattern, _("Narrow window matching to titles matching this pattern. If an app has no known window class, use a unique pattern."));
  fields->count_pattern = entry (GTK_GRID (grid), 12, _("Unread count patter_n"), old && old->count_pattern ? old->count_pattern : "");
  atk_object_set_name (gtk_widget_get_accessible (fields->count_pattern), _("Unread count pattern"));
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->count_pattern), _("Optional, e.g. \\(([0-9]+)\\)"));
  gtk_widget_set_tooltip_text (fields->count_pattern, _("Capture the number with the first group, e.g. \\(([0-9]+)\\). Leave blank to show no count."));
  g_signal_connect (mode, "changed", G_CALLBACK (toggle_mode), fields);

  fields->enable = gtk_check_button_new_with_mnemonic (_("Restore _window position and size"));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (fields->enable), old && old->restore_geometry);
  gtk_grid_attach (GTK_GRID (grid), fields->enable, 1, 5, 1, 1);
  fields->metrics = gtk_grid_new ();
  gtk_grid_set_column_spacing (GTK_GRID (fields->metrics), 6);
  fields->x = metric (GTK_GRID (fields->metrics), 0, _("_X"), old ? old->x : 0, -32768);
  fields->y = metric (GTK_GRID (fields->metrics), 1, _("_Y"), old ? old->y : 0, -32768);
  fields->width = metric (GTK_GRID (fields->metrics), 2, _("_Width"), old && old->width ? old->width : 800, 1);
  fields->height = metric (GTK_GRID (fields->metrics), 3, _("_Height"), old && old->height ? old->height : 600, 1);
  gtk_grid_attach (GTK_GRID (grid), fields->metrics, 1, 6, 1, 1);
  g_object_bind_property (fields->enable, "active", fields->metrics, "sensitive", G_BINDING_SYNC_CREATE);

  if (old)
    {
      GtkWidget *capture_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
      GtkWidget *actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
      GtkWidget *capture = gtk_button_new_with_mnemonic (_("_Capture Position and Size"));
      GtkWidget *all = gtk_button_new_with_mnemonic (_("Capture _All Positions and Sizes"));
      fields->capture_status = GTK_LABEL (gtk_label_new (NULL));
      gtk_label_set_xalign (fields->capture_status, 0);
      gtk_widget_set_tooltip_text (all, _("Capture all open pinned apps and terminals. Save applies these changes; Cancel discards them."));
      gtk_box_pack_start (GTK_BOX (actions), capture, FALSE, FALSE, 0);
      gtk_box_pack_start (GTK_BOX (actions), all, FALSE, FALSE, 0);
      gtk_box_pack_start (GTK_BOX (capture_box), actions, FALSE, FALSE, 0);
      gtk_box_pack_start (GTK_BOX (capture_box), GTK_WIDGET (fields->capture_status), FALSE, FALSE, 0);
      gtk_grid_attach (GTK_GRID (grid), capture_box, 1, 7, 1, 1);
      g_signal_connect (capture, "clicked", G_CALLBACK (capture_pin_geometry), fields);
      g_signal_connect (all, "clicked", G_CALLBACK (capture_all_geometry), fields);
    }
  GtkWidget *startup = gtk_check_button_new_with_mnemonic (_("Start at _login"));
  fields->startup = startup;
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (startup), old && old->autostart);
  fields->keep_open = gtk_check_button_new_with_mnemonic (_("_Keep terminal open after the command finishes"));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (fields->keep_open), old && old->keep_open);
  fields->prevent_close = gtk_check_button_new_with_mnemonic (_("_Prevent closing (sometimes)"));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (fields->prevent_close), old && old->prevent_close);
  gtk_widget_set_tooltip_text (fields->prevent_close, _("Block closing matching windows from LaunchPanel and Window Buttons. The app and window manager can still close them."));
  fields->launchpanel_only = gtk_check_button_new_with_mnemonic (_("Show only in _LaunchPanel"));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (fields->launchpanel_only), old && old->launchpanel_only);
  gtk_widget_set_tooltip_text (fields->launchpanel_only, _("Hide matching windows from the regular Window Buttons in this panel. The pin and Alt+Tab still work."));
  GtkWidget *options = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_box_pack_start (GTK_BOX (options), startup, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (options), fields->keep_open, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (options), fields->prevent_close, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (options), fields->launchpanel_only, FALSE, FALSE, 0);
  gtk_grid_attach (GTK_GRID (grid), options, 1, 8, 1, 1);
  GtkWidget *run_as = entry (GTK_GRID (grid), 9, _("Run _as"), old && old->run_as ? old->run_as : "");
  fields->run_as = run_as;
  gtk_entry_set_placeholder_text (GTK_ENTRY (run_as), _("Empty uses your account"));
  gtk_widget_set_tooltip_text (run_as, _("Enter a user name, such as root. The command needs an absolute path. Sudo handles authentication in a terminal."));
  g_signal_connect (run_as, "changed", G_CALLBACK (run_as_changed), startup);
  run_as_changed (GTK_EDITABLE (run_as), GTK_TOGGLE_BUTTON (startup));
  g_autofree gchar *workspace_list = old ? workspace_csv (old) : NULL;
  fields->workspaces = entry (GTK_GRID (grid), 13, _("Show in _workspaces"), workspace_list ? workspace_list : "");
  atk_object_set_name (gtk_widget_get_accessible (fields->workspaces), _("Show in workspaces"));
  gtk_entry_set_max_length (GTK_ENTRY (fields->workspaces), 512);
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->workspaces), _("e.g. 1,2,4 (empty = all workspaces)"));
  gtk_widget_set_tooltip_text (fields->workspaces, _("Comma-separated workspace numbers starting at 1, e.g. 1,2,4. Leave empty to show everywhere."));
  GtkWidget *tip = gtk_label_new (_("Tip 1: You can keep using the panel while this dialog is open. Save to apply your changes."));
  gtk_label_set_xalign (GTK_LABEL (tip), 0);
  gtk_label_set_line_wrap (GTK_LABEL (tip), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (tip), 58);
  gtk_grid_attach (GTK_GRID (grid), tip, 0, 14, 3, 1);
  GtkWidget *title_tip = gtk_label_new (_("Tip 2: Apps and terminals can be matched against title patterns. Apps can be quirky; terminal titles are usually more predictable."));
  gtk_label_set_xalign (GTK_LABEL (title_tip), 0);
  gtk_label_set_line_wrap (GTK_LABEL (title_tip), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (title_tip), 58);
  gtk_grid_attach (GTK_GRID (grid), title_tip, 0, 15, 3, 1);
  fields->binary_tip = gtk_label_new (_("Tip 3: The binary file picker only accepts executable files (+x)."));
  gtk_label_set_xalign (GTK_LABEL (fields->binary_tip), 0);
  gtk_label_set_line_wrap (GTK_LABEL (fields->binary_tip), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (fields->binary_tip), 58);
  gtk_grid_attach (GTK_GRID (grid), fields->binary_tip, 0, 16, 3, 1);
  if (!old)
    {
      GtkWidget *add_tip = gtk_label_new (_("Tip 4: New pins are added at the end of LaunchPanel. Drag them to change their order."));
      gtk_label_set_xalign (GTK_LABEL (add_tip), 0);
      gtk_label_set_line_wrap (GTK_LABEL (add_tip), TRUE);
      gtk_label_set_max_width_chars (GTK_LABEL (add_tip), 58);
      gtk_grid_attach (GTK_GRID (grid), add_tip, 0, 17, 3, 1);
    }
  gtk_grid_insert_row (GTK_GRID (grid), 2);
  fields->icon = entry (GTK_GRID (grid), 2, _("Pin _icon"), old && old->icon ? old->icon : "");
  atk_object_set_name (gtk_widget_get_accessible (fields->icon), _("Pin icon"));
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->icon), _("Automatic or path"));
  g_signal_connect (fields->icon, "changed", G_CALLBACK (icon_edited), fields);
  icon_edited (GTK_ENTRY (fields->icon), fields);
  GtkWidget *icons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_set_homogeneous (GTK_BOX (icons), TRUE);
  g_object_ref (fields->icon);
  gtk_container_remove (GTK_CONTAINER (grid), fields->icon);
  gtk_box_pack_start (GTK_BOX (icons), fields->icon, TRUE, TRUE, 0);
  g_object_unref (fields->icon);
  gtk_box_pack_start (GTK_BOX (icons), icon_menu (fields), TRUE, TRUE, 0);
  gtk_grid_attach (GTK_GRID (grid), icons, 1, 2, 1, 1);
  GtkWidget *picker = gtk_button_new_with_label (_("Choose icon…"));
  g_signal_connect (picker, "clicked", G_CALLBACK (choose_icon), fields->icon);
  gtk_grid_attach (GTK_GRID (grid), picker, 2, 2, 1, 1);
  gtk_grid_insert_row (GTK_GRID (grid), 12);
  fields->arguments = entry (GTK_GRID (grid), 12, _("Arg_uments"), old && old->arguments ? old->arguments : "");
  atk_object_set_name (gtk_widget_get_accessible (fields->arguments), _("Arguments"));
  gtk_entry_set_placeholder_text (GTK_ENTRY (fields->arguments), _("--option \"path with spaces\""));
  gtk_widget_set_tooltip_text (fields->arguments, _("Passed to the wrapper if set, otherwise to the application. No shell expansion."));
  gtk_widget_show_all (dialog);
  toggle_mode (GTK_COMBO_BOX (mode), fields);
}

static void
edit_pin_response (GtkDialog *source, gint response, PinDialog *fields)
{
  GtkWidget *dialog = GTK_WIDGET (source);
  if (response != GTK_RESPONSE_ACCEPT)
    {
      gtk_widget_destroy (dialog);
      return;
    }
  Pins *pins = fields->pins;
  Pin *old = fields->old;
  g_autoptr (GArray) workspaces = parse_workspaces (gtk_entry_get_text (GTK_ENTRY (fields->workspaces)));
  if (!workspaces)
    {
      show_widget_error (dialog, _("Invalid workspace list"),
                         _("Use positive workspace numbers separated by commas, such as 1,2,3, or leave it empty."));
      return;
    }
  g_autofree gchar *label = g_strdup (gtk_entry_get_text (GTK_ENTRY (fields->title)));
  g_autofree gchar *icon = g_strdup (gtk_entry_get_text (GTK_ENTRY (fields->icon)));
  if (!*g_strstrip (icon))
    g_clear_pointer (&icon, g_free);
  else if (!fields->window_icon && (g_path_is_absolute (icon) ? !gdk_pixbuf_get_file_info (icon, NULL, NULL)
                                    : !gtk_icon_theme_has_icon (gtk_icon_theme_get_default (), icon)))
    {
      show_widget_error (dialog, _("Invalid pin icon"), _("Choose a theme icon or an image file."));
      return;
    }
  gboolean terminal = gtk_combo_box_get_active (GTK_COMBO_BOX (fields->mode)) == 1;
  g_autofree gchar *value = g_strdup (gtk_entry_get_text (GTK_ENTRY (terminal ? fields->command : fields->binary)));
  g_autofree gchar *directory = g_strdup (terminal ? gtk_entry_get_text (GTK_ENTRY (fields->cwd)) : "");
  g_autofree gchar *username = g_strdup (gtk_entry_get_text (GTK_ENTRY (fields->run_as)));
  if (!*g_strstrip (username))
    g_clear_pointer (&username, g_free);
  g_autofree gchar *wrapper = terminal ? NULL : g_strdup (gtk_entry_get_text (GTK_ENTRY (fields->wrapper)));
  if (wrapper && !*g_strstrip (wrapper))
    g_clear_pointer (&wrapper, g_free);
  g_autofree gchar *title_pattern = g_strdup (gtk_entry_get_text (GTK_ENTRY (fields->pattern)));
  if (!*g_strstrip (title_pattern))
    g_clear_pointer (&title_pattern, g_free);
  g_autofree gchar *count_pattern = g_strdup (gtk_entry_get_text (GTK_ENTRY (fields->count_pattern)));
  if (!*g_strstrip (count_pattern))
    g_clear_pointer (&count_pattern, g_free);
  g_strstrip (label);
  if (!terminal)
    g_strstrip (value);
  g_autoptr (GDesktopAppInfo) app = terminal ? NULL : desktop_app (value);
  gboolean legacy_web = old && g_strcmp0 (old->target, value) == 0 && is_web (value);
  g_autofree gchar *arguments = terminal || legacy_web ? NULL :
      g_strdup (gtk_entry_get_text (GTK_ENTRY (fields->arguments)));
  if (arguments && !*g_strstrip (arguments))
    g_clear_pointer (&arguments, g_free);
  if (terminal && !*label)
    {
      show_widget_error (dialog, _("Terminal title is missing"), _("Enter a title for this terminal pin."));
      return;
    }
  if (terminal && !g_path_is_absolute (directory))
    {
      show_widget_error (dialog, _("Working directory must be an absolute path"),
                         _("Enter the full path starting with /, or leave the default home directory."));
      return;
    }
  if (terminal && (!g_file_test (directory, G_FILE_TEST_IS_DIR) || g_access (directory, X_OK) != 0))
    {
      show_widget_error (dialog, _("Working directory is not available"),
                         _("Choose an existing directory that the desktop user can access."));
      return;
    }
  if (!terminal && !app && !is_local_exec (value) && !legacy_web)
    {
      show_widget_error (dialog, _("Application could not be found"), _("Enter an executable path or installed desktop ID."));
      return;
    }
  if (!*label)
    {
      if (!app && !legacy_web)
        app = pin_app (&(Pin) { .target = value });
      const gchar *suggestion = app ? g_app_info_get_display_name (G_APP_INFO (app)) : NULL;
      g_free (label);
      label = suggestion && *suggestion ? g_strdup (suggestion)
              : legacy_web ? g_strdup (value) : g_path_get_basename (value);
    }

  g_autofree gchar *id = old ? g_strdup (old->id) : g_uuid_string_random ();
  g_autoptr (GSubprocess) running = old && old->process && g_strcmp0 (old->target, value) == 0
                                  && g_strcmp0 (old->run_as, username) == 0
                                  && g_strcmp0 (old->wrapper, wrapper) == 0 ? g_object_ref (old->process) : NULL;
  Pin next = { .pins = pins, .id = id, .title = label, .target = value, .cwd = directory,
               .icon = icon, .font_size = terminal ? gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (fields->font_size)) : 0,
               .run_as = username, .wrapper = wrapper, .arguments = arguments, .title_pattern = title_pattern, .terminal = terminal,
               .keep_open = terminal && gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->keep_open)),
               .prevent_close = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->prevent_close)),
               .launchpanel_only = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->launchpanel_only)),
               .autostart = !username && gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->startup)),
               .restore_geometry = !legacy_web && gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->enable)),
               .x = gtk_spin_button_get_value_as_int (fields->x), .y = gtk_spin_button_get_value_as_int (fields->y),
               .width = gtk_spin_button_get_value_as_int (fields->width), .height = gtk_spin_button_get_value_as_int (fields->height) };
  g_autoptr (GError) error = NULL;
  g_autoptr (GRegex) title_regex = title_pattern ? g_regex_new (title_pattern, G_REGEX_CASELESS | G_REGEX_OPTIMIZE, 0, &error) : NULL;
  if (error)
    {
      show_widget_error (dialog, _("Invalid window title pattern"), error->message);
      return;
    }
  g_autoptr (GRegex) count_regex = count_pattern ? g_regex_new (count_pattern, G_REGEX_OPTIMIZE, 0, &error) : NULL;
  if (error || (count_regex && g_regex_get_capture_count (count_regex) < 1))
    {
      show_widget_error (dialog, _("Invalid unread count pattern"),
                         error ? error->message : _("Use a capture group for the digits, for example \\(([0-9]+)\\)."));
      return;
    }
  if (desktop_with_arguments (&next))
    {
      g_autoptr (GKeyFile) file = desktop_launch_file (&next, &error);
      if (!file)
        {
          show_widget_error (dialog, _("Invalid launch arguments"), error->message);
          return;
        }
    }
  else if (username || wrapper || arguments)
    {
      g_auto (GStrv) command = pin_argv (&next, NULL, &error);
      if (!command)
        {
          show_widget_error (dialog, _("Invalid launch settings"), error->message);
          return;
        }
    }
  if (fields->window_icon)
    {
      g_autofree gchar *png = NULL;
      gsize length = 0;
      g_autofree gchar *dir = g_build_filename (g_get_user_data_dir (), "launchpanel", "icons", NULL);
      if (g_mkdir_with_parents (dir, 0700) || !gdk_pixbuf_save_to_buffer (fields->window_icon, &png, &length, "png", &error, NULL))
        {
          show_widget_error (dialog, _("Cannot save window icon"), error ? error->message : g_strerror (errno));
          return;
        }
      g_autofree gchar *hash = g_compute_checksum_for_data (G_CHECKSUM_SHA256, (guchar *) png, length);
      g_free (icon);
      next.icon = icon = g_strdup_printf ("%s/%s.png", dir, hash);
      if (!g_file_set_contents (icon, png, length, &error))
        {
          show_widget_error (dialog, _("Cannot save window icon"), error->message);
          return;
        }
    }
  if ((next.autostart || (old && old->autostart)) && !set_autostart (&next, next.autostart, &error))
    {
      show_error (pins, _("Could not update autostart"), error->message);
      return;
    }
  for (guint i = 0; i < fields->captured->len; i++)
    {
      PinGeometry *geometry = &g_array_index (fields->captured, PinGeometry, i);
      geometry->pin->x = geometry->x;
      geometry->pin->y = geometry->y;
      geometry->pin->width = geometry->width;
      geometry->pin->height = geometry->height;
      geometry->pin->restore_geometry = TRUE;
    }
  guint position = pins->items->len;
  if (old && g_ptr_array_find (pins->items, old, &position))
    {
      gtk_widget_destroy (old->button);
      gtk_widget_destroy (old->divider);
      g_ptr_array_remove_index (pins->items, position);
    }
  Pin *pin = g_new0 (Pin, 1);
  *pin = next;
  pin->id = g_steal_pointer (&id);
  pin->title = g_steal_pointer (&label);
  pin->target = g_steal_pointer (&value);
  pin->cwd = g_steal_pointer (&directory);
  pin->run_as = g_steal_pointer (&username);
  pin->wrapper = g_steal_pointer (&wrapper);
  pin->arguments = g_steal_pointer (&arguments);
  pin->icon = g_steal_pointer (&icon);
  pin->title_pattern = g_steal_pointer (&title_pattern);
  pin->title_regex = g_steal_pointer (&title_regex);
  pin->count_pattern = g_steal_pointer (&count_pattern);
  pin->count_regex = g_steal_pointer (&count_regex);
  pin->workspaces = g_steal_pointer (&workspaces);
  pin->process = g_steal_pointer (&running);
  g_ptr_array_insert (pins->items, position, pin);
  make_button (pin);
  pins->show_dividers = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->show_dividers));
  pins->collapse_on_mouseout = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->collapse_on_mouseout));
  if (!pins->collapse_on_mouseout)
    cancel_title_preview (pins);
  pins->signal_events = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (fields->signal_events));
  layout_pins (pins);
  save_pins (pins);
  refresh_pins (pins->box);
  refresh_tasklist (pins);
  gtk_widget_destroy (dialog);
}

static void
remove_pin (Pin *pin)
{
  Pins *pins = pin->pins;
  if (pins->editor)
    {
      gtk_window_present (GTK_WINDOW (pins->editor));
      return;
    }
  g_autoptr (GError) error = NULL;
  if (pin->autostart && !set_autostart (pin, FALSE, &error))
    {
      show_error (pins, _("Could not remove autostart"), error->message);
      return;
    }
  gtk_widget_destroy (pin->button);
  gtk_widget_destroy (pin->divider);
  g_ptr_array_remove (pins->items, pin);
  layout_pins (pins);
  save_pins (pins);
  refresh_tasklist (pins);
}

static void
pin_action (GtkDialog *menu, gint response, Pin *pin)
{
  guint32 time = gtk_get_current_event_time ();
  gtk_widget_destroy (GTK_WIDGET (menu));
  if (response == GTK_RESPONSE_ACCEPT)
    edit_pin (pin->pins, pin, NULL);
  else if (response == GTK_RESPONSE_REJECT)
    remove_pin (pin);
  else if (response == GTK_RESPONSE_CLOSE)
    {
      WnckWindow *window = pin_window (pin);
      if (window && !tasklist_pins_prevents_close (pin->pins->box, window)
          && (wnck_window_get_actions (window) & WNCK_WINDOW_ACTION_CLOSE))
        wnck_window_close (window, time);
    }
}

static gboolean
pin_menu (GtkWidget *button, GdkEventButton *event, Pin *pin)
{
  if (event->button != GDK_BUTTON_SECONDARY)
    return FALSE;
  if (event->type == GDK_BUTTON_RELEASE)
    {
      if (pin_context_dialog)
        gtk_widget_destroy (pin_context_dialog);

      GtkWidget *toplevel = gtk_widget_get_toplevel (button);
      GtkWidget *menu = gtk_dialog_new_with_buttons (pin->title,
          GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL, GTK_DIALOG_DESTROY_WITH_PARENT,
          _("_Cancel"), GTK_RESPONSE_CANCEL, _("_Close"), GTK_RESPONSE_CLOSE,
          _("_Remove from LaunchPanel"), GTK_RESPONSE_REJECT,
          _("_Edit LaunchPanel pin…"), GTK_RESPONSE_ACCEPT, NULL);
      WnckWindow *window = pin_window (pin);
      gboolean protected = pin->prevent_close || (window && tasklist_pins_prevents_close (pin->pins->box, window));
      gtk_dialog_set_response_sensitive (GTK_DIALOG (menu), GTK_RESPONSE_CLOSE,
                                         !protected && window && (wnck_window_get_actions (window) & WNCK_WINDOW_ACTION_CLOSE));
      if (protected)
        gtk_widget_set_tooltip_text (gtk_dialog_get_widget_for_response (GTK_DIALOG (menu), GTK_RESPONSE_CLOSE),
                                     _("Turn off Prevent closing (sometimes) in the pin editor to close this window from the panel."));
      gtk_window_set_position (GTK_WINDOW (menu), GTK_WIN_POS_MOUSE);
      gtk_dialog_set_default_response (GTK_DIALOG (menu), GTK_RESPONSE_ACCEPT);
      pin_context_dialog = menu;
      g_signal_connect (menu, "destroy", G_CALLBACK (gtk_widget_destroyed), &pin_context_dialog);
      g_signal_connect (menu, "response", G_CALLBACK (pin_action), pin);
      g_signal_connect_object (button, "destroy", G_CALLBACK (gtk_widget_destroy), menu, G_CONNECT_SWAPPED);
      gtk_widget_show_all (menu);
    }
  return TRUE;
}

static GtkWidget *
make_pin_divider (Pins *pins)
{
  GtkWidget *divider = gtk_separator_new (GTK_ORIENTATION_VERTICAL);
  gtk_style_context_add_provider (gtk_widget_get_style_context (divider),
                                  GTK_STYLE_PROVIDER (pins->divider_style),
                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  gtk_widget_set_no_show_all (divider, TRUE);
  gtk_box_pack_start (GTK_BOX (pins->box), divider, FALSE, FALSE, 0);
  return divider;
}

static void
make_button (Pin *pin)
{
  g_autoptr (GAppInfo) app = NULL;
  if (!pin->terminal && !is_web (pin->target))
    pin->application = pin_app (pin);
  if (pin->terminal)
    app = (GAppInfo *) desktop_app ("xfce4-terminal.desktop");
  else if (is_web (pin->target))
    app = g_app_info_get_default_for_uri_scheme (g_uri_peek_scheme (pin->target));
  else
    app = pin->application ? G_APP_INFO (g_object_ref (pin->application)) : NULL;
  if (pin->icon && g_path_is_absolute (pin->icon))
    {
      g_autoptr (GFile) file = g_file_new_for_path (pin->icon);
      if (g_file_test (pin->icon, G_FILE_TEST_IS_REGULAR))
        pin->base_icon = g_file_icon_new (file);
    }
  else if (pin->icon && gtk_icon_theme_has_icon (gtk_icon_theme_get_default (), pin->icon))
    pin->base_icon = g_themed_icon_new (pin->icon);
  pin->custom_icon = pin->base_icon != NULL;
  if (!pin->base_icon && app && g_app_info_get_icon (app))
    pin->base_icon = g_object_ref (g_app_info_get_icon (app));
  if (!pin->base_icon)
    pin->base_icon = g_themed_icon_new (pin->terminal ? "utilities-terminal" : "application-x-executable");
  pin->image = gtk_image_new_from_gicon (pin->base_icon, GTK_ICON_SIZE_BUTTON);
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  pin->button = gtk_button_new ();
  gtk_widget_set_no_show_all (pin->button, TRUE);
  pin->label = gtk_label_new (pin->title);
  gtk_widget_set_margin_start (pin->label, 4);
  pin->title_revealer = gtk_revealer_new ();
  gtk_revealer_set_transition_type (GTK_REVEALER (pin->title_revealer),
                                    gtk_widget_get_direction (pin->button) == GTK_TEXT_DIR_RTL
                                    ? GTK_REVEALER_TRANSITION_TYPE_SLIDE_LEFT
                                    : GTK_REVEALER_TRANSITION_TYPE_SLIDE_RIGHT);
  gtk_container_add (GTK_CONTAINER (pin->title_revealer), pin->label);
  style_button (pin->button);
  if (pin->launchpanel_only)
    {
      PangoAttrList *attrs = pango_attr_list_new ();
      pango_attr_list_insert (attrs, pango_attr_weight_new (PANGO_WEIGHT_BOLD));
      gtk_label_set_attributes (GTK_LABEL (pin->label), attrs);
      pango_attr_list_unref (attrs);
      g_autofree gchar *tooltip = g_strdup_printf ("%s — %s", pin->title, _("Only in LaunchPanel"));
      gtk_widget_set_tooltip_text (pin->button, tooltip);
    }
  else
    gtk_widget_set_tooltip_text (pin->button, pin->title);
  atk_object_set_name (gtk_widget_get_accessible (pin->button), pin->title);
  gtk_label_set_ellipsize (GTK_LABEL (pin->label), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (pin->label), 16);
  gtk_container_add (GTK_CONTAINER (pin->button), row);
  gtk_box_pack_start (GTK_BOX (row), pin->image, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (row), pin->title_revealer, FALSE, FALSE, 0);
  pin->count_label = gtk_label_new (NULL);
  gtk_widget_set_margin_start (pin->count_label, 4);
  gtk_widget_set_no_show_all (pin->count_label, TRUE);
  gtk_box_pack_start (GTK_BOX (row), pin->count_label, FALSE, FALSE, 0);
  pin->divider = make_pin_divider (pin->pins);
  gtk_box_pack_start (GTK_BOX (pin->pins->box), pin->button, FALSE, FALSE, 0);
  gtk_drag_source_set (pin->button, GDK_BUTTON1_MASK, pin_drag, G_N_ELEMENTS (pin_drag), GDK_ACTION_MOVE);
  gtk_drag_dest_set (pin->button, GTK_DEST_DEFAULT_ALL, pin_drag, G_N_ELEMENTS (pin_drag), GDK_ACTION_MOVE);
  g_signal_connect (pin->button, "drag-data-get", G_CALLBACK (drag_pin), pin);
  g_signal_connect (pin->button, "drag-data-received", G_CALLBACK (drop_pin), pin);
  g_signal_connect (pin->button, "clicked", G_CALLBACK (launch_pin), pin);
  g_signal_connect (pin->button, "button-press-event", G_CALLBACK (pin_menu), pin);
  g_signal_connect (pin->button, "button-release-event", G_CALLBACK (pin_menu), pin);
  gtk_widget_show_all (row);
}

static void add_application (GtkButton *item, Pins *pins) { edit_pin (pins, NULL, NULL); }

static gboolean
matches_window_class (const gchar *candidate, WnckWindow *window)
{
  const gchar *group = wnck_window_get_class_group_name (window);
  const gchar *instance = wnck_window_get_class_instance_name (window);
  return candidate && *candidate
         && ((group && g_ascii_strcasecmp (candidate, group) == 0)
             || (instance && g_ascii_strcasecmp (candidate, instance) == 0));
}

static gchar *
desktop_id_for_window (WnckWindow *window)
{
  /* Match the installed launcher before looking at the PID. Sandboxed apps
   * can advertise a PID from their own namespace. */
  GList *apps = g_app_info_get_all ();
  gchar *match = NULL;
  for (GList *item = apps; item; item = item->next)
    {
      GAppInfo *app = item->data;
      const gchar *id = g_app_info_get_id (app);
      if (!G_IS_DESKTOP_APP_INFO (app) || !id || !g_str_has_suffix (id, ".desktop"))
        continue;
      const gchar *startup_class = g_desktop_app_info_get_startup_wm_class (G_DESKTOP_APP_INFO (app));
      if (matches_window_class (startup_class, window))
        {
          g_free (match);
          match = g_strdup (id);
          break;
        }
      if (!match && (!startup_class || !*startup_class))
        {
          g_autofree gchar *stem = g_strndup (id, strlen (id) - strlen (".desktop"));
          if (matches_window_class (stem, window))
            match = g_strdup (id);
        }
    }
  g_list_free_full (apps, g_object_unref);
  return match;
}

static void
add_window_pin (GtkMenuItem *item, GtkWidget *box)
{
  Pins *pins = g_object_get_data (G_OBJECT (box), "tasklist-pins");
  WnckWindow *window = g_object_get_data (G_OBJECT (item), "launchpanel-window");
  if (pins->editor)
    {
      gtk_window_present (GTK_WINDOW (pins->editor));
      return;
    }

  const gchar *title = wnck_window_get_name (window);
  g_autofree gchar *target = desktop_id_for_window (window);
  g_autofree gchar *pattern = NULL;
  if (!target)
    {
      gint pid = wnck_window_get_pid (window);
      GStatBuf info;
      g_autofree gchar *proc = pid > 0 ? g_strdup_printf ("/proc/%d", pid) : NULL;
      if (proc && g_stat (proc, &info) == 0 && info.st_uid == getuid ())
        {
          g_autofree gchar *exe = g_build_filename (proc, "exe", NULL);
          target = g_file_read_link (exe, NULL);
          if (target && !is_local_exec (target))
            g_clear_pointer (&target, g_free);
        }
      if (title && *title)
        {
          g_autofree gchar *escaped = g_regex_escape_string (title, -1);
          pattern = g_strdup_printf ("^%s$", escaped);
        }
    }
  Pin suggestion = { .title = (gchar *) (title ? title : ""), .target = target ? target : "",
                     .title_pattern = pattern };
  edit_pin (pins, NULL, &suggestion);
}

void
tasklist_pins_add_window_menu_item (GtkWidget *box, GtkWidget *menu, WnckWindow *window)
{
  if (!g_object_get_data (G_OBJECT (box), "tasklist-pins"))
    return;

  GtkWidget *item = gtk_menu_item_new_with_label (_("Add to LaunchPanel…"));
  GtkWidget *sep = gtk_separator_menu_item_new ();
  g_object_set_data_full (G_OBJECT (item), "launchpanel-window", g_object_ref (window), g_object_unref);
  g_signal_connect_object (item, "activate", G_CALLBACK (add_window_pin), box, 0);
  gtk_menu_shell_prepend (GTK_MENU_SHELL (menu), sep);
  gtk_menu_shell_prepend (GTK_MENU_SHELL (menu), item);
  gtk_widget_show (sep);
  gtk_widget_show (item);
}

static void
pins_free (gpointer data)
{
  Pins *pins = data;
  cancel_title_preview (pins);
  g_weak_ref_clear (&pins->tasklist);
  g_ptr_array_unref (pins->items);
  g_clear_object (&pins->divider_style);
  g_free (pins->path);
  g_free (pins);
}

GtkWidget *
tasklist_pins_new (XfcePanelPlugin *plugin, GtkWidget *tasklist, GtkWidget *hover_area)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  g_autofree gchar *location = xfce_panel_plugin_save_location (plugin, TRUE);
  if (!location)
    return box;
  Pins *pins = g_new0 (Pins, 1);
  g_weak_ref_init (&pins->tasklist, G_OBJECT (tasklist));
  pins->box = box;
  pins->items = g_ptr_array_new_with_free_func (pin_free);
  pins->divider_style = gtk_css_provider_new ();
  gtk_css_provider_load_from_data (pins->divider_style,
                                  "separator { background-image: none; background-color: alpha(currentColor, 0.65); }",
                                  -1, NULL);
  pins->path = g_steal_pointer (&location);
  pins->show_dividers = TRUE;
  g_object_set_data_full (G_OBJECT (box), "tasklist-pins", pins, pins_free);
  g_object_bind_property (G_OBJECT (plugin), "orientation", G_OBJECT (box), "orientation", G_BINDING_SYNC_CREATE);
  g_signal_connect_object (hover_area, "enter-notify-event", G_CALLBACK (taskbar_crossing), box, 0);
  g_signal_connect_object (hover_area, "leave-notify-event", G_CALLBACK (taskbar_crossing), box, 0);
  g_signal_connect_object (hover_area, "motion-notify-event", G_CALLBACK (taskbar_motion), box, 0);
  g_signal_connect_object (hover_area, "unmap", G_CALLBACK (taskbar_unmapped), box, 0);

  GtkWidget *add = gtk_button_new_from_icon_name ("list-add-symbolic", GTK_ICON_SIZE_BUTTON);
  style_button (add);
  gtk_widget_set_tooltip_text (add, _("Add to LaunchPanel"));
  atk_object_set_name (gtk_widget_get_accessible (add), _("Add to LaunchPanel"));
  gtk_box_pack_start (GTK_BOX (box), add, FALSE, FALSE, 0);
  g_signal_connect (add, "clicked", G_CALLBACK (add_application), pins);
  gtk_widget_show_all (add);
  pins->end_divider = make_pin_divider (pins);

  g_autoptr (GKeyFile) file = g_key_file_new ();
  if (g_key_file_load_from_file (file, pins->path, G_KEY_FILE_NONE, NULL))
    {
      if (g_key_file_has_key (file, "LaunchPanel", "show-dividers", NULL))
        pins->show_dividers = g_key_file_get_boolean (file, "LaunchPanel", "show-dividers", NULL);
      if (g_key_file_has_key (file, "LaunchPanel", "collapse-on-mouseout", NULL))
        pins->collapse_on_mouseout = g_key_file_get_boolean (file, "LaunchPanel", "collapse-on-mouseout", NULL);
      pins->signal_events = g_key_file_get_boolean (file, "LaunchPanel", "signal-events", NULL);
      g_auto (GStrv) order = g_key_file_get_string_list (file, "Pins", "order", NULL, NULL);
      for (guint i = 0; order && order[i]; i++)
        {
          if (!g_uuid_string_is_valid (order[i]))
            continue;
          Pin *pin = g_new0 (Pin, 1);
          pin->pins = pins;
          pin->id = g_strdup (order[i]);
          pin->title = g_key_file_get_string (file, order[i], "title", NULL);
          pin->target = g_key_file_get_string (file, order[i], "target", NULL);
          pin->cwd = g_key_file_get_string (file, order[i], "cwd", NULL);
          pin->terminal = g_key_file_get_boolean (file, order[i], "terminal", NULL);
          pin->icon = g_key_file_get_string (file, order[i], "icon", NULL);
          pin->font_size = g_key_file_get_integer (file, order[i], "font-size", NULL);
          if (!pin->terminal || pin->font_size < 0 || pin->font_size > 96)
            pin->font_size = 0;
          pin->keep_open = pin->terminal && g_key_file_get_boolean (file, order[i], "keep-open", NULL);
          pin->prevent_close = g_key_file_get_boolean (file, order[i], "prevent-close", NULL);
          pin->launchpanel_only = g_key_file_get_boolean (file, order[i], "launchpanel-only", NULL);
          g_autofree gchar *csv = g_key_file_get_string (file, order[i], "workspaces", NULL);
          pin->workspaces = parse_workspaces (csv);
          pin->run_as = g_key_file_get_string (file, order[i], "run-as", NULL);
          if (pin->run_as && !*pin->run_as)
            g_clear_pointer (&pin->run_as, g_free);
          pin->wrapper = g_key_file_get_string (file, order[i], "launch-wrapper", NULL);
          if (!pin->terminal && pin->target && !is_web (pin->target))
            {
              pin->arguments = g_key_file_get_string (file, order[i], "arguments", NULL);
              if (pin->arguments && !*g_strstrip (pin->arguments))
                g_clear_pointer (&pin->arguments, g_free);
            }
          if (pin->wrapper && !*pin->wrapper)
            g_clear_pointer (&pin->wrapper, g_free);
          pin->title_pattern = g_key_file_get_string (file, order[i], "title-pattern", NULL);
          if (pin->title_pattern && *pin->title_pattern)
            pin->title_regex = g_regex_new (pin->title_pattern, G_REGEX_CASELESS | G_REGEX_OPTIMIZE, 0, NULL);
          else
            g_clear_pointer (&pin->title_pattern, g_free);
          pin->count_pattern = g_key_file_get_string (file, order[i], "unread-count-pattern", NULL);
          if (pin->count_pattern && *pin->count_pattern)
            pin->count_regex = g_regex_new (pin->count_pattern, G_REGEX_OPTIMIZE, 0, NULL);
          else
            g_clear_pointer (&pin->count_pattern, g_free);
          pin->autostart = !pin->run_as && g_key_file_get_boolean (file, order[i], "autostart", NULL);
          gsize count = 0;
          g_autofree gint *geometry = g_key_file_get_integer_list (file, order[i], "geometry", &count, NULL);
          if (geometry && count == 4 && geometry[2] > 0 && geometry[3] > 0)
            {
              pin->restore_geometry = TRUE;
              pin->x = geometry[0];
              pin->y = geometry[1];
              pin->width = geometry[2];
              pin->height = geometry[3];
            }
          if (!pin->title || !pin->target || !pin->cwd)
            {
              pin_free (pin);
              continue;
            }
          g_ptr_array_add (pins->items, pin);
          make_button (pin);
        }
    }

  layout_pins (pins);
  g_signal_connect (box, "notify::orientation", G_CALLBACK (pin_orientation_changed), pins);
  g_signal_connect (box, "realize", G_CALLBACK (watch_windows), pins);
  return box;
}
