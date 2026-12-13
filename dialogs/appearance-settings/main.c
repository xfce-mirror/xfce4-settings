/*
 *  Copyright (c) 2008 Stephan Arts <stephan@xfce.org>
 *  Copyright (c) 2008 Jannis Pohlmann <jannis@xfce.org>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Library General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#ifdef HAVE_XFCE_REVISION_H
#include "xfce-revision.h"
#endif

#include "common/sun-times.h"
#include "common/theme-utils.h"

#include <cairo-gobject.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <libxfce4ui/libxfce4ui.h>
#include <libxfce4util/libxfce4util.h>
#include <math.h>
#include <string.h>
#include <xfconf/xfconf.h>

#ifdef ENABLE_X11
#include <gdk/gdkx.h>
#include <gtk/gtkx.h>
#endif

#ifdef HAVE_SYS_WAIT_H
#include <sys/wait.h>
#endif

#define INCH_MM 25.4

/* Use a fallback DPI of 96 which should be ok-ish on most systems
 * and is only applied on rare occasions */
#define FALLBACK_DPI 96

/* Increase this number if new gtk settings have been added */
#define INITIALIZE_UINT (1)

enum
{
    COLUMN_THEME_PREVIEW,
    COLUMN_THEME_NAME,
    COLUMN_THEME_DISPLAY_NAME,
    COLUMN_THEME_COMMENT,
    COLUMN_THEME_WARNING,
    N_THEME_COLUMNS
};

enum
{
    COLUMN_RGBA_PIXBUF,
    COLUMN_RGBA_NAME,
    N_RGBA_COLUMNS
};

/* the settings of a rule follow the standard columns of its list */
#define SCHEDULE_COLUMN(column) (XFCE_ITEM_LIST_MODEL_COLUMN_USER + (column))

/* digits after the decimal point in the latitude and longitude spins */
#define SCHEDULE_LOCATION_DIGITS 4

enum
{
    COLOR_FG,
    COLOR_BG,
    COLOR_SELECTED_BG,
    NUM_SYMBOLIC_COLORS
};

static const gchar *xft_hint_styles_array[] = {
    "hintnone", "hintslight", "hintmedium", "hintfull"
};

static const gchar *xft_rgba_array[] = {
    "none", "rgb", "bgr", "vrgb", "vbgr"
};

static const GtkTargetEntry theme_drop_targets[] = {
    { "text/uri-list", 0, 0 }
};

/* Option entries */
static gint opt_socket_id = 0;
static gboolean opt_version = FALSE;
static GOptionEntry option_entries[] = {
    { "socket-id", 's', G_OPTION_FLAG_IN_MAIN, G_OPTION_ARG_INT, &opt_socket_id, N_ ("Settings manager socket"), N_ ("SOCKET ID") },
    { "version", 'v', 0, G_OPTION_ARG_NONE, &opt_version, N_ ("Version information"), NULL },
    { NULL }
};

/* Global xfconf channel */
static XfconfChannel *xsettings_channel;
static GSettings *desktop_interface_gsettings;
static GSettings *xapps_portal_gsettings;

static struct
{
    XfceItemListStore *store; /* the rules, see SCHEDULE_COLUMN */
    GtkWidget *view;
    GtkWidget *status_label;
} schedule;

typedef struct
{
    GtkListStore *list_store;
    GtkTreeView *tree_view;
} preview_data;

typedef struct
{
    gatomicrefcount ref_count;

    GCancellable *cancellable;

    GtkListStore *list_store;
    GtkTreeView *tree_view;

    gchar *active_theme_name;
    gint scale_factor;

    GThreadPool *pool;
    GSList *check_list;
} icon_theme_preview_data;

typedef struct
{
    GtkWidget *check;
    GtkWidget *box;
    GtkWidget *spin;
    gboolean has_value;
} schedule_brightness_data;

typedef struct
{
    icon_theme_preview_data *itpd;
    gchar *icon_theme_name;
    GtkTreeRowReference *row;
    cairo_surface_t *preview;
} icon_theme_theme_preview_data;


static icon_theme_preview_data *icon_theme_preview_loading = NULL;


static void
install_theme (GtkWidget *widget,
               gchar **uris,
               GtkBuilder *builder);

static preview_data *
preview_data_new (GtkListStore *list_store,
                  GtkTreeView *tree_view)
{
    preview_data *pd;

    g_return_val_if_fail (list_store != NULL, NULL);
    g_return_val_if_fail (tree_view != NULL, NULL);
    g_return_val_if_fail (GTK_IS_LIST_STORE (list_store), NULL);
    g_return_val_if_fail (GTK_IS_TREE_VIEW (tree_view), NULL);

    pd = g_slice_new0 (preview_data);
    g_return_val_if_fail (pd != NULL, NULL);

    pd->list_store = list_store;
    pd->tree_view = tree_view;

    g_object_ref (G_OBJECT (pd->list_store));
    g_object_ref (G_OBJECT (pd->tree_view));

    return pd;
}

static void
preview_data_free (preview_data *pd)
{
    if (G_UNLIKELY (pd == NULL))
        return;
    g_object_unref (G_OBJECT (pd->list_store));
    g_object_unref (G_OBJECT (pd->tree_view));
    g_slice_free (preview_data, pd);
}

static icon_theme_preview_data *
icon_theme_preview_data_new (GtkListStore *list_store,
                             GtkTreeView *tree_view)
{
    icon_theme_preview_data *itpd;

    g_return_val_if_fail (GTK_IS_LIST_STORE (list_store), NULL);
    g_return_val_if_fail (GTK_IS_TREE_VIEW (tree_view), NULL);

    if (icon_theme_preview_loading != NULL)
    {
        g_cancellable_cancel (icon_theme_preview_loading->cancellable);
        icon_theme_preview_loading = NULL;
    }

    itpd = g_new0 (icon_theme_preview_data, 1);

    g_atomic_ref_count_init (&itpd->ref_count);
    itpd->cancellable = g_cancellable_new ();
    itpd->list_store = list_store;
    itpd->tree_view = tree_view;

    g_object_ref (G_OBJECT (itpd->list_store));
    g_object_ref (G_OBJECT (itpd->tree_view));

    icon_theme_preview_loading = itpd;

    return itpd;
}

static icon_theme_preview_data *
icon_theme_preview_data_ref (icon_theme_preview_data *itpd)
{
    g_return_val_if_fail (itpd != NULL, NULL);

    g_atomic_ref_count_inc (&itpd->ref_count);
    return itpd;
}

static void
icon_theme_preview_data_unref (icon_theme_preview_data *itpd)
{
    if (G_UNLIKELY (itpd == NULL))
        return;

    if (g_atomic_ref_count_dec (&itpd->ref_count))
    {
        if (icon_theme_preview_loading == itpd)
        {
            icon_theme_preview_loading = NULL;
        }

        g_object_unref (itpd->cancellable);
        g_object_unref (G_OBJECT (itpd->list_store));
        g_object_unref (G_OBJECT (itpd->tree_view));
        g_free (itpd->active_theme_name);
        g_thread_pool_free (itpd->pool, FALSE, FALSE);
        g_slist_free_full (itpd->check_list, g_free);
        g_free (itpd);
    }
}

static void
icon_theme_theme_preview_data_free (icon_theme_theme_preview_data *ittpd)
{
    g_free (ittpd->icon_theme_name);
    gtk_tree_row_reference_free (ittpd->row);
    if (ittpd->preview != NULL)
    {
        cairo_surface_destroy (ittpd->preview);
    }
    icon_theme_preview_data_unref (ittpd->itpd);
    g_free (ittpd);
}



static int
compute_xsettings_dpi (GtkWidget *widget)
{
    GdkScreen *screen;
    int width_mm, height_mm;
    int width, height;
    int dpi;

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    screen = gtk_widget_get_screen (widget);
    width_mm = gdk_screen_get_width_mm (screen);
    height_mm = gdk_screen_get_height_mm (screen);
    dpi = FALLBACK_DPI;

    if (width_mm > 0 && height_mm > 0)
    {
        width = gdk_screen_get_width (screen);
        height = gdk_screen_get_height (screen);
        dpi = MIN (INCH_MM * width / width_mm,
                   INCH_MM * height / height_mm);
    }
    G_GNUC_END_IGNORE_DEPRECATIONS

    return dpi;
}

static void
theme_selection_changed (GtkTreeSelection *selection,
                         const gchar *property)
{
    GtkTreeModel *model;
    gboolean has_selection;
    gchar *name;
    GtkTreeIter iter;

    /* Get the selected list iter */
    has_selection = gtk_tree_selection_get_selected (selection, &model, &iter);
    if (G_LIKELY (has_selection))
    {
        /* Get the theme name */
        gtk_tree_model_get (model, &iter, COLUMN_THEME_NAME, &name, -1);

        /* Store the new theme */
        xfconf_channel_set_string (xsettings_channel, property, name);

        /* Set the matching xfwm4 theme if the selected theme is not an icon theme,
         * the xfconf setting is on, and a matching theme is available */
        if (xfconf_channel_get_bool (xsettings_channel, "/Xfce/SyncThemes", FALSE)
            && strcmp (property, "/Net/ThemeName") == 0)
            theme_utils_set_matching_xfwm4_theme (name);

        /* Cleanup */
        g_free (name);
    }
}

static void
cb_icon_theme_selection_changed (GtkTreeSelection *selection)
{
    /* Set the new icon theme */
    theme_selection_changed (selection, "/Net/IconThemeName");
}

static void
set_gsettings_color_scheme (GSettings *settings,
                            XfconfChannel *channel,
                            const gchar *property_name)
{
    if (settings != NULL)
    {
        GSettingsSchema *schema;
        g_object_get (settings, "settings-schema", &schema, NULL);
        if (g_settings_schema_has_key (schema, "color-scheme"))
        {
            gchar *str = xfconf_channel_get_string (channel, property_name, NULL);
            if (str != NULL && theme_utils_theme_is_dark (str))
                g_settings_set_string (settings, "color-scheme", "prefer-dark");
            else
                g_settings_reset (settings, "color-scheme");
            g_free (str);
        }
        g_settings_schema_unref (schema);
    }
}

static void
cb_ui_theme_selection_changed (GtkTreeSelection *selection)
{
    /* Set the new UI theme */
    theme_selection_changed (selection, "/Net/ThemeName");

    /* Set color scheme in gsettings, so that apps/services that read it apply the correct theme;
     * only here, the theme schedule sets its own color scheme when it changes the theme */
    set_gsettings_color_scheme (desktop_interface_gsettings, xsettings_channel, "/Net/ThemeName");
    set_gsettings_color_scheme (xapps_portal_gsettings, xsettings_channel, "/Net/ThemeName");
}

static void
cb_xfwm4_sync_label_link_activated (GtkLabel *label)
{
    gchar *command;
    GError *error = NULL;

    command = g_find_program_in_path ("xfwm4-settings");
    if (command != NULL && !g_spawn_command_line_async (command, &error))
    {
        xfce_dialog_show_error (NULL, error, _("Failed to display Xfwm4 Settings"));
        g_error_free (error);
    }

    g_free (command);
}

static void
cb_xfwm4_sync_switch_toggled (GObject *self,
                              GParamSpec *pspec,
                              gpointer user_data)
{
    /* Set the new XFWM4 theme */
    if (gtk_switch_get_active (GTK_SWITCH (self)))
        theme_selection_changed (GTK_TREE_SELECTION (user_data), "/Net/ThemeName");
    else
        xfconf_channel_set_string (xfconf_channel_get ("xfwm4"), "/general/theme", "Default");
}

#ifdef ENABLE_X11
static void
cb_window_scaling_factor_combo_changed (GtkComboBox *combo)
{
    gint active;

    /* Get active item, prevent number outside the array (stay within zero-index) */
    active = CLAMP (gtk_combo_box_get_active (combo) + 1, 1, 2);

    /* Save setting */
    xfconf_channel_set_int (xsettings_channel, "/Gdk/WindowScalingFactor", active);
}
#endif

static void
cb_antialias_check_button_toggled (GtkToggleButton *toggle)
{
    gint active;

    /* Don't allow an inconsistent button anymore */
    gtk_toggle_button_set_inconsistent (toggle, FALSE);

    /* Get active */
    active = gtk_toggle_button_get_active (toggle) ? 1 : 0;

    /* Save setting */
    xfconf_channel_set_int (xsettings_channel, "/Xft/Antialias", active);
}

static void
cb_hinting_style_combo_changed (GtkComboBox *combo)
{
    gint active;

    /* Get active item, prevent number outside the array (stay within zero-index) */
    active = CLAMP (gtk_combo_box_get_active (combo), 0, (gint) G_N_ELEMENTS (xft_hint_styles_array) - 1);

    /* Save setting */
    xfconf_channel_set_string (xsettings_channel, "/Xft/HintStyle", xft_hint_styles_array[active]);

    /* Also update /Xft/Hinting to match */
    xfconf_channel_set_int (xsettings_channel, "/Xft/Hinting", active > 0 ? 1 : 0);
}

static void
cb_rgba_style_combo_changed (GtkComboBox *combo)
{
    gint active;

    /* Get active item, prevent number outside the array (stay within zero-index) */
    active = CLAMP (gtk_combo_box_get_active (combo), 0, (gint) G_N_ELEMENTS (xft_rgba_array) - 1);

    /* Save setting */
    xfconf_channel_set_string (xsettings_channel, "/Xft/RGBA", xft_rgba_array[active]);
}

#ifdef ENABLE_X11
static void
cb_custom_dpi_check_button_toggled (GtkToggleButton *custom_dpi_toggle,
                                    GtkSpinButton *custom_dpi_spin)
{
    gint dpi;

    if (gtk_toggle_button_get_active (custom_dpi_toggle))
    {
        /* Custom DPI is activated, so restore the last custom DPI we know about */
        dpi = xfconf_channel_get_int (xsettings_channel, "/Xfce/LastCustomDPI", -1);

        /* Unfortunately, we don't have a valid custom DPI value to use, so compute it */
        if (dpi <= 0)
            dpi = compute_xsettings_dpi (GTK_WIDGET (custom_dpi_toggle));

        /* Apply the computed custom DPI value */
        xfconf_channel_set_int (xsettings_channel, "/Xft/DPI", dpi);

        gtk_widget_set_sensitive (GTK_WIDGET (custom_dpi_spin), TRUE);
    }
    else
    {
        /* Custom DPI is deactivated, so remember the current value as the last custom DPI */
        dpi = gtk_spin_button_get_value_as_int (custom_dpi_spin);
        xfconf_channel_set_int (xsettings_channel, "/Xfce/LastCustomDPI", dpi);

        /* Tell xfsettingsd to compute the value itself */
        xfconf_channel_set_int (xsettings_channel, "/Xft/DPI", -1);

        /* Make the spin button insensitive */
        gtk_widget_set_sensitive (GTK_WIDGET (custom_dpi_spin), FALSE);
    }
}

static void
cb_custom_dpi_spin_button_changed (GtkSpinButton *custom_dpi_spin,
                                   GtkToggleButton *custom_dpi_toggle)
{
    gint dpi = gtk_spin_button_get_value_as_int (custom_dpi_spin);

    if (gtk_widget_is_sensitive (GTK_WIDGET (custom_dpi_spin)) && gtk_toggle_button_get_active (custom_dpi_toggle))
    {
        /* Custom DPI is turned on and the spin button has changed, so remember the value */
        xfconf_channel_set_int (xsettings_channel, "/Xfce/LastCustomDPI", dpi);
    }

    /* Tell xfsettingsd to apply the custom DPI value */
    xfconf_channel_set_int (xsettings_channel, "/Xft/DPI", dpi);
}
#endif

#ifdef ENABLE_SOUND_SETTINGS
static void
cb_sound_theme_combo_changed (GtkComboBox *combo,
                              gpointer user_data)
{
    /* Clear disk-based event sound cache (~/.cache/event-sound-cache*) */
    GFile *cache_dir = g_file_new_for_path (g_get_user_cache_dir ());
    GFileEnumerator *enumerator = g_file_enumerate_children (cache_dir,
                                                             G_FILE_ATTRIBUTE_STANDARD_NAME,
                                                             G_FILE_QUERY_INFO_NONE,
                                                             NULL, NULL);
    if (enumerator != NULL)
    {
        GFileInfo *info;
        while ((info = g_file_enumerator_next_file (enumerator, NULL, NULL)) != NULL)
        {
            const gchar *filename = g_file_info_get_name (info);

            /* libcanberra uses TDB files starting with this prefix */
            if (g_str_has_prefix (filename, "event-sound-cache"))
            {
                GFile *file_to_del = g_file_get_child (cache_dir, filename);
                g_file_delete (file_to_del, NULL, NULL);
                g_object_unref (file_to_del);
            }
            g_object_unref (info);
        }
        g_file_enumerator_close (enumerator, NULL, NULL);
        g_object_unref (enumerator);
    }
    g_object_unref (cache_dir);

    /* Flush PulseAudio/PipeWire RAM samples to force immediate theme reload
     * This pipe finds loaded samples and removes them from the sound server's memory */
    gchar *pactl = g_find_program_in_path ("pactl");
    if (pactl != NULL)
    {
        GError *error = NULL;
        gchar **argv = NULL;
        gchar *command = g_strdup_printf (
            "sh -c \"'%s' list short samples | cut -f2 | xargs -r -I {} '%s' remove-sample {}\"",
            pactl, pactl);

        if (!g_shell_parse_argv (command, NULL, &argv, &error))
        {
            g_warning ("Failed to parse pactl command: %s", error->message);
            g_clear_error (&error);
        }
        else
        {
            if (!g_spawn_async (NULL, argv, NULL,
                                G_SPAWN_SEARCH_PATH
                                    | G_SPAWN_STDOUT_TO_DEV_NULL
                                    | G_SPAWN_STDERR_TO_DEV_NULL,
                                NULL, NULL, NULL, &error))
            {
                g_warning ("Failed to start pactl cleanup process: %s", error->message);
                g_clear_error (&error);
            }
            g_strfreev (argv);
        }

        g_free (command);
        g_free (pactl);
    }
}

static void
add_sound_themes_from_dir (GtkComboBoxText *combo,
                           GHashTable *found_themes,
                           const gchar *base_dir)
{
    GDir *dir = g_dir_open (base_dir, 0, NULL);
    if (dir == NULL)
        return;

    const gchar *name;
    while ((name = g_dir_read_name (dir)) != NULL)
    {
        gchar *test_file = g_build_filename (base_dir, name, "index.theme", NULL);
        if (g_file_test (test_file, G_FILE_TEST_EXISTS))
        {
            if (!g_hash_table_contains (found_themes, name))
            {
                gtk_combo_box_text_append (combo, name, name);
                g_hash_table_add (found_themes, g_strdup (name));
            }
        }
        g_free (test_file);
    }
    g_dir_close (dir);
}

static void
appearance_settings_load_sound_themes (GtkComboBoxText *combo,
                                       GtkLabel *label_sound_theme)
{
    GHashTable *found_themes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

    const gchar *user_data_dir = g_get_user_data_dir ();
    gchar *user_path = g_build_filename (user_data_dir, "sounds", NULL);
    add_sound_themes_from_dir (combo, found_themes, user_path);
    g_free (user_path);

    const gchar *const *system_dirs = g_get_system_data_dirs ();
    for (guint i = 0; system_dirs[i] != NULL; i++)
    {
        gchar *path = g_build_filename (system_dirs[i], "sounds", NULL);
        add_sound_themes_from_dir (combo, found_themes, path);
        g_free (path);
    }

    if (g_hash_table_size (found_themes) == 0)
    {
        const gchar *tooltip_text =
            _("No sound themes found. Install themes in /usr/share/sounds or ~/.local/share/sounds");
        gtk_widget_set_tooltip_text (GTK_WIDGET (combo), tooltip_text);
        gtk_widget_set_tooltip_text (GTK_WIDGET (label_sound_theme), tooltip_text);
    }
    else
    {
        gchar *theme = xfconf_channel_get_string (xsettings_channel, "/Net/SoundThemeName", "freedesktop");
        if (!gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), theme))
        {
            /* Invalid theme in settings -> select first item as a sane default */
            GtkTreeIter iter;
            GtkTreeModel *model = gtk_combo_box_get_model (GTK_COMBO_BOX (combo));
            if (gtk_tree_model_get_iter_first (model, &iter))
                gtk_combo_box_set_active_iter (GTK_COMBO_BOX (combo), &iter);
        }
        g_free (theme);
    }

    g_hash_table_destroy (found_themes);
}
#endif

static cairo_surface_t *
create_preview_image_surface (gint scale_factor)
{
    cairo_surface_t *preview = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, 44 * scale_factor, 44 * scale_factor);
    cairo_surface_set_device_scale (preview, scale_factor, scale_factor);
    return preview;
}

static gboolean
assign_icon_theme_preview (gpointer data)
{
    icon_theme_theme_preview_data *ittpd = data;

    if (!g_cancellable_is_cancelled (ittpd->itpd->cancellable))
    {
        GtkTreePath *tree_path = gtk_tree_row_reference_get_path (ittpd->row);
        if (tree_path != NULL)
        {
            GtkTreeIter iter;
            if (gtk_tree_model_get_iter (GTK_TREE_MODEL (ittpd->itpd->list_store), &iter, tree_path))
            {
                gtk_list_store_set (ittpd->itpd->list_store, &iter,
                                    COLUMN_THEME_PREVIEW, ittpd->preview,
                                    -1);
            }

            gtk_tree_path_free (tree_path);
        }
    }

    return FALSE;
}

static void
load_icon_theme_preview (gpointer data,
                         gpointer user_data)
{
    static const struct
    {
        const gchar *icon_name;
        int coords[2];
    } preview_icons[] = {
        { "folder", { 4, 4 } },
        { "go-down", { 24, 4 } },
        { "audio-volume-high", { 4, 24 } },
        { "web-browser", { 24, 24 } },
    };

    icon_theme_theme_preview_data *ittpd = data;
    icon_theme_preview_data *itpd = ittpd->itpd;

    if (!g_cancellable_is_cancelled (itpd->cancellable))
    {
        GtkIconTheme *icon_theme;
        cairo_t *cr;

        icon_theme = gtk_icon_theme_new ();
        gtk_icon_theme_set_custom_theme (icon_theme, ittpd->icon_theme_name);

        ittpd->preview = create_preview_image_surface (itpd->scale_factor);
        cr = cairo_create (ittpd->preview);

        for (gsize p = 0; p < G_N_ELEMENTS (preview_icons); p++)
        {
            GdkPixbuf *icon = NULL;
            if (gtk_icon_theme_has_icon (icon_theme, preview_icons[p].icon_name))
                icon = gtk_icon_theme_load_icon_for_scale (icon_theme, preview_icons[p].icon_name, 16, itpd->scale_factor, GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
            else if (gtk_icon_theme_has_icon (icon_theme, "image-missing"))
                icon = gtk_icon_theme_load_icon_for_scale (icon_theme, "image-missing", 16, itpd->scale_factor, GTK_ICON_LOOKUP_FORCE_SIZE, NULL);

            if (icon)
            {
                cairo_save (cr);

                cairo_translate (cr, preview_icons[p].coords[0], preview_icons[p].coords[1]);
                cairo_scale (cr, 1.0 / itpd->scale_factor, 1.0 / itpd->scale_factor);

                gdk_cairo_set_source_pixbuf (cr, icon, 0, 0);
                cairo_paint (cr);

                cairo_restore (cr);
                g_object_unref (icon);
            }
        }

        cairo_destroy (cr);
        g_object_unref (icon_theme);
    }

    // NB: even if we're cancelled, we'd prefer the freeing/unreffing of the
    // preview data to happen on the main thread, so we'll still push an idle
    // function and free the data there.
    g_idle_add_full (G_PRIORITY_DEFAULT,
                     assign_icon_theme_preview,
                     ittpd,
                     (GDestroyNotify) icon_theme_theme_preview_data_free);
}

static void
handle_icon_theme (icon_theme_preview_data *itpd,
                   GFile *icon_theme_path)
{
    /* Build filename for the index.theme of the current icon theme directory */
    gchar *index_filename = g_build_filename (g_file_peek_path (icon_theme_path), "index.theme", NULL);

    /* Try to open the theme index file */
    XfceRc *index_file = xfce_rc_simple_open (index_filename, TRUE);

    gchar *file = g_file_get_basename (icon_theme_path);

    if (index_file != NULL
        && g_slist_find_custom (itpd->check_list, file, (GCompareFunc) g_utf8_collate) == NULL)
    {
        /* Set the icon theme group */
        xfce_rc_set_group (index_file, "Icon Theme");

        /* Check if the icon theme is valid and visible to the user */
        if (G_LIKELY (xfce_rc_has_entry (index_file, "Directories")
                      && !xfce_rc_read_bool_entry (index_file, "Hidden", FALSE)))
        {
            GError *error = NULL;
            gchar *warning_tooltip = NULL;
            cairo_surface_t *preview;
            const gchar *theme_name;
            const gchar *theme_comment;
            gchar *name_escaped;
            gchar *comment_escaped;
            gchar *visible_name;
            gchar *cache_filename;
            GtkTreeIter iter;
            GtkTreePath *tree_path;
            icon_theme_theme_preview_data *ittpd;

            /* Insert the theme in the check list */
            itpd->check_list = g_slist_prepend (itpd->check_list, g_strdup (file));

            /* Create the icon-theme preview (blank placeholder) */
            preview = create_preview_image_surface (itpd->scale_factor);

            /* Get translated icon theme name and comment */
            theme_name = xfce_rc_read_entry (index_file, "Name", file);
            theme_comment = xfce_rc_read_entry (index_file, "Comment", NULL);

            /* Escape the theme's name and comment, since they are markup, not text */
            name_escaped = g_markup_escape_text (theme_name, -1);
            comment_escaped = theme_comment ? g_markup_escape_text (theme_comment, -1) : NULL;
            visible_name = g_strdup_printf ("<b>%s</b>\n%s", name_escaped, comment_escaped);
            g_free (name_escaped);
            g_free (comment_escaped);

            /* Cache filename */
            cache_filename = g_build_filename (g_file_peek_path (icon_theme_path), "icon-theme.cache", NULL);

            if (!g_file_test (cache_filename, G_FILE_TEST_IS_REGULAR))
            {
                /* If the theme has no cache, mention this in the tooltip */
                warning_tooltip = g_strdup_printf (_("Warning: this icon theme has no cache file. You can create this by "
                                                     "running <i>gtk-update-icon-cache -f -t %s/</i> in a terminal emulator."),
                                                   g_file_peek_path (icon_theme_path));
            }
            else if (g_strcmp0 (file, "Adwaita") == 0 || g_strcmp0 (file, "HighContrast") == 0)
            {
                /* If the theme is known to be incomplete (does not follow fd.org standards), mention this in the tooltip */
                warning_tooltip = g_strdup (_("Warning: this icon theme is incomplete. Some icons will be missing."));
            }
            else if (g_strcmp0 (file, "gnome") == 0 || g_strcmp0 (file, "hicolor") == 0)
            {
                /* These actually are no full themes by purpose */
                warning_tooltip = g_strdup (_("Warning: this icon theme is incomplete. It only provides a base set of icons from which other themes can inherit."));
            }

            g_free (cache_filename);

            /* Append icon theme to the list store */
            gtk_list_store_append (itpd->list_store, &iter);
            gtk_list_store_set (itpd->list_store, &iter,
                                COLUMN_THEME_PREVIEW, preview,
                                COLUMN_THEME_NAME, file,
                                COLUMN_THEME_DISPLAY_NAME, visible_name,
                                COLUMN_THEME_WARNING, warning_tooltip != NULL,
                                COLUMN_THEME_COMMENT, warning_tooltip,
                                -1);
            tree_path = gtk_tree_model_get_path (GTK_TREE_MODEL (itpd->list_store), &iter);

            /* Check if this is the active theme, if so, select it */
            if (G_UNLIKELY (g_utf8_collate (file, itpd->active_theme_name) == 0))
            {
                gtk_tree_selection_select_path (gtk_tree_view_get_selection (itpd->tree_view), tree_path);
                gtk_tree_view_scroll_to_cell (itpd->tree_view, tree_path, NULL, TRUE, 0.5, 0);
            }

            cairo_surface_destroy (preview);

            ittpd = g_new0 (icon_theme_theme_preview_data, 1);
            ittpd->itpd = icon_theme_preview_data_ref (itpd);
            ittpd->icon_theme_name = g_strdup (file);
            ittpd->row = gtk_tree_row_reference_new (GTK_TREE_MODEL (itpd->list_store), tree_path);

            g_thread_pool_push (itpd->pool, ittpd, &error);
            if (error != NULL)
            {
                g_message ("Failed to push loading for icon theme '%s' onto thread pool: %s", file, error->message);
                g_error_free (error);
                icon_theme_theme_preview_data_free (ittpd);
            }

            gtk_tree_path_free (tree_path);
            g_free (visible_name);
            g_free (warning_tooltip);
        }
    }

    if (index_file != NULL)
    {
        xfce_rc_close (index_file);
    }
    g_free (file);
    g_free (index_filename);
}

static void
icon_theme_root_path_files_ready (GObject *source,
                                  GAsyncResult *res,
                                  gpointer user_data)
{
    icon_theme_preview_data *itpd = user_data;
    GFileEnumerator *enumerator = G_FILE_ENUMERATOR (source);
    GError *error = NULL;
    GList *file_infos = g_file_enumerator_next_files_finish (enumerator, res, &error);
    if (error != NULL)
    {
        GFile *parent = g_file_enumerator_get_container (enumerator);
        g_message ("Failed to read list of files from icon themes root: '%s': %s", g_file_peek_path (parent), error->message);
        g_error_free (error);
        g_object_unref (enumerator);
        icon_theme_preview_data_unref (itpd);
    }
    else if (file_infos == NULL)
    {
        g_object_unref (enumerator);
        icon_theme_preview_data_unref (itpd);
    }
    else
    {
        for (GList *l = file_infos; l != NULL; l = l->next)
        {
            GFileInfo *file_info = G_FILE_INFO (l->data);
            GFile *file = g_file_enumerator_get_child (enumerator, file_info);
            handle_icon_theme (itpd, file);
            g_object_unref (file);
        }

        g_list_free_full (file_infos, g_object_unref);

        // NB: don't re-ref itpd here; we'll "maintain" the ref that _enumerate_ready() took.
        g_file_enumerator_next_files_async (enumerator,
                                            20,
                                            G_PRIORITY_LOW,
                                            itpd->cancellable,
                                            icon_theme_root_path_files_ready,
                                            itpd);
    }
}

static void
icon_theme_root_path_enumerate_ready (GObject *source,
                                      GAsyncResult *res,
                                      gpointer user_data)
{
    icon_theme_preview_data *itpd = user_data;
    GFile *path = G_FILE (source);
    GError *error = NULL;
    GFileEnumerator *enumerator = g_file_enumerate_children_finish (path, res, &error);
    if (enumerator == NULL)
    {
        if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        {
            g_message ("Failed to enumerate icon themes root '%s': %s", g_file_peek_path (path), error->message);
        }
        g_error_free (error);
    }
    else
    {
        if (icon_theme_preview_data_ref (itpd) != NULL)
        {
            g_file_enumerator_next_files_async (enumerator,
                                                20,
                                                G_PRIORITY_LOW,
                                                itpd->cancellable,
                                                icon_theme_root_path_files_ready,
                                                itpd);
        }
    }

    g_object_unref (path);
    icon_theme_preview_data_unref (itpd);
}


static gboolean
appearance_settings_load_icon_themes (gpointer user_data)
{
    icon_theme_preview_data *itpd = user_data;
    gchar **icon_theme_dirs;
    gsize i;
    GError *error = NULL;

    g_return_val_if_fail (itpd != NULL, FALSE);

    itpd->scale_factor = gtk_widget_get_scale_factor (GTK_WIDGET (itpd->tree_view));

    /* Determine current theme */
    itpd->active_theme_name = xfconf_channel_get_string (xsettings_channel, "/Net/IconThemeName", "Rodent");

    /* Determine directories to look in for icon themes */
    icon_theme_dirs = theme_utils_get_theme_dirs (XFCE_RESOURCE_ICONS, "icons");

    itpd->pool = g_thread_pool_new (load_icon_theme_preview, NULL, 1, TRUE, &error);
    if (itpd->pool == NULL)
    {
        g_critical ("Failed to start thread pool for icon theme loading: %s", error->message);
        g_strfreev (icon_theme_dirs);
        g_error_free (error);
        return FALSE;
    }

    for (i = 0; icon_theme_dirs[i] != NULL; ++i)
    {
        GFile *path = g_file_new_for_path (icon_theme_dirs[i]);
        g_file_enumerate_children_async (path,
                                         "standard::",
                                         G_FILE_QUERY_INFO_NONE,
                                         G_PRIORITY_LOW,
                                         itpd->cancellable,
                                         icon_theme_root_path_enumerate_ready,
                                         icon_theme_preview_data_ref (itpd));
    }

    /* Free list of base directories */
    g_strfreev (icon_theme_dirs);

    return FALSE;
}

static gboolean
appearance_settings_load_ui_themes (gpointer user_data)
{
    preview_data *pd = user_data;
    GtkListStore *list_store;
    GtkTreeView *tree_view;
    GDir *dir;
    GtkTreePath *tree_path;
    GtkTreeIter iter;
    XfceRc *index_file;
    const gchar *file;
    gchar **ui_theme_dirs;
    gchar *index_filename;
    const gchar *theme_name;
    const gchar *theme_comment;
    gchar *active_theme_name;
    gchar *gtkrc_filename;
    gchar *gtkcss_filename;
    gchar *xfwm4_filename;
    gchar *notifyd_filename;
    gchar *theme_name_markup;
    gchar *comment_escaped;
    gint i;
    GSList *check_list = NULL;
    gboolean has_gtk2;
    gboolean has_xfwm4;
    gboolean has_notifyd;

    list_store = pd->list_store;
    tree_view = pd->tree_view;

    /* Determine current theme */
    active_theme_name = xfconf_channel_get_string (xsettings_channel, "/Net/ThemeName", "Default");

    /* Determine directories to look in for ui themes */
    ui_theme_dirs = theme_utils_get_theme_dirs (XFCE_RESOURCE_THEMES, "themes");

    /* Iterate over all base directories */
    for (i = 0; ui_theme_dirs[i] != NULL; ++i)
    {
        /* Open directory handle */
        dir = g_dir_open (ui_theme_dirs[i], 0, NULL);

        /* Try next base directory if this one cannot be read */
        if (G_UNLIKELY (dir == NULL))
            continue;

        /* Iterate over filenames in the directory */
        while ((file = g_dir_read_name (dir)) != NULL)
        {
            /* Build the filenames for theme components */
            gtkrc_filename = g_build_filename (ui_theme_dirs[i], file, "gtk-2.0", "gtkrc", NULL);
            gtkcss_filename = g_build_filename (ui_theme_dirs[i], file, "gtk-3.0", "gtk.css", NULL);
            xfwm4_filename = g_build_filename (ui_theme_dirs[i], file, "xfwm4", "themerc", NULL);
            notifyd_filename = g_build_filename (ui_theme_dirs[i], file, "xfce-notify-4.0", "gtk.css", NULL);

            /* Check if the gtk.css file exists and the theme is not already in the list */
            if (g_file_test (gtkcss_filename, G_FILE_TEST_EXISTS)
                && g_slist_find_custom (check_list, file, (GCompareFunc) g_utf8_collate) == NULL)
            {
                /* Insert the theme in the check list */
                check_list = g_slist_prepend (check_list, g_strdup (file));

                /* Build filename for the index.theme of the current ui theme directory */
                index_filename = g_build_filename (ui_theme_dirs[i], file, "index.theme", NULL);

                /* Try to open the theme index file */
                index_file = xfce_rc_simple_open (index_filename, TRUE);

                if (G_LIKELY (index_file != NULL))
                {
                    /* Get translated ui theme name and comment */
                    theme_name = xfce_rc_read_entry (index_file, "Name", file);
                    theme_comment = xfce_rc_read_entry (index_file, "Comment", NULL);

                    /* Escape the comment because tooltips are markup, not text */
                    comment_escaped = theme_comment ? g_markup_escape_text (theme_comment, -1) : NULL;
                }
                else
                {
                    /* Set defaults */
                    theme_name = file;
                    comment_escaped = NULL;
                }

                /* Check if the gtk2 gtkrc, xfwm4 themerc, etc. files exist */
                has_gtk2 = FALSE;
                has_xfwm4 = FALSE;
                has_notifyd = FALSE;

                if (g_file_test (gtkrc_filename, G_FILE_TEST_EXISTS | G_FILE_TEST_IS_REGULAR))
                    has_gtk2 = TRUE;
                if (g_file_test (xfwm4_filename, G_FILE_TEST_EXISTS | G_FILE_TEST_IS_REGULAR))
                    has_xfwm4 = TRUE;
                if (g_file_test (notifyd_filename, G_FILE_TEST_EXISTS | G_FILE_TEST_IS_REGULAR))
                    has_notifyd = TRUE;

                /* Compose the final markup text */
                theme_name_markup = g_strdup_printf ("<b>%s</b>\nGtk3", theme_name);

                if (has_gtk2)
                {
                    gchar *temp = g_strconcat (theme_name_markup, ", Gtk2", NULL);
                    g_free (theme_name_markup);
                    theme_name_markup = temp;
                }
                if (has_xfwm4)
                {
                    gchar *temp = g_strconcat (theme_name_markup, ", Xfwm4", NULL);
                    g_free (theme_name_markup);
                    theme_name_markup = temp;
                }
                if (has_notifyd)
                {
                    gchar *temp = g_strconcat (theme_name_markup, ", Xfce4-notifyd", NULL);
                    g_free (theme_name_markup);
                    theme_name_markup = temp;
                }

                /* Append ui theme to the list store */
                gtk_list_store_append (list_store, &iter);
                gtk_list_store_set (list_store, &iter,
                                    COLUMN_THEME_NAME, file,
                                    COLUMN_THEME_DISPLAY_NAME, theme_name_markup,
                                    COLUMN_THEME_WARNING, !has_xfwm4,
                                    COLUMN_THEME_COMMENT, comment_escaped, -1);

                /* Cleanup */
                if (G_LIKELY (index_file != NULL))
                    xfce_rc_close (index_file);
                g_free (comment_escaped);
                g_free (theme_name_markup);

                /* Check if this is the active theme, if so, select it */
                if (G_UNLIKELY (g_utf8_collate (file, active_theme_name) == 0))
                {
                    tree_path = gtk_tree_model_get_path (GTK_TREE_MODEL (list_store), &iter);
                    gtk_tree_selection_select_path (gtk_tree_view_get_selection (tree_view), tree_path);
                    gtk_tree_view_scroll_to_cell (tree_view, tree_path, NULL, TRUE, 0.5, 0);
                    gtk_tree_path_free (tree_path);
                }

                /* Free theme index filename */
                g_free (index_filename);
            }

            /* Free filenames */
            g_free (gtkrc_filename);
            g_free (gtkcss_filename);
            g_free (xfwm4_filename);
            g_free (notifyd_filename);
        }

        /* Close directory handle */
        g_dir_close (dir);
    }

    /* Free active theme name */
    g_free (active_theme_name);

    /* Free list of base directories */
    g_strfreev (ui_theme_dirs);

    /* Free the check list */
    g_slist_free_full (check_list, g_free);

    return FALSE;
}

static void
appearance_settings_dialog_channel_property_changed (XfconfChannel *channel,
                                                     const gchar *property_name,
                                                     const GValue *value,
                                                     GtkBuilder *builder)
{
    GObject *object;
    gchar *str;
    guint i;
    gint antialias, dpi, custom_dpi;
    GtkTreeModel *model;

    g_return_if_fail (property_name != NULL);
    g_return_if_fail (GTK_IS_BUILDER (builder));

    if (strcmp (property_name, "/Xft/RGBA") == 0)
    {
        str = xfconf_channel_get_string (xsettings_channel, property_name, xft_rgba_array[0]);
        for (i = 0; i < G_N_ELEMENTS (xft_rgba_array); i++)
        {
            if (strcmp (str, xft_rgba_array[i]) == 0)
            {
                object = gtk_builder_get_object (builder, "xft_rgba_combo_box");
                gtk_combo_box_set_active (GTK_COMBO_BOX (object), i);
                break;
            }
        }
        g_free (str);
    }
    else if (strcmp (property_name, "/Gdk/WindowScalingFactor") == 0)
    {
        i = xfconf_channel_get_int (xsettings_channel, property_name, 1);
        object = gtk_builder_get_object (builder, "gdk_window_scaling_factor_combo_box");
        gtk_combo_box_set_active (GTK_COMBO_BOX (object), i - 1);
    }
    else if (strcmp (property_name, "/Xft/HintStyle") == 0)
    {
        str = xfconf_channel_get_string (xsettings_channel, property_name, xft_hint_styles_array[0]);
        for (i = 0; i < G_N_ELEMENTS (xft_hint_styles_array); i++)
        {
            if (strcmp (str, xft_hint_styles_array[i]) == 0)
            {
                object = gtk_builder_get_object (builder, "xft_hinting_style_combo_box");
                gtk_combo_box_set_active (GTK_COMBO_BOX (object), i);
                break;
            }
        }
        g_free (str);
    }
    else if (strcmp (property_name, "/Xft/Antialias") == 0)
    {
        object = gtk_builder_get_object (builder, "xft_antialias_check_button");
        antialias = xfconf_channel_get_int (xsettings_channel, property_name, -1);
        switch (antialias)
        {
            case 1:
                gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (object), TRUE);
                break;

            case 0:
                gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (object), FALSE);
                break;

            default: /* -1 */
                gtk_toggle_button_set_inconsistent (GTK_TOGGLE_BUTTON (object), TRUE);
                break;
        }
    }
    else if (strcmp (property_name, "/Xft/DPI") == 0)
    {
        /* The DPI has changed, so get its value and the last known custom value */
        dpi = xfconf_channel_get_int (xsettings_channel, property_name, FALLBACK_DPI);
        custom_dpi = xfconf_channel_get_int (xsettings_channel, "/Xfce/LastCustomDPI", -1);

        /* Activate the check button if we're using a custom DPI */
        object = gtk_builder_get_object (builder, "xft_custom_dpi_check_button");
        gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (object), dpi >= 0);

        /* If we're not using a custom DPI, compute the future custom DPI automatically */
        if (custom_dpi == -1)
            custom_dpi = compute_xsettings_dpi (GTK_WIDGET (object));

        object = gtk_builder_get_object (builder, "xft_custom_dpi_spin_button");

        if (dpi > 0)
        {
            /* We're using a custom DPI, so use the current DPI setting for the spin value */
            gtk_spin_button_set_value (GTK_SPIN_BUTTON (object), dpi);
        }
        else
        {
            /* Set the spin button value to the last custom DPI */
            gtk_spin_button_set_value (GTK_SPIN_BUTTON (object), custom_dpi);
        }
    }
    else if (strcmp (property_name, "/Net/ThemeName") == 0)
    {
        GtkTreeIter iter;

        object = gtk_builder_get_object (builder, "gtk_theme_treeview");
        model = gtk_tree_view_get_model (GTK_TREE_VIEW (object));

        if (gtk_tree_selection_get_selected (gtk_tree_view_get_selection (GTK_TREE_VIEW (object)),
                                             &model,
                                             &iter))
        {
            gchar *selected_name;
            gchar *new_name;

            gtk_tree_model_get (model, &iter, COLUMN_THEME_NAME, &selected_name, -1);

            new_name = xfconf_channel_get_string (channel, property_name, NULL);

            g_free (selected_name);
            g_free (new_name);
        }
    }
    else if (strcmp (property_name, "/Net/IconThemeName") == 0)
    {
        GtkTreeIter iter;
        gboolean reload;

        reload = TRUE;

        object = gtk_builder_get_object (builder, "icon_theme_treeview");
        model = gtk_tree_view_get_model (GTK_TREE_VIEW (object));

        if (gtk_tree_selection_get_selected (gtk_tree_view_get_selection (GTK_TREE_VIEW (object)),
                                             &model,
                                             &iter))
        {
            gchar *selected_name;
            gchar *new_name;

            gtk_tree_model_get (model, &iter, COLUMN_THEME_NAME, &selected_name, -1);

            new_name = xfconf_channel_get_string (channel, property_name, NULL);

            reload = (strcmp (new_name, selected_name) != 0);

            g_free (selected_name);
            g_free (new_name);
        }


        if (reload)
        {
            icon_theme_preview_data *itpd;

            gtk_list_store_clear (GTK_LIST_STORE (model));
            itpd = icon_theme_preview_data_new (GTK_LIST_STORE (model), GTK_TREE_VIEW (object));
            if (itpd)
                g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                                 appearance_settings_load_icon_themes,
                                 itpd,
                                 (GDestroyNotify) icon_theme_preview_data_unref);
        }
    }
    else if (strcmp (property_name, "/Gtk/MonospaceFontName") == 0)
    {
        /* Keep gsettings in sync */
        if (desktop_interface_gsettings != NULL)
        {
            str = xfconf_channel_get_string (channel, property_name, NULL);
            g_settings_set_string (desktop_interface_gsettings, "monospace-font-name", str);
            g_free (str);
        }
    }
}

static void
cb_theme_uri_dropped (GtkWidget *widget,
                      GdkDragContext *drag_context,
                      gint x,
                      gint y,
                      GtkSelectionData *data,
                      guint info,
                      guint timestamp,
                      GtkBuilder *builder)
{
    gchar **uris;

    uris = gtk_selection_data_get_uris (data);

    if (uris)
        install_theme (widget, uris, builder);
    else
        return;
}

static void
install_theme (GtkWidget *widget,
               gchar **uris,
               GtkBuilder *builder)
{
    gchar *argv[3];
    guint i;
    GError *error = NULL;
    gint status;
    GtkWidget *toplevel = gtk_widget_get_toplevel (widget);
    gchar *filename;
    GdkCursor *cursor;
    GdkWindow *gdkwindow;
    gboolean something_installed = FALSE;
    GObject *object;
    GtkTreeModel *model;
    preview_data *pd;
    icon_theme_preview_data *itpd;

    argv[0] = HELPERDIR G_DIR_SEPARATOR_S "appearance-install-theme";
    argv[2] = NULL;

    /* inform the user we are installing the theme */
    gdkwindow = gtk_widget_get_window (widget);
    cursor = gdk_cursor_new_from_name (gtk_widget_get_display (widget), "wait");
    if (cursor != NULL)
    {
        gdk_window_set_cursor (gdkwindow, cursor);
        g_object_unref (cursor);
    }

    /* iterate main loop to show cursor */
    while (gtk_events_pending ())
        gtk_main_iteration ();

    for (i = 0; uris[i] != NULL; i++)
    {
        filename = g_filename_from_uri (uris[i], NULL, NULL);
        if (filename == NULL)
            continue;

        argv[1] = filename;

        if (g_spawn_sync (NULL, argv, NULL, 0, NULL, NULL, NULL, NULL, &status, &error)
            && status > 0)
        {
            switch (WEXITSTATUS (status))
            {
                case 2:
                    g_set_error (&error, G_SPAWN_ERROR, 0,
                                 _("File is too large, installation aborted"));
                    break;

                case 3:
                    g_set_error_literal (&error, G_SPAWN_ERROR, 0,
                                         _("Failed to create temporary directory"));
                    break;

                case 4:
                    g_set_error_literal (&error, G_SPAWN_ERROR, 0,
                                         _("Failed to extract archive"));
                    break;

                case 5:
                    g_set_error_literal (&error, G_SPAWN_ERROR, 0,
                                         _("Unknown format, only archives and directories are supported"));
                    break;

                case 6:
                    g_set_error_literal (&error, G_SPAWN_ERROR, 0,
                                         _("Not a valid theme package"));
                    break;

                default:
                    g_set_error (&error, G_SPAWN_ERROR,
                                 0, _("An unknown error, exit code is %d"), WEXITSTATUS (status));
                    break;
            }
        }

        if (error != NULL)
        {
            xfce_dialog_show_error (GTK_WINDOW (toplevel), error, _("Failed to install theme"));
            g_clear_error (&error);
        }
        else
        {
            something_installed = TRUE;
        }

        g_free (filename);
    }

    g_strfreev (uris);
    gdk_window_set_cursor (gdkwindow, NULL);

    if (something_installed)
    {
        /* reload icon theme treeview in an idle loop */
        object = gtk_builder_get_object (builder, "icon_theme_treeview");
        model = gtk_tree_view_get_model (GTK_TREE_VIEW (object));
        gtk_list_store_clear (GTK_LIST_STORE (model));
        itpd = icon_theme_preview_data_new (GTK_LIST_STORE (model), GTK_TREE_VIEW (object));
        if (itpd)
            g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                             appearance_settings_load_icon_themes,
                             itpd,
                             (GDestroyNotify) icon_theme_preview_data_unref);

        /* reload gtk theme treeview */
        object = gtk_builder_get_object (builder, "gtk_theme_treeview");
        model = gtk_tree_view_get_model (GTK_TREE_VIEW (object));
        gtk_list_store_clear (GTK_LIST_STORE (model));
        pd = preview_data_new (GTK_LIST_STORE (model), GTK_TREE_VIEW (object));
        if (pd)
            g_idle_add_full (G_PRIORITY_HIGH_IDLE,
                             appearance_settings_load_ui_themes,
                             pd,
                             (GDestroyNotify) preview_data_free);
    }
}

/* what a change of the style affects, in a popover at the info button */
static void
cb_gtk_theme_info_clicked (GtkWidget *button)
{
    GtkWidget *popover, *label;

    popover = gtk_popover_new (button);
    label = gtk_label_new (_("The theme used for Xfce and other GTK applications. Some themes only affect GTK2/GTK3 "
                             "applications, other themes as well affect GTK4 applications. Additional themes e.g. "
                             "can be installed by the package manager of your distribution.\n\n"
                             "Choosing a dark theme will set a GTK \"prefer-dark\" setting. Foreign applications "
                             "can follow that setting, though not all of them will do so, depending on the used "
                             "toolkit and the application preferences."));
    gtk_label_set_line_wrap (GTK_LABEL (label), TRUE);
    gtk_label_set_max_width_chars (GTK_LABEL (label), 40);
    gtk_label_set_xalign (GTK_LABEL (label), 0.0);
    gtk_container_set_border_width (GTK_CONTAINER (popover), 12);
    gtk_container_add (GTK_CONTAINER (popover), label);
    g_signal_connect (popover, "closed", G_CALLBACK (gtk_widget_destroy), NULL);
    gtk_widget_show_all (popover);
    gtk_popover_popup (GTK_POPOVER (popover));
}

static void
appearance_settings_install_theme_cb (GtkButton *widget,
                                      GtkBuilder *builder)
{
    GtkWidget *window;
    GtkWidget *dialog;
    GtkFileChooserAction action = GTK_FILE_CHOOSER_ACTION_OPEN;
    GtkFileFilter *filter;
    gint res;
    gchar *theme;
    gchar *title;

    window = gtk_widget_get_toplevel (GTK_WIDGET (widget));
    g_object_get (G_OBJECT (widget), "name", &theme, NULL);
    title = g_strdup_printf (_("Install %s theme"), theme);
    dialog = gtk_file_chooser_dialog_new (title, GTK_WINDOW (window),
                                          action, _("_Cancel"),
                                          GTK_RESPONSE_CANCEL, _("_Open"),
                                          GTK_RESPONSE_ACCEPT, NULL);
    filter = gtk_file_filter_new ();
    gtk_file_filter_add_pattern (filter, "*.tar*");
    gtk_file_filter_add_pattern (filter, "*.zip");
    gtk_file_chooser_set_filter (GTK_FILE_CHOOSER (dialog), filter);
    gtk_file_chooser_set_select_multiple (GTK_FILE_CHOOSER (dialog), FALSE);

    res = gtk_dialog_run (GTK_DIALOG (dialog));
    if (res == GTK_RESPONSE_ACCEPT)
    {
        gchar *filename;
        gchar **uris;
        GtkFileChooser *chooser = GTK_FILE_CHOOSER (dialog);

        uris = g_new0 (gchar *, 2);
        filename = gtk_file_chooser_get_filename (chooser);
        uris[0] = g_filename_to_uri (filename, NULL, NULL);
        install_theme (window, uris, builder);
        g_free (filename);
    }

    gtk_widget_destroy (dialog);
    g_free (title);
    g_free (theme);
}

static cairo_surface_t *
appearance_settings_draw_subpixel_icon (gboolean is_rgb,
                                        gboolean is_vertical,
                                        gint size,
                                        gint scale_factor)
{
    cairo_surface_t *surface;
    cairo_t *cr;
    gint color_width;
    double colors[3][3] = { { 0.0 } };

    surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, size * scale_factor, size * scale_factor);
    cairo_surface_set_device_scale (surface, scale_factor, scale_factor);

    cr = cairo_create (surface);
    cairo_scale (cr, 1.0 / scale_factor, 1.0 / scale_factor);

    if (is_rgb)
    {
        colors[0][0] = 1.0; // red
        colors[1][1] = 1.0; // green
        colors[2][2] = 1.0; // blue
    }
    else
    {
        colors[0][2] = 1.0; // blue
        colors[1][1] = 1.0; // green
        colors[2][0] = 1.0; // red
    }

    color_width = (size * scale_factor) / 3;

    for (gsize i = 0; i < G_N_ELEMENTS (colors); ++i)
    {
        cairo_save (cr);
        cairo_set_source_rgb (cr, colors[i][0], colors[i][1], colors[i][2]);
        cairo_rectangle (cr,
                         is_vertical ? 0 : color_width * i,
                         is_vertical ? color_width * i : 0,
                         is_vertical ? size * scale_factor : color_width,
                         is_vertical ? color_width : size * scale_factor);
        cairo_fill (cr);
        cairo_restore (cr);
    }

    cairo_destroy (cr);

    return surface;
}

static void
appearance_settings_dialog_configure_widgets (GtkBuilder *builder)
{
    GObject *object;
    GtkListStore *list_store;
    GtkCellRenderer *renderer;
    GtkTreeSelection *selection;
    GtkTreeViewColumn *column;
    icon_theme_preview_data *itpd;
    preview_data *pd;
    gchar *path;

    /* Icon themes list */
    object = gtk_builder_get_object (builder, "install_icon_theme");
    g_object_set (object, "name", "icon", NULL);
    g_signal_connect (G_OBJECT (object), "clicked", G_CALLBACK (appearance_settings_install_theme_cb), builder);

    object = gtk_builder_get_object (builder, "icon_theme_treeview");
    list_store = gtk_list_store_new (N_THEME_COLUMNS, CAIRO_GOBJECT_TYPE_SURFACE, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);
    gtk_tree_sortable_set_sort_column_id (GTK_TREE_SORTABLE (list_store), COLUMN_THEME_DISPLAY_NAME, GTK_SORT_ASCENDING);
    gtk_tree_view_set_model (GTK_TREE_VIEW (object), GTK_TREE_MODEL (list_store));
    gtk_tree_view_set_tooltip_column (GTK_TREE_VIEW (object), COLUMN_THEME_COMMENT);

    /* Single-column layout */
    column = gtk_tree_view_column_new ();

    /* Icon Previews */
    renderer = gtk_cell_renderer_pixbuf_new ();
    gtk_tree_view_column_pack_start (column, renderer, FALSE);
    gtk_tree_view_column_set_attributes (column, renderer, "surface", COLUMN_THEME_PREVIEW, NULL);
    gtk_tree_view_append_column (GTK_TREE_VIEW (object), column);

    /* Theme Name and Description */
    renderer = gtk_cell_renderer_text_new ();
    gtk_tree_view_column_pack_start (column, renderer, TRUE);
    gtk_tree_view_column_set_attributes (column, renderer, "markup", COLUMN_THEME_DISPLAY_NAME, NULL);
    g_object_set (G_OBJECT (renderer), "ellipsize", PANGO_ELLIPSIZE_END, NULL);

    /* Warning Icon */
    renderer = gtk_cell_renderer_pixbuf_new ();
    gtk_tree_view_column_pack_start (column, renderer, FALSE);
    gtk_tree_view_column_set_attributes (column, renderer, "visible", COLUMN_THEME_WARNING, NULL);
    g_object_set (G_OBJECT (renderer), "icon-name", "dialog-warning", NULL);

    itpd = icon_theme_preview_data_new (GTK_LIST_STORE (list_store), GTK_TREE_VIEW (object));
    if (itpd)
        g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                         appearance_settings_load_icon_themes,
                         itpd,
                         (GDestroyNotify) icon_theme_preview_data_unref);

    g_object_unref (G_OBJECT (list_store));

    selection = gtk_tree_view_get_selection (GTK_TREE_VIEW (object));
    gtk_tree_selection_set_mode (selection, GTK_SELECTION_SINGLE);
    gtk_tree_view_set_activate_on_single_click (GTK_TREE_VIEW (object), TRUE);
    g_signal_connect_swapped (G_OBJECT (object), "row-activated", G_CALLBACK (cb_icon_theme_selection_changed), selection);

    gtk_drag_dest_set (GTK_WIDGET (object), GTK_DEST_DEFAULT_ALL,
                       theme_drop_targets, G_N_ELEMENTS (theme_drop_targets),
                       GDK_ACTION_COPY);
    g_signal_connect (G_OBJECT (object), "drag-data-received", G_CALLBACK (cb_theme_uri_dropped), builder);

    /* Gtk (UI) themes */
    object = gtk_builder_get_object (builder, "gtk_theme_treeview");

    list_store = gtk_list_store_new (N_THEME_COLUMNS, GDK_TYPE_PIXBUF, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);
    gtk_tree_sortable_set_sort_column_id (GTK_TREE_SORTABLE (list_store), COLUMN_THEME_DISPLAY_NAME, GTK_SORT_ASCENDING);
    gtk_tree_view_set_model (GTK_TREE_VIEW (object), GTK_TREE_MODEL (list_store));
    gtk_tree_view_set_tooltip_column (GTK_TREE_VIEW (object), COLUMN_THEME_COMMENT);

    /* Single-column layout */
    column = gtk_tree_view_column_new ();

    /* Icon Previews */
    renderer = gtk_cell_renderer_pixbuf_new ();
    gtk_tree_view_column_pack_start (column, renderer, FALSE);
    gtk_tree_view_column_set_attributes (column, renderer, "pixbuf", COLUMN_THEME_PREVIEW, NULL);
    gtk_tree_view_append_column (GTK_TREE_VIEW (object), column);

    /* Theme Name and Description */
    renderer = gtk_cell_renderer_text_new ();
    gtk_tree_view_column_pack_start (column, renderer, TRUE);
    gtk_tree_view_column_set_attributes (column, renderer, "markup", COLUMN_THEME_DISPLAY_NAME, NULL);
    g_object_set (G_OBJECT (renderer), "ellipsize", PANGO_ELLIPSIZE_END, NULL);

    pd = preview_data_new (list_store, GTK_TREE_VIEW (object));
    if (pd)
        g_idle_add_full (G_PRIORITY_HIGH_IDLE,
                         appearance_settings_load_ui_themes,
                         pd,
                         (GDestroyNotify) preview_data_free);

    g_object_unref (G_OBJECT (list_store));

    selection = gtk_tree_view_get_selection (GTK_TREE_VIEW (object));
    gtk_tree_selection_set_mode (selection, GTK_SELECTION_SINGLE);
    gtk_tree_view_set_activate_on_single_click (GTK_TREE_VIEW (object), TRUE);
    g_signal_connect_swapped (G_OBJECT (object), "row-activated", G_CALLBACK (cb_ui_theme_selection_changed), selection);

    gtk_drag_dest_set (GTK_WIDGET (object), GTK_DEST_DEFAULT_ALL,
                       theme_drop_targets, G_N_ELEMENTS (theme_drop_targets),
                       GDK_ACTION_COPY);
    g_signal_connect (G_OBJECT (object), "drag-data-received", G_CALLBACK (cb_theme_uri_dropped), builder);
    object = gtk_builder_get_object (builder, "install_gtk_theme");
    g_object_set (object, "name", "Gtk", NULL);
    g_signal_connect (G_OBJECT (object), "clicked", G_CALLBACK (appearance_settings_install_theme_cb), builder);
    object = gtk_builder_get_object (builder, "gtk_theme_info");
    g_signal_connect (object, "clicked", G_CALLBACK (cb_gtk_theme_info_clicked), NULL);

    /* Switch for xfwm4 theme matching, gets hidden if xfwm4 is not installed */
    path = g_find_program_in_path ("xfwm4");
    if (path != NULL)
    {
        object = gtk_builder_get_object (builder, "xfwm4_sync_switch");
        xfconf_g_property_bind (xsettings_channel, "/Xfce/SyncThemes", G_TYPE_BOOLEAN, G_OBJECT (object), "active");
        g_signal_connect (G_OBJECT (object), "notify::active", G_CALLBACK (cb_xfwm4_sync_switch_toggled), selection);

        object = gtk_builder_get_object (builder, "xfwm4_sync_label");
        g_signal_connect (G_OBJECT (object), "activate-link", G_CALLBACK (cb_xfwm4_sync_label_link_activated), NULL);
    }
    else
    {
        object = gtk_builder_get_object (builder, "xfwm4_sync");
        gtk_widget_hide (GTK_WIDGET (object));
    }
    g_free (path);

    /* Enable buttons in native GTK dialog headers */
    object = gtk_builder_get_object (builder, "gtk_dialog_button_header_check_button");
    xfconf_g_property_bind (xsettings_channel, "/Gtk/DialogsUseHeader", G_TYPE_BOOLEAN,
                            G_OBJECT (object), "active");

    /* Enable editable menu accelerators */
    object = gtk_builder_get_object (builder, "gtk_caneditaccels_check_button");
    xfconf_g_property_bind (xsettings_channel, "/Gtk/CanChangeAccels", G_TYPE_BOOLEAN,
                            G_OBJECT (object), "active");

    /* Show menu images */
    object = gtk_builder_get_object (builder, "gtk_menu_images_check_button");
    xfconf_g_property_bind (xsettings_channel, "/Gtk/MenuImages", G_TYPE_BOOLEAN,
                            G_OBJECT (object), "active");

    /* Show button images */
    object = gtk_builder_get_object (builder, "gtk_button_images_check_button");
    xfconf_g_property_bind (xsettings_channel, "/Gtk/ButtonImages", G_TYPE_BOOLEAN,
                            G_OBJECT (object), "active");

    /* Font name */
    object = gtk_builder_get_object (builder, "gtk_fontname_button");
    xfconf_g_property_bind (xsettings_channel, "/Gtk/FontName", G_TYPE_STRING,
                            G_OBJECT (object), "font-name");

    /* Monospace font name */
    object = gtk_builder_get_object (builder, "gtk_monospace_fontname_button");
    xfconf_g_property_bind (xsettings_channel, "/Gtk/MonospaceFontName", G_TYPE_STRING,
                            G_OBJECT (object), "font-name");

    cairo_surface_t *surface;
    gint menu_icon_size;
    gint scale_factor = gtk_widget_get_scale_factor (GTK_WIDGET (gtk_builder_get_object (builder, "icon_theme_treeview")));

    /* Hinting style */
    object = gtk_builder_get_object (builder, "xft_hinting_style_combo_box");
    appearance_settings_dialog_channel_property_changed (xsettings_channel, "/Xft/HintStyle", NULL, builder);
    g_signal_connect (G_OBJECT (object), "changed", G_CALLBACK (cb_hinting_style_combo_changed), NULL);

    /* Hinting */
    object = gtk_builder_get_object (builder, "xft_antialias_check_button");
    appearance_settings_dialog_channel_property_changed (xsettings_channel, "/Xft/Antialias", NULL, builder);
    g_signal_connect (G_OBJECT (object), "toggled", G_CALLBACK (cb_antialias_check_button_toggled), NULL);

    /* Subpixel (rgba) hinting Combo */
    object = gtk_builder_get_object (builder, "xft_rgba_store");

    gtk_icon_size_lookup (GTK_ICON_SIZE_MENU, &menu_icon_size, &menu_icon_size);

    surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, menu_icon_size * scale_factor, menu_icon_size * scale_factor);
    cairo_surface_set_device_scale (surface, scale_factor, scale_factor);
    gtk_list_store_insert_with_values (GTK_LIST_STORE (object), NULL, 0, 0, surface, 1, _("None"), -1);
    cairo_surface_destroy (surface);

    surface = appearance_settings_draw_subpixel_icon (TRUE, FALSE, menu_icon_size, scale_factor);
    gtk_list_store_insert_with_values (GTK_LIST_STORE (object), NULL, 1, 0, surface, 1, _("RGB"), -1);
    cairo_surface_destroy (surface);

    surface = appearance_settings_draw_subpixel_icon (FALSE, FALSE, menu_icon_size, scale_factor);
    gtk_list_store_insert_with_values (GTK_LIST_STORE (object), NULL, 2, 0, surface, 1, _("BGR"), -1);
    cairo_surface_destroy (surface);

    surface = appearance_settings_draw_subpixel_icon (TRUE, TRUE, menu_icon_size, scale_factor);
    gtk_list_store_insert_with_values (GTK_LIST_STORE (object), NULL, 3, 0, surface, 1, _("Vertical RGB"), -1);
    cairo_surface_destroy (surface);

    surface = appearance_settings_draw_subpixel_icon (FALSE, TRUE, menu_icon_size, scale_factor);
    gtk_list_store_insert_with_values (GTK_LIST_STORE (object), NULL, 4, 0, surface, 1, _("Vertical BGR"), -1);
    cairo_surface_destroy (surface);

    object = gtk_builder_get_object (builder, "xft_rgba_combo_box");
    appearance_settings_dialog_channel_property_changed (xsettings_channel, "/Xft/RGBA", NULL, builder);
    g_signal_connect (G_OBJECT (object), "changed", G_CALLBACK (cb_rgba_style_combo_changed), NULL);

#ifdef ENABLE_X11
    if (GDK_IS_X11_DISPLAY (gdk_display_get_default ()))
    {
        GObject *object2;

        /* DPI */
        object = gtk_builder_get_object (builder, "xft_custom_dpi_check_button");
        object2 = gtk_builder_get_object (builder, "xft_custom_dpi_spin_button");
        appearance_settings_dialog_channel_property_changed (xsettings_channel, "/Xft/DPI", NULL, builder);
        gtk_widget_set_sensitive (GTK_WIDGET (object2), gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (object)));
        g_signal_connect (G_OBJECT (object), "toggled", G_CALLBACK (cb_custom_dpi_check_button_toggled), object2);
        g_signal_connect (G_OBJECT (object2), "value-changed", G_CALLBACK (cb_custom_dpi_spin_button_changed), object);

        /* Window scaling factor */
        object = gtk_builder_get_object (builder, "gdk_window_scaling_factor_combo_box");
        appearance_settings_dialog_channel_property_changed (xsettings_channel, "/Gdk/WindowScalingFactor", NULL, builder);
        g_signal_connect (G_OBJECT (object), "changed", G_CALLBACK (cb_window_scaling_factor_combo_changed), NULL);
    }
    else
#endif
    {
        gtk_widget_hide (GTK_WIDGET (gtk_builder_get_object (builder, "frame5")));
        gtk_widget_hide (GTK_WIDGET (gtk_builder_get_object (builder, "frame6")));
    }

#ifdef ENABLE_SOUND_SETTINGS
    /* Ensure canberra-gtk-module is in /Gtk/Modules (Xfconf Robust Check) */
    gchar *modules = xfconf_channel_get_string (xsettings_channel, "/Gtk/Modules", "");
    gchar **module_array = g_strsplit (modules, ":", -1);

    /* Check if the module is already in the list */
    if (!g_strv_contains ((const gchar *const *) module_array, "canberra-gtk-module"))
    {
        gchar *new_modules = xfce_str_is_empty (modules) ? g_strdup ("canberra-gtk-module")
                                                         : g_strdup_printf ("%s:canberra-gtk-module", modules);
        xfconf_channel_set_string (xsettings_channel, "/Gtk/Modules", new_modules);
        g_free (new_modules);
    }

    g_strfreev (module_array);
    g_free (modules);

    /* Sounds */
    object = gtk_builder_get_object (builder, "event_sounds_frame");
    gtk_widget_show (GTK_WIDGET (object));

    GObject *enable_sounds = gtk_builder_get_object (builder, "enable_event_sounds_check_button");
    GObject *feedback_sounds = gtk_builder_get_object (builder, "enable_input_feedback_sounds_button");
    GObject *sound_combo = gtk_builder_get_object (builder, "xfce_sound_theme_combo_box");
    GObject *label_sound_theme = gtk_builder_get_object (builder, "label_sound_theme");

    xfconf_g_property_bind (xsettings_channel, "/Net/SoundThemeName", G_TYPE_STRING, sound_combo, "active-id");
    appearance_settings_load_sound_themes (GTK_COMBO_BOX_TEXT (sound_combo), GTK_LABEL (label_sound_theme));
    g_signal_connect (sound_combo, "changed", G_CALLBACK (cb_sound_theme_combo_changed), NULL);

    xfconf_g_property_bind (xsettings_channel, "/Net/EnableEventSounds", G_TYPE_BOOLEAN,
                            enable_sounds, "active");
    xfconf_g_property_bind (xsettings_channel, "/Net/EnableInputFeedbackSounds", G_TYPE_BOOLEAN,
                            feedback_sounds, "active");
    g_object_bind_property (enable_sounds, "active",
                            feedback_sounds, "sensitive",
                            G_BINDING_DEFAULT | G_BINDING_SYNC_CREATE);
    g_object_bind_property (enable_sounds, "active",
                            sound_combo, "sensitive",
                            G_BINDING_DEFAULT | G_BINDING_SYNC_CREATE);
#endif
}

/* the value of setting @column of the rule at @index, never NULL */
static gchar *
schedule_get_value (gint index,
                    gint column)
{
    GValue value = G_VALUE_INIT;
    gchar *str;

    xfce_item_list_model_get_item_value (XFCE_ITEM_LIST_MODEL (schedule.store), index, SCHEDULE_COLUMN (column), &value);
    str = g_value_dup_string (&value);
    g_value_unset (&value);

    return str != NULL ? str : g_strdup ("");
}

/* the settings of the rule at @index, N_THEME_SCHEDULE_FIELDS strings */
static gchar **
schedule_get_rule (gint index)
{
    gchar **rule = g_new0 (gchar *, N_THEME_SCHEDULE_FIELDS + 1);

    for (guint c = 0; c < N_THEME_SCHEDULE_FIELDS; c++)
        rule[c] = schedule_get_value (index, c);

    return rule;
}

/* whether @rule changes anything at all */
static gboolean
schedule_rule_is_empty (gchar **rule)
{
    return xfce_str_is_empty (rule[THEME_SCHEDULE_THEME])
           && xfce_str_is_empty (rule[THEME_SCHEDULE_COLOR_SCHEME])
           && xfce_str_is_empty (rule[THEME_SCHEDULE_ICON_THEME])
           && xfce_str_is_empty (rule[THEME_SCHEDULE_CURSOR_THEME])
           && xfce_str_is_empty (rule[THEME_SCHEDULE_BRIGHTNESS])
           && xfce_str_is_empty (rule[THEME_SCHEDULE_COMMAND]);
}

/* a short summary of what @rule does, most important first, for the list and
 * the status line; NULL if the rule does nothing */
static gchar *
schedule_describe_rule (gchar **rule)
{
    GPtrArray *parts;
    const gchar *theme = rule[THEME_SCHEDULE_THEME];
    const gchar *color_scheme = rule[THEME_SCHEDULE_COLOR_SCHEME];
    gchar *text;

    if (schedule_rule_is_empty (rule))
        return NULL;

    parts = g_ptr_array_new_with_free_func (g_free);

    if (!xfce_str_is_empty (theme))
        g_ptr_array_add (parts, g_strdup (theme));

    /* the color scheme usually goes with the theme, so it is only shown if it does not */
    if (!xfce_str_is_empty (color_scheme)
        && (xfce_str_is_empty (theme)
            || theme_utils_theme_is_dark (theme) != (g_strcmp0 (color_scheme, "prefer-dark") == 0)))
    {
        if (g_strcmp0 (color_scheme, "prefer-dark") == 0)
            /* TRANSLATORS: keep this lowercase, it is part of a list */
            g_ptr_array_add (parts, g_strdup (_("dark color scheme")));
        else if (g_strcmp0 (color_scheme, "prefer-light") == 0)
            /* TRANSLATORS: keep this lowercase, it is part of a list */
            g_ptr_array_add (parts, g_strdup (_("light color scheme")));
        else
            /* TRANSLATORS: keep this lowercase, it is part of a list */
            g_ptr_array_add (parts, g_strdup (_("default color scheme")));
    }

    if (!xfce_str_is_empty (rule[THEME_SCHEDULE_ICON_THEME]))
        /* TRANSLATORS: keep this lowercase, it is part of a list */
        g_ptr_array_add (parts, g_strdup_printf (_("icons: %s"), rule[THEME_SCHEDULE_ICON_THEME]));

    if (!xfce_str_is_empty (rule[THEME_SCHEDULE_CURSOR_THEME]))
        /* TRANSLATORS: keep this lowercase, it is part of a list */
        g_ptr_array_add (parts, g_strdup_printf (_("cursor: %s"), rule[THEME_SCHEDULE_CURSOR_THEME]));

    if (theme_utils_parse_schedule_brightness (rule[THEME_SCHEDULE_BRIGHTNESS]) >= 0)
        /* TRANSLATORS: keep this lowercase, it is part of a list */
        g_ptr_array_add (parts, g_strdup_printf (_("brightness: %d%%"), theme_utils_parse_schedule_brightness (rule[THEME_SCHEDULE_BRIGHTNESS])));

    if (!xfce_str_is_empty (rule[THEME_SCHEDULE_COMMAND]))
        /* TRANSLATORS: keep this lowercase, it is part of a list */
        g_ptr_array_add (parts, g_strdup (_("command")));

    g_ptr_array_add (parts, NULL);
    text = g_strjoinv (", ", (gchar **) parts->pdata);
    g_ptr_array_unref (parts);

    return text;
}

/* all settings of @rule, one per line, for its tooltip; NULL if the rule does nothing */
static gchar *
schedule_rule_tooltip (gchar **rule)
{
    GPtrArray *lines;
    const gchar *color_scheme = rule[THEME_SCHEDULE_COLOR_SCHEME];
    gchar *text;

    if (schedule_rule_is_empty (rule))
        return NULL;

    lines = g_ptr_array_new_with_free_func (g_free);

    if (!xfce_str_is_empty (rule[THEME_SCHEDULE_THEME]))
    {
        g_ptr_array_add (lines, g_strdup_printf (_("Theme: %s"), rule[THEME_SCHEDULE_THEME]));
        if (g_strcmp0 (rule[THEME_SCHEDULE_XFWM4], "true") == 0)
            g_ptr_array_add (lines, g_strdup (_("Window manager theme: matching")));
    }

    if (!xfce_str_is_empty (color_scheme))
        g_ptr_array_add (lines, g_strdup_printf (_("Color scheme: %s"),
                                                 g_strcmp0 (color_scheme, "prefer-dark") == 0    ? _("Dark")
                                                 : g_strcmp0 (color_scheme, "prefer-light") == 0 ? _("Light")
                                                                                                 : _("Default")));

    if (!xfce_str_is_empty (rule[THEME_SCHEDULE_ICON_THEME]))
        g_ptr_array_add (lines, g_strdup_printf (_("Icon theme: %s"), rule[THEME_SCHEDULE_ICON_THEME]));

    if (!xfce_str_is_empty (rule[THEME_SCHEDULE_CURSOR_THEME]))
        g_ptr_array_add (lines, g_strdup_printf (_("Mouse cursor theme: %s"), rule[THEME_SCHEDULE_CURSOR_THEME]));

    if (theme_utils_parse_schedule_brightness (rule[THEME_SCHEDULE_BRIGHTNESS]) >= 0)
        g_ptr_array_add (lines, g_strdup_printf (_("Screen brightness: %d%%"), theme_utils_parse_schedule_brightness (rule[THEME_SCHEDULE_BRIGHTNESS])));

    if (!xfce_str_is_empty (rule[THEME_SCHEDULE_COMMAND]))
        g_ptr_array_add (lines, g_strdup_printf (_("Command: %s"), rule[THEME_SCHEDULE_COMMAND]));

    g_ptr_array_add (lines, NULL);
    text = g_strjoinv ("\n", (gchar **) lines->pdata);
    g_ptr_array_unref (lines);

    return text;
}

/* e.g. "21:00" or "Sunset" */
static const gchar *
schedule_format_time (const gchar *time_str)
{
    if (g_strcmp0 (time_str, "sunrise") == 0)
        return _("Sunrise");
    if (g_strcmp0 (time_str, "sunset") == 0)
        return _("Sunset");
    return time_str;
}

/* the settings of the rule at @index and how it is shown */
static void
schedule_set_rule (gint index,
                   gchar **rule)
{
    gchar *summary, *tooltip, *markup;

    for (guint c = 0; c < N_THEME_SCHEDULE_FIELDS; c++)
        xfce_item_list_store_set (schedule.store, index, SCHEDULE_COLUMN (c), rule[c] != NULL ? rule[c] : "", -1);

    /* like the lists of the Style and Icons tabs: time in bold, what the rule does below,
     * and everything in the tooltip */
    summary = schedule_describe_rule (rule);
    tooltip = schedule_rule_tooltip (rule);
    markup = g_markup_printf_escaped ("<b>%s</b>\n%s", schedule_format_time (rule[THEME_SCHEDULE_TIME]), summary != NULL ? summary : _("No change"));
    xfce_item_list_store_set (schedule.store, index,
                              XFCE_ITEM_LIST_MODEL_COLUMN_NAME, markup,
                              XFCE_ITEM_LIST_MODEL_COLUMN_TOOLTIP, tooltip,
                              XFCE_ITEM_LIST_MODEL_COLUMN_EDITABLE, TRUE,
                              -1);

    g_free (markup);
    g_free (tooltip);
    g_free (summary);
}

/* adds @rule to the list, which is sorted by time; returns its index */
static gint
schedule_insert_rule (gchar **rule)
{
    gint n_items = xfce_item_list_model_get_n_items (XFCE_ITEM_LIST_MODEL (schedule.store));
    gint minutes_since_midnight = sun_times_get_rule_time (rule[THEME_SCHEDULE_TIME], xsettings_channel);
    gint index;

    /* Place the new rule into the correct time spot: before the first rule
     * that is later in the day. Rules without a time today, e.g. at sunset
     * on a polar day, go last. */
    if (minutes_since_midnight < 0)
    {
        xfce_item_list_store_insert (schedule.store, n_items);
        schedule_set_rule (n_items, rule);
        return n_items;
    }

    for (index = 0; index < n_items; index++)
    {
        gchar *time_str = schedule_get_value (index, THEME_SCHEDULE_TIME);
        gint index_minutes_since_midnight = sun_times_get_rule_time (time_str, xsettings_channel);
        gboolean later = index_minutes_since_midnight > minutes_since_midnight || index_minutes_since_midnight < 0;

        g_free (time_str);
        if (later)
            break;
    }

    xfce_item_list_store_insert (schedule.store, index);
    schedule_set_rule (index, rule);

    return index;
}

static void
schedule_update_status_label (void)
{
    gint n_items;
    GDateTime *now;
    gint now_minutes_since_midnight;
    gint next_minutes_since_midnight = -1, first_minutes_since_midnight = -1;
    gchar *next_rule = NULL, *first_rule = NULL;
    gchar *text;

    /* not built yet */
    if (schedule.status_label == NULL)
        return;

    if (!xfconf_channel_get_bool (xsettings_channel, THEME_SCHEDULE_ENABLED_PROP, FALSE))
    {
        gtk_label_set_text (GTK_LABEL (schedule.status_label), "");
        return;
    }

    now = g_date_time_new_now_local ();
    now_minutes_since_midnight = g_date_time_get_hour (now) * 60 + g_date_time_get_minute (now);
    g_date_time_unref (now);

    /* next rule after now, or the first rule of tomorrow */
    n_items = xfce_item_list_model_get_n_items (XFCE_ITEM_LIST_MODEL (schedule.store));
    for (gint i = 0; i < n_items; i++)
    {
        gchar **rule = schedule_get_rule (i);
        gint minutes_since_midnight = sun_times_get_rule_time (rule[THEME_SCHEDULE_TIME], xsettings_channel);
        gchar *description = schedule_describe_rule (rule);

        if (minutes_since_midnight >= 0 && description != NULL)
        {
            if (minutes_since_midnight > now_minutes_since_midnight
                && (next_minutes_since_midnight < 0 || minutes_since_midnight < next_minutes_since_midnight))
            {
                next_minutes_since_midnight = minutes_since_midnight;
                g_set_str (&next_rule, description);
            }
            if (first_minutes_since_midnight < 0 || minutes_since_midnight < first_minutes_since_midnight)
            {
                first_minutes_since_midnight = minutes_since_midnight;
                g_set_str (&first_rule, description);
            }
        }

        g_free (description);
        g_strfreev (rule);
    }

    if (next_minutes_since_midnight < 0)
    {
        next_minutes_since_midnight = first_minutes_since_midnight;
        next_rule = g_steal_pointer (&first_rule);
    }

    if (next_minutes_since_midnight < 0)
        text = g_strdup (_("Add a rule to switch the style at a given time."));
    else
        text = g_strdup_printf (_("Next switch at %02d:%02d: %s"), next_minutes_since_midnight / 60, next_minutes_since_midnight % 60, next_rule);

    gtk_label_set_text (GTK_LABEL (schedule.status_label), text);

    g_free (text);
    g_free (next_rule);
    g_free (first_rule);
}

static gboolean
schedule_status_timeout (gpointer user_data)
{
    schedule_update_status_label ();
    return G_SOURCE_CONTINUE;
}

static void
schedule_save (void)
{
    gint n_items = xfce_item_list_model_get_n_items (XFCE_ITEM_LIST_MODEL (schedule.store));
    GPtrArray *values[N_THEME_SCHEDULE_FIELDS];

    for (guint c = 0; c < N_THEME_SCHEDULE_FIELDS; c++)
    {
        values[c] = g_ptr_array_new_with_free_func (g_free);
        for (gint i = 0; i < n_items; i++)
            g_ptr_array_add (values[c], schedule_get_value (i, c));
    }

    for (guint c = 0; c < N_THEME_SCHEDULE_FIELDS; c++)
    {
        if (values[c]->len == 0)
            xfconf_channel_reset_property (xsettings_channel, theme_schedule_properties[c], FALSE);
        else
        {
            g_ptr_array_add (values[c], NULL);
            xfconf_channel_set_string_list (xsettings_channel, theme_schedule_properties[c], (const gchar *const *) values[c]->pdata);
        }
        g_ptr_array_unref (values[c]);
    }

    schedule_update_status_label ();
}

static void
schedule_load (void)
{
    gchar **values[N_THEME_SCHEDULE_FIELDS];
    guint n_values[N_THEME_SCHEDULE_FIELDS];

    for (guint c = 0; c < N_THEME_SCHEDULE_FIELDS; c++)
    {
        values[c] = xfconf_channel_get_string_list (xsettings_channel, theme_schedule_properties[c]);
        n_values[c] = values[c] != NULL ? g_strv_length (values[c]) : 0;
    }

    for (guint i = 0; i < n_values[THEME_SCHEDULE_TIME]; i++)
    {
        gchar *rule[N_THEME_SCHEDULE_FIELDS + 1] = { NULL };

        for (guint c = 0; c < N_THEME_SCHEDULE_FIELDS; c++)
            rule[c] = i < n_values[c] ? values[c][i] : "";

        /* rules saved before color schemes were configurable follow the theme name */
        if (i >= n_values[THEME_SCHEDULE_COLOR_SCHEME]
            && !xfce_str_is_empty (rule[THEME_SCHEDULE_THEME]))
            rule[THEME_SCHEDULE_COLOR_SCHEME] = theme_utils_theme_is_dark (rule[THEME_SCHEDULE_THEME]) ? "prefer-dark" : "default";

        schedule_insert_rule (rule);
    }

    for (guint c = 0; c < N_THEME_SCHEDULE_FIELDS; c++)
        g_strfreev (values[c]);
}

/* sorts the rules again, as sunrise and sunset move with the location */
static void
schedule_reload (void)
{
    xfce_item_list_store_clear (schedule.store);
    schedule_load ();
    schedule_update_status_label ();
}

/* whether a rule other than the one at @except_index (may be -1) is at
 * @new_time_str; times of the day are compared as times, so "9:00" is
 * "09:00"; "sunrise" and "sunset" are compared as strings */
static gboolean
schedule_time_taken (const gchar *new_time_str,
                     gint except_index)
{
    gint n_items = xfce_item_list_model_get_n_items (XFCE_ITEM_LIST_MODEL (schedule.store));
    gint new_minutes_since_midnight = theme_utils_parse_schedule_time (new_time_str);
    gboolean taken = FALSE;

    for (gint i = 0; i < n_items && !taken; i++)
    {
        gchar *time_str = schedule_get_value (i, THEME_SCHEDULE_TIME);

        if (i == except_index)
            taken = FALSE;
        else if (new_minutes_since_midnight < 0)
            taken = g_strcmp0 (time_str, new_time_str) == 0;
        else
            taken = theme_utils_parse_schedule_time (time_str) == new_minutes_since_midnight;
        g_free (time_str);
    }

    return taken;
}

/* two digits also for the hours, like in the list */
static gboolean
cb_schedule_time_spin_output (GtkSpinButton *spin)
{
    gchar *text = g_strdup_printf ("%02d", gtk_spin_button_get_value_as_int (spin));

    gtk_entry_set_text (GTK_ENTRY (spin), text);
    g_free (text);

    return TRUE;
}

static GtkWidget *
schedule_time_spin_new (gint max)
{
    GtkWidget *spin = gtk_spin_button_new_with_range (0, max, 1);

    gtk_spin_button_set_wrap (GTK_SPIN_BUTTON (spin), TRUE);
    gtk_spin_button_set_numeric (GTK_SPIN_BUTTON (spin), TRUE);
    gtk_spin_button_set_increments (GTK_SPIN_BUTTON (spin), 1, max == 59 ? 10 : 6);
    gtk_entry_set_width_chars (GTK_ENTRY (spin), 2);
    gtk_entry_set_activates_default (GTK_ENTRY (spin), TRUE);
    g_signal_connect (spin, "output", G_CALLBACK (cb_schedule_time_spin_output), NULL);

    return spin;
}

/* selects @id in @combo, adding it if it is not listed (e.g. uninstalled) */
static void
schedule_combo_set_active_id (GtkComboBoxText *combo,
                              const gchar *id)
{
    if (!gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), id))
    {
        gtk_combo_box_text_append (combo, id, id);
        gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), id);
    }
}

/* a text combo that pops up a list below itself; in the default menu
 * mode GTK 3 places the active item over the combo, which leaves a big
 * empty space above long lists like the installed themes */
static GtkWidget *
schedule_combo_new (void)
{
    GtkWidget *combo = gtk_combo_box_text_new ();
    GtkCssProvider *provider = gtk_css_provider_new ();

    gtk_css_provider_load_from_data (provider, "combobox { -GtkComboBox-appears-as-list: 1; }", -1, NULL);
    gtk_style_context_add_provider (gtk_widget_get_style_context (combo), GTK_STYLE_PROVIDER (provider),
                                    GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref (provider);
    gtk_widget_set_hexpand (combo, TRUE);

    return combo;
}

/* appends the themes of @themes, the list of the Style or Icons tab, to @combo */
static void
schedule_combo_append_themes (GtkComboBoxText *combo,
                              GtkTreeModel *themes)
{
    GtkTreeIter iter;

    if (themes == NULL || !gtk_tree_model_get_iter_first (themes, &iter))
        return;

    do
    {
        gchar *name;

        gtk_tree_model_get (themes, &iter, COLUMN_THEME_NAME, &name, -1);
        if (name != NULL)
            gtk_combo_box_text_append (combo, name, name);
        g_free (name);
    } while (gtk_tree_model_iter_next (themes, &iter));
}

/* a label in the first column of the rule dialog */
static GtkWidget *
schedule_grid_label (GtkGrid *grid,
                     gint row,
                     const gchar *text,
                     GtkWidget *widget,
                     const gchar *tooltip)
{
    GtkWidget *label = gtk_label_new_with_mnemonic (text);

    gtk_label_set_xalign (GTK_LABEL (label), 0.0);
    gtk_label_set_mnemonic_widget (GTK_LABEL (label), widget);
    gtk_widget_set_tooltip_text (label, tooltip);
    gtk_widget_set_tooltip_text (widget, tooltip);
    gtk_grid_attach (grid, label, 0, row, 1, 1);
    gtk_grid_attach (grid, widget, 1, row, 1, 1);

    return label;
}

/* a check button that enables a widget next to it */
static GtkWidget *
schedule_grid_check (GtkGrid *grid,
                     gint row,
                     const gchar *text,
                     GtkWidget *widget,
                     gboolean active,
                     const gchar *tooltip)
{
    GtkWidget *check = gtk_check_button_new_with_mnemonic (text);

    gtk_widget_set_tooltip_text (check, tooltip);
    gtk_widget_set_tooltip_text (widget, tooltip);
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (check), active);
    g_object_bind_property (check, "active", widget, "sensitive", G_BINDING_SYNC_CREATE);
    gtk_grid_attach (grid, check, 0, row, 1, 1);
    gtk_grid_attach (grid, widget, 1, row, 1, 1);

    return check;
}

/* a style comes with the matching color scheme */
static void
cb_schedule_dialog_theme_changed (GtkComboBox *theme_combo,
                                  GtkComboBox *color_scheme_combo)
{
    const gchar *theme = gtk_combo_box_get_active_id (theme_combo);

    if (!xfce_str_is_empty (theme) && theme_utils_theme_is_dark (theme))
        gtk_combo_box_set_active_id (color_scheme_combo, "prefer-dark");
    else if (!xfce_str_is_empty (theme))
        gtk_combo_box_set_active_id (color_scheme_combo, "prefer-light");
}

/* when the theme of a rule changes, the icon theme follows it: the dark
 * variant of a light icon theme ("-dark" or "-Dark" appended) for a dark
 * theme, the light variant of a dark one ("-dark" removed) for a light
 * theme, if installed; the check button stays as it is */
static void
cb_schedule_dialog_theme_changed_icons (GtkComboBox *theme_combo,
                                        GtkComboBox *icon_combo)
{
    const gchar *theme = gtk_combo_box_get_active_id (theme_combo);
    const gchar *icon_theme = gtk_combo_box_get_active_id (icon_combo);
    gboolean theme_is_dark, icon_theme_is_dark;

    if (xfce_str_is_empty (theme) || xfce_str_is_empty (icon_theme))
        return;

    theme_is_dark = theme_utils_theme_is_dark (theme);
    icon_theme_is_dark = theme_utils_theme_is_dark (icon_theme);

    if (theme_is_dark && !icon_theme_is_dark)
    {
        gchar *dark = g_strconcat (icon_theme, "-dark", NULL);
        gchar *dark_capital = g_strconcat (icon_theme, "-Dark", NULL);

        if (!gtk_combo_box_set_active_id (icon_combo, dark))
            gtk_combo_box_set_active_id (icon_combo, dark_capital);
        g_free (dark);
        g_free (dark_capital);
    }
    else if (!theme_is_dark && icon_theme_is_dark)
    {
        /* "-dark" where theme_utils_theme_is_dark() found it: in the
         * middle ("-dark-") or at the end */
        gchar *strdown = g_ascii_strdown (icon_theme, -1);
        gchar *middle = g_strstr_len (strdown, -1, "-dark-");
        gsize offset = middle != NULL ? (gsize) (middle - strdown) : strlen (strdown) - strlen ("-dark");
        gchar *head = g_strndup (icon_theme, offset);
        gchar *light = g_strconcat (head, icon_theme + offset + strlen ("-dark"), NULL);

        gtk_combo_box_set_active_id (icon_combo, light);
        g_free (strdown);
        g_free (head);
        g_free (light);
    }
}

/* the reply of xfce4-power-manager to GetBrightness: the brightness can be
 * scheduled, and a new setting starts at the current level */
static void
cb_schedule_dialog_brightness (GObject *source,
                               GAsyncResult *result,
                               gpointer user_data)
{
    schedule_brightness_data *brightness = user_data;
    GError *error = NULL;
    GVariant *reply;

    reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    if (reply != NULL)
    {
        gint32 percent;
        g_variant_get (reply, "(i)", &percent);
        g_variant_unref (reply);
        if (!brightness->has_value)
            gtk_spin_button_set_value (GTK_SPIN_BUTTON (brightness->spin), percent);
        gtk_widget_set_sensitive (brightness->check, TRUE);
    }
    else
    {
        if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        {
            gtk_widget_set_tooltip_text (brightness->check, _("The power manager found no screen backlight."));
            gtk_widget_set_tooltip_text (brightness->box, _("The power manager found no screen backlight."));
        }
        g_error_free (error);
    }

    g_free (brightness);
}

/* the widgets of the rule dialog that depend on the kind of time */
typedef struct
{
    GtkWidget *clock_box;
    GtkWidget *location_box;
    GtkWidget *latitude_spin;
    GtkWidget *longitude_spin;
} schedule_time_widgets;

static void
cb_schedule_dialog_time_mode_changed (GtkComboBox *time_mode_combo,
                                      schedule_time_widgets *time_widgets)
{
    gboolean at_clock = g_strcmp0 (gtk_combo_box_get_active_id (time_mode_combo), "clock") == 0;

    gtk_widget_set_visible (time_widgets->clock_box, at_clock);
    gtk_widget_set_visible (time_widgets->location_box, !at_clock);
}

/* the number in a location spin, with a decimal point, a comma or the
 * decimal separator of the locale and any number of digits, as copied from
 * a map; FALSE and 0 if it is empty or not a number */
static gboolean
schedule_location_spin_parse (GtkSpinButton *spin,
                              gdouble *value)
{
    gchar *text = g_strstrip (g_strdelimit (g_strdup (gtk_entry_get_text (GTK_ENTRY (spin))), ",", '.'));
    gchar *end;
    gboolean valid;

    *value = g_strtod (text, &end);
    valid = end != text && *end == '\0' && isfinite (*value);
    if (!valid)
        *value = 0.0;
    g_free (text);

    return valid;
}

static gint
cb_schedule_location_spin_input (GtkSpinButton *spin,
                                 gdouble *value)
{
    return schedule_location_spin_parse (spin, value) ? TRUE : GTK_INPUT_ERROR;
}

/* keeps an empty spin, or one that is not a number, as it is, so that OK
 * asks for the location instead of taking 0 */
static gboolean
cb_schedule_location_spin_output (GtkSpinButton *spin)
{
    gdouble value;

    return gtk_spin_button_get_value (spin) == 0.0 && !schedule_location_spin_parse (spin, &value);
}

/* empty if no location was set yet */
static GtkWidget *
schedule_location_spin_new (GtkWidget *box,
                            gdouble limit,
                            gboolean has_location,
                            gdouble value,
                            const gchar *unit)
{
    GtkWidget *spin = gtk_spin_button_new_with_range (-limit, limit, 1.0);

    gtk_spin_button_set_numeric (GTK_SPIN_BUTTON (spin), FALSE);
    gtk_spin_button_set_digits (GTK_SPIN_BUTTON (spin), SCHEDULE_LOCATION_DIGITS);
    gtk_spin_button_set_value (GTK_SPIN_BUTTON (spin), has_location ? value : 0.0);
    g_signal_connect (spin, "input", G_CALLBACK (cb_schedule_location_spin_input), NULL);
    g_signal_connect (spin, "output", G_CALLBACK (cb_schedule_location_spin_output), NULL);
    if (!has_location)
        gtk_entry_set_text (GTK_ENTRY (spin), "");
    gtk_entry_set_activates_default (GTK_ENTRY (spin), TRUE);
    gtk_box_pack_start (GTK_BOX (box), spin, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (box), gtk_label_new (unit), FALSE, FALSE, 0);

    return spin;
}

/* @value as a location spin shows it */
static gchar *
schedule_location_format (gdouble value)
{
    gchar *text = g_strdup_printf ("%.*f", SCHEDULE_LOCATION_DIGITS, value);

    /* GtkSpinButton shows "-0.0000" as "0.0000" */
    if (text[0] == '-' && g_strtod (text, NULL) == 0.0)
        memmove (text, text + 1, strlen (text));

    return text;
}

/* whether @a and @b are shown the same in a location spin */
static gboolean
schedule_location_shown_same (gdouble a,
                              gdouble b)
{
    gchar *a_str = schedule_location_format (a);
    gchar *b_str = schedule_location_format (b);
    gboolean same = g_strcmp0 (a_str, b_str) == 0;

    g_free (a_str);
    g_free (b_str);

    return same;
}

/* TRUE if the location changed; a location saved with more digits than
 * the spins show stays as it is unless what they show changes */
static gboolean
schedule_save_location (schedule_time_widgets *time_widgets)
{
    gdouble latitude, longitude, old_latitude, old_longitude;

    latitude = gtk_spin_button_get_value (GTK_SPIN_BUTTON (time_widgets->latitude_spin));
    longitude = gtk_spin_button_get_value (GTK_SPIN_BUTTON (time_widgets->longitude_spin));
    if (sun_times_get_location (xsettings_channel, &old_latitude, &old_longitude)
        && schedule_location_shown_same (latitude, old_latitude)
        && schedule_location_shown_same (longitude, old_longitude))
        return FALSE;

    xfconf_channel_set_double (xsettings_channel, THEME_SCHEDULE_LATITUDE_PROP, latitude);
    xfconf_channel_set_double (xsettings_channel, THEME_SCHEDULE_LONGITUDE_PROP, longitude);

    return TRUE;
}

/* the dialog of the rule at @index, or of a new rule if -1 */
static void
schedule_edit_rule (GtkBuilder *builder,
                    gint index,
                    gchar **rule)
{
    GtkWidget *dialog, *grid, *time_box, *label, *error_label;
    GtkWidget *time_mode_combo, *hour_spin, *minute_spin;
    GtkWidget *theme_combo, *color_scheme_combo, *xfwm4_check;
    GtkWidget *icon_check, *icon_combo, *cursor_check, *cursor_combo;
    GtkWidget *brightness_check, *brightness_box, *brightness_spin;
    GtkWidget *command_entry;
    GPtrArray *cursor_themes;
    GDBusConnection *connection;
    GCancellable *cancellable;
    schedule_brightness_data *brightness;
    schedule_time_widgets time_widgets = { NULL };
    gboolean location_changed = FALSE, has_location;
    gdouble latitude = 0.0, longitude = 0.0;
    const gchar *time_mode;
    gchar *current;
    gint minutes_since_midnight, saved_brightness, row = 0;
    gboolean at_sun = sun_times_is_sun_time (rule[THEME_SCHEDULE_TIME]);

    dialog = gtk_dialog_new_with_buttons (index < 0 ? _("Add Rule") : _("Edit Rule"),
                                          GTK_WINDOW (gtk_widget_get_toplevel (schedule.view)),
                                          GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, _("_Cancel"), GTK_RESPONSE_CANCEL, _("_OK"), GTK_RESPONSE_OK, NULL);
    gtk_dialog_set_default_response (GTK_DIALOG (dialog), GTK_RESPONSE_OK);
    gtk_window_set_resizable (GTK_WINDOW (dialog), FALSE);

    grid = gtk_grid_new ();
    gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
    gtk_grid_set_column_spacing (GTK_GRID (grid), 12);
    gtk_container_set_border_width (GTK_CONTAINER (grid), 12);
    gtk_box_pack_start (GTK_BOX (gtk_dialog_get_content_area (GTK_DIALOG (dialog))), grid, TRUE, TRUE, 0);

    /* time: at a time of the day, or at sunrise or sunset */
    time_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    time_mode_combo = gtk_combo_box_text_new ();
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (time_mode_combo), "clock", _("At"));
    /* without libgweather, only to show a rule made by a build with it */
    if (at_sun || sun_times_can_compute ())
    {
        gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (time_mode_combo), "sunrise", _("At sunrise"));
        gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (time_mode_combo), "sunset", _("At sunset"));
    }
    gtk_combo_box_set_active_id (GTK_COMBO_BOX (time_mode_combo), at_sun ? rule[THEME_SCHEDULE_TIME] : "clock");
    gtk_box_pack_start (GTK_BOX (time_box), time_mode_combo, FALSE, FALSE, 0);

    /* a rule at sunrise or sunset starts the hour and minute spins at
     * today's time */
    minutes_since_midnight = MAX (sun_times_get_rule_time (rule[THEME_SCHEDULE_TIME], xsettings_channel), 0);
    time_widgets.clock_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    hour_spin = schedule_time_spin_new (23);
    gtk_spin_button_set_value (GTK_SPIN_BUTTON (hour_spin), minutes_since_midnight / 60);
    gtk_box_pack_start (GTK_BOX (time_widgets.clock_box), hour_spin, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (time_widgets.clock_box), gtk_label_new (":"), FALSE, FALSE, 0);
    minute_spin = schedule_time_spin_new (59);
    gtk_spin_button_set_value (GTK_SPIN_BUTTON (minute_spin), minutes_since_midnight % 60);
    gtk_box_pack_start (GTK_BOX (time_widgets.clock_box), minute_spin, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (time_box), time_widgets.clock_box, FALSE, FALSE, 0);

    label = schedule_grid_label (GTK_GRID (grid), row++, _("_Time:"), time_box, _("The rule applies all its settings when the clock reaches this time. A switch missed "
                           "while you were logged out or the computer was asleep is made at login or on waking up."));
    gtk_label_set_mnemonic_widget (GTK_LABEL (label), time_mode_combo);

    /* the location of sunrise and sunset, the same for all rules */
    has_location = sun_times_get_location (xsettings_channel, &latitude, &longitude);
    time_widgets.location_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    time_widgets.latitude_spin = schedule_location_spin_new (time_widgets.location_box, 90.0, has_location, latitude, _("°N"));
    time_widgets.longitude_spin = schedule_location_spin_new (time_widgets.location_box, 180.0, has_location, longitude, _("°E"));
    gtk_widget_set_tooltip_text (time_widgets.location_box, _("The latitude and longitude of the place whose sunrise and sunset the rules follow, "
                                                      "the same for all rules. South and west are negative."));
    gtk_box_pack_start (GTK_BOX (time_box), time_widgets.location_box, FALSE, FALSE, 0);
    g_signal_connect (time_mode_combo, "changed", G_CALLBACK (cb_schedule_dialog_time_mode_changed), &time_widgets);

    /* theme and color scheme */
    theme_combo = schedule_combo_new ();
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (theme_combo), "", _("No change"));
    schedule_combo_append_themes (GTK_COMBO_BOX_TEXT (theme_combo),
                                  gtk_tree_view_get_model (GTK_TREE_VIEW (gtk_builder_get_object (builder, "gtk_theme_treeview"))));
    schedule_combo_set_active_id (GTK_COMBO_BOX_TEXT (theme_combo), rule[THEME_SCHEDULE_THEME]);
    schedule_grid_label (GTK_GRID (grid), row++, _("T_heme:"), theme_combo, _("The theme of Xfce and GTK 3 applications, as on the Style tab."));

    color_scheme_combo = schedule_combo_new ();
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (color_scheme_combo), "prefer-dark", _("Dark"));
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (color_scheme_combo), "prefer-light", _("Light"));
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (color_scheme_combo), "default", _("Default"));
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (color_scheme_combo), "", _("No change"));
    schedule_combo_set_active_id (GTK_COMBO_BOX_TEXT (color_scheme_combo), rule[THEME_SCHEDULE_COLOR_SCHEME]);
    schedule_grid_label (GTK_GRID (grid), row++, _("Colo_r scheme:"), color_scheme_combo, _("The dark or light preference of the desktop, followed by GTK 4 and libadwaita, Qt 6, "
                           "Firefox, Chromium and Electron applications. Firefox follows it if Website appearance "
                           "is set to Automatic, Chromium if Mode is set to Device."));
    g_signal_connect (theme_combo, "changed", G_CALLBACK (cb_schedule_dialog_theme_changed), color_scheme_combo);

    /* Xfwm4 theme, by default as the switch on the Style tab */
    xfwm4_check = gtk_check_button_new_with_mnemonic (_("Set the matching _window manager theme along with the theme"));
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (xfwm4_check),
                                  !xfce_str_is_empty (rule[THEME_SCHEDULE_XFWM4])
                                      ? g_strcmp0 (rule[THEME_SCHEDULE_XFWM4], "true") == 0
                                      : xfconf_channel_get_bool (xsettings_channel, "/Xfce/SyncThemes", FALSE));
    gtk_widget_set_tooltip_text (xfwm4_check, _("The window manager theme of the same name as the theme, "
                                                "like the switch on the Style tab does."));
    gtk_widget_set_margin_top (xfwm4_check, 6);
    gtk_grid_attach (GTK_GRID (grid), xfwm4_check, 0, row++, 2, 1);

    /* icon theme, by default the current one */
    icon_combo = schedule_combo_new ();
    schedule_combo_append_themes (GTK_COMBO_BOX_TEXT (icon_combo),
                                  gtk_tree_view_get_model (GTK_TREE_VIEW (gtk_builder_get_object (builder, "icon_theme_treeview"))));
    current = xfconf_channel_get_string (xsettings_channel, "/Net/IconThemeName", "Rodent");
    schedule_combo_set_active_id (GTK_COMBO_BOX_TEXT (icon_combo),
                                  !xfce_str_is_empty (rule[THEME_SCHEDULE_ICON_THEME]) ? rule[THEME_SCHEDULE_ICON_THEME] : current);
    g_free (current);
    icon_check = schedule_grid_check (GTK_GRID (grid), row++, _("Set the _icon theme:"), icon_combo,
                                      !xfce_str_is_empty (rule[THEME_SCHEDULE_ICON_THEME]), _("The icon theme, as on the Icons tab."));
    g_signal_connect (theme_combo, "changed", G_CALLBACK (cb_schedule_dialog_theme_changed_icons), icon_combo);

    /* cursor theme */
    cursor_combo = schedule_combo_new ();
    cursor_themes = theme_utils_list_cursor_themes ();
    for (guint i = 0; i < cursor_themes->len; i++)
        gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (cursor_combo),
                                   g_ptr_array_index (cursor_themes, i), g_ptr_array_index (cursor_themes, i));
    g_ptr_array_unref (cursor_themes);
    current = xfconf_channel_get_string (xsettings_channel, "/Gtk/CursorThemeName", "default");
    schedule_combo_set_active_id (GTK_COMBO_BOX_TEXT (cursor_combo),
                                  !xfce_str_is_empty (rule[THEME_SCHEDULE_CURSOR_THEME]) ? rule[THEME_SCHEDULE_CURSOR_THEME]
                                  : !xfce_str_is_empty (current)                         ? current
                                                                                         : "default");
    g_free (current);
    cursor_check = schedule_grid_check (GTK_GRID (grid), row++, _("Set the mouse c_ursor theme:"), cursor_combo,
                                        !xfce_str_is_empty (rule[THEME_SCHEDULE_CURSOR_THEME]), _("The mouse cursor theme, as chosen in the Mouse and Touchpad settings."));

    /* screen brightness, offered once xfce4-power-manager tells the current
     * level; an invalid saved value is dropped */
    saved_brightness = theme_utils_parse_schedule_brightness (rule[THEME_SCHEDULE_BRIGHTNESS]);
    brightness_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    brightness_spin = gtk_spin_button_new_with_range (0, 100, 5);
    gtk_spin_button_set_value (GTK_SPIN_BUTTON (brightness_spin), saved_brightness >= 0 ? saved_brightness : 100);
    gtk_entry_set_activates_default (GTK_ENTRY (brightness_spin), TRUE);
    gtk_box_pack_start (GTK_BOX (brightness_box), brightness_spin, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (brightness_box), gtk_label_new ("%"), FALSE, FALSE, 0);
    brightness_check = schedule_grid_check (GTK_GRID (grid), row++, _("Set the screen _brightness to:"), brightness_box,
                                            saved_brightness >= 0, _("The backlight of a laptop screen, set by the power manager."));
    /* a saved value can always be changed or turned off */
    gtk_widget_set_sensitive (brightness_check, saved_brightness >= 0);
    cancellable = g_cancellable_new ();
    /* a late reply must not touch the destroyed widgets */
    g_signal_connect_swapped (dialog, "destroy", G_CALLBACK (g_cancellable_cancel), cancellable);
    connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
    if (connection != NULL)
    {
        brightness = g_new0 (schedule_brightness_data, 1);
        brightness->check = brightness_check;
        brightness->box = brightness_box;
        brightness->spin = brightness_spin;
        brightness->has_value = saved_brightness >= 0;
        g_dbus_connection_call (connection, "org.xfce.PowerManager", "/org/xfce/PowerManager",
                                "org.xfce.Power.Manager", "GetBrightness", NULL, G_VARIANT_TYPE ("(i)"),
                                G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, cancellable, cb_schedule_dialog_brightness, brightness);
        g_object_unref (connection);
    }

    /* shell command */
    command_entry = gtk_entry_new ();
    gtk_entry_set_text (GTK_ENTRY (command_entry), rule[THEME_SCHEDULE_COMMAND]);
    gtk_entry_set_activates_default (GTK_ENTRY (command_entry), TRUE);
    gtk_widget_set_hexpand (command_entry, TRUE);
    schedule_grid_label (GTK_GRID (grid), row++, _("Run co_mmand:"), command_entry, _("The command runs with /bin/sh after switching. The new settings are in "
                           "$XFCE_SCHEDULE_GTK_THEME, $XFCE_SCHEDULE_ICON_THEME and $XFCE_SCHEDULE_COLOR_SCHEME."));

    error_label = gtk_label_new (NULL);
    gtk_label_set_xalign (GTK_LABEL (error_label), 0.0);
    gtk_style_context_add_class (gtk_widget_get_style_context (error_label), GTK_STYLE_CLASS_ERROR);
    gtk_grid_attach (GTK_GRID (grid), error_label, 0, row++, 2, 1);

    gtk_widget_show_all (grid);
    gtk_widget_hide (error_label);
    cb_schedule_dialog_time_mode_changed (GTK_COMBO_BOX (time_mode_combo), &time_widgets);
    /* a rule at sunrise or sunset needs the location first */
    if (at_sun && !has_location)
        gtk_widget_grab_focus (time_widgets.latitude_spin);
    else
        gtk_widget_grab_focus (at_sun ? time_mode_combo : hour_spin);

    while (gtk_dialog_run (GTK_DIALOG (dialog)) == GTK_RESPONSE_OK)
    {
        gchar *new_rule[N_THEME_SCHEDULE_FIELDS + 1] = { NULL };
        gchar *time_str, *brightness_str = NULL, *command;
        GtkTreePath *path;

        gtk_spin_button_update (GTK_SPIN_BUTTON (hour_spin));
        gtk_spin_button_update (GTK_SPIN_BUTTON (minute_spin));
        time_mode = gtk_combo_box_get_active_id (GTK_COMBO_BOX (time_mode_combo));
        if (g_strcmp0 (time_mode, "clock") == 0)
        {
            minutes_since_midnight = gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (hour_spin)) * 60
                                     + gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (minute_spin));
            time_str = g_strdup_printf ("%02d:%02d", minutes_since_midnight / 60, minutes_since_midnight % 60);
        }
        else
        {
            gdouble latitude_value, longitude_value;
            gboolean has_latitude, has_longitude;

            if (!sun_times_can_compute ())
            {
                /* a rule at sunrise or sunset made by a build with libgweather */
                gtk_label_set_text (GTK_LABEL (error_label), _("This build of Xfce Settings cannot compute sunrise and sunset."));
                gtk_widget_show (error_label);
                continue;
            }
            gtk_spin_button_update (GTK_SPIN_BUTTON (time_widgets.latitude_spin));
            gtk_spin_button_update (GTK_SPIN_BUTTON (time_widgets.longitude_spin));
            /* only whether the text is a number: the value, limited to the
             * range of the spin, is taken from the spin */
            has_latitude = schedule_location_spin_parse (GTK_SPIN_BUTTON (time_widgets.latitude_spin), &latitude_value);
            has_longitude = schedule_location_spin_parse (GTK_SPIN_BUTTON (time_widgets.longitude_spin), &longitude_value);
            if (!has_latitude || !has_longitude)
            {
                gtk_label_set_text (GTK_LABEL (error_label), _("Enter the latitude and longitude of your place."));
                gtk_widget_show (error_label);
                gtk_widget_grab_focus (!has_latitude ? time_widgets.latitude_spin : time_widgets.longitude_spin);
                continue;
            }
            time_str = g_strdup (time_mode);
        }

        if (schedule_time_taken (time_str, index))
        {
            gchar *text = g_strdup_printf (_("There is already a rule at %s."), schedule_format_time (time_str));

            gtk_label_set_text (GTK_LABEL (error_label), text);
            gtk_widget_show (error_label);
            gtk_widget_grab_focus (g_strcmp0 (time_mode, "clock") == 0 ? hour_spin : time_mode_combo);
            g_free (text);
            g_free (time_str);
            continue;
        }

        /* before the rule goes to the place of its time */
        if (g_strcmp0 (time_mode, "clock") != 0 && schedule_save_location (&time_widgets))
            location_changed = TRUE;

        if (gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (brightness_check)))
        {
            gtk_spin_button_update (GTK_SPIN_BUTTON (brightness_spin));
            brightness_str = g_strdup_printf ("%d", gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (brightness_spin)));
        }
        command = g_strstrip (g_strdup (gtk_entry_get_text (GTK_ENTRY (command_entry))));

        new_rule[THEME_SCHEDULE_TIME] = time_str;
        new_rule[THEME_SCHEDULE_THEME] = (gchar *) gtk_combo_box_get_active_id (GTK_COMBO_BOX (theme_combo));
        new_rule[THEME_SCHEDULE_COLOR_SCHEME] = (gchar *) gtk_combo_box_get_active_id (GTK_COMBO_BOX (color_scheme_combo));
        new_rule[THEME_SCHEDULE_XFWM4] = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (xfwm4_check)) ? "true" : "false";
        new_rule[THEME_SCHEDULE_ICON_THEME] = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (icon_check))
                                                  ? (gchar *) gtk_combo_box_get_active_id (GTK_COMBO_BOX (icon_combo))
                                                  : "";
        new_rule[THEME_SCHEDULE_CURSOR_THEME] = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (cursor_check))
                                                    ? (gchar *) gtk_combo_box_get_active_id (GTK_COMBO_BOX (cursor_combo))
                                                    : "";
        new_rule[THEME_SCHEDULE_BRIGHTNESS] = brightness_str != NULL ? brightness_str : "";
        new_rule[THEME_SCHEDULE_COMMAND] = command;

        /* the rule moves to the place of its time */
        if (index >= 0)
            xfce_item_list_model_remove (XFCE_ITEM_LIST_MODEL (schedule.store), index);
        index = schedule_insert_rule (new_rule);
        schedule_save ();

        path = gtk_tree_path_new_from_indices (index, -1);
        gtk_tree_view_set_cursor (GTK_TREE_VIEW (xfce_item_list_view_get_tree_view (XFCE_ITEM_LIST_VIEW (schedule.view))),
                                  path, NULL, FALSE);
        gtk_tree_path_free (path);

        g_free (time_str);
        g_free (brightness_str);
        g_free (command);
        break;
    }

    gtk_widget_destroy (dialog);
    g_object_unref (cancellable);

    /* only now, as moving the rules in the list changes their indices */
    if (location_changed)
        schedule_reload ();
}

static gboolean
cb_schedule_edit_item (XfceItemListView *view,
                       gint index,
                       GtkBuilder *builder)
{
    gchar **rule = schedule_get_rule (index);

    schedule_edit_rule (builder, index, rule);
    g_strfreev (rule);

    return TRUE;
}

static gboolean
cb_schedule_add_item (XfceItemListView *view,
                      GtkBuilder *builder)
{
    gchar *rule[N_THEME_SCHEDULE_FIELDS + 1] = { NULL };
    GDateTime *now;
    gchar *time_str, *theme, *message, *command;

    /* now, with the current style and the matching color scheme; the
     * notification tells when the rule was applied */
    now = g_date_time_new_now_local ();
    time_str = g_date_time_format (now, "%H:%M");
    g_date_time_unref (now);
    theme = xfconf_channel_get_string (xsettings_channel, "/Net/ThemeName", "Default");
    message = g_shell_quote (_("Scheduled style changes applied"));
    command = g_strconcat ("notify-send ", message, NULL);

    rule[THEME_SCHEDULE_TIME] = time_str;
    rule[THEME_SCHEDULE_THEME] = theme;
    rule[THEME_SCHEDULE_COLOR_SCHEME] = theme_utils_theme_is_dark (theme) ? "prefer-dark" : "prefer-light";
    rule[THEME_SCHEDULE_XFWM4] = "";
    rule[THEME_SCHEDULE_ICON_THEME] = "";
    rule[THEME_SCHEDULE_CURSOR_THEME] = "";
    rule[THEME_SCHEDULE_BRIGHTNESS] = "";
    rule[THEME_SCHEDULE_COMMAND] = command;
    schedule_edit_rule (builder, -1, rule);

    g_free (command);
    g_free (message);
    g_free (theme);
    g_free (time_str);

    return TRUE;
}

static gboolean
cb_schedule_remove_items (XfceItemListView *view,
                          gint *items,
                          gint n_items)
{
    for (gint i = n_items - 1; i >= 0; i--)
        xfce_item_list_model_remove (XFCE_ITEM_LIST_MODEL (schedule.store), items[i]);
    schedule_save ();

    return TRUE;
}

static void
cb_schedule_enabled_changed (GObject *object,
                             GParamSpec *pspec)
{
    schedule_update_status_label ();
}

static void
appearance_settings_dialog_configure_schedule (GtkBuilder *builder)
{
    GtkWidget *page, *box, *label, *toggle, *rules_box;
    GtkTreeViewColumn *column;
    GObject *notebook;

    schedule.store = xfce_item_list_store_new (SCHEDULE_COLUMN (N_THEME_SCHEDULE_FIELDS),
                                               G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                               G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    g_object_set (schedule.store, "list-flags",
                  XFCE_ITEM_LIST_MODEL_ADDABLE | XFCE_ITEM_LIST_MODEL_REMOVABLE | XFCE_ITEM_LIST_MODEL_EDITABLE, NULL);

    schedule_load ();

    page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width (GTK_CONTAINER (page), 12);

    /* Enable switch */
    box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
    label = gtk_label_new_with_mnemonic (_("Change the style automatica_lly at set times"));
    gtk_label_set_xalign (GTK_LABEL (label), 0.0);
    gtk_widget_set_hexpand (label, TRUE);
    gtk_box_pack_start (GTK_BOX (box), label, TRUE, TRUE, 0);
    toggle = gtk_switch_new ();
    gtk_widget_set_valign (toggle, GTK_ALIGN_CENTER);
    gtk_label_set_mnemonic_widget (GTK_LABEL (label), toggle);
    gtk_box_pack_end (GTK_BOX (box), toggle, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (page), box, FALSE, FALSE, 0);

    xfconf_g_property_bind (xsettings_channel, THEME_SCHEDULE_ENABLED_PROP, G_TYPE_BOOLEAN, G_OBJECT (toggle), "active");
    g_signal_connect (toggle, "notify::active", G_CALLBACK (cb_schedule_enabled_changed), NULL);

    /* Rules, one per row with its time and what it does; a rule is edited
     * in a dialog of its own */
    rules_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
    g_object_bind_property (toggle, "active", rules_box, "sensitive", G_BINDING_SYNC_CREATE);
    gtk_box_pack_start (GTK_BOX (page), rules_box, TRUE, TRUE, 0);

    schedule.view = xfce_item_list_view_new (XFCE_ITEM_LIST_MODEL (schedule.store));
    g_object_unref (schedule.store);
    xfce_item_list_view_set_label_visibility (XFCE_ITEM_LIST_VIEW (schedule.view), TRUE);
    gtk_widget_set_vexpand (schedule.view, TRUE);
    g_signal_connect (schedule.view, "add-item", G_CALLBACK (cb_schedule_add_item), builder);
    g_signal_connect (schedule.view, "edit-item", G_CALLBACK (cb_schedule_edit_item), builder);
    g_signal_connect (schedule.view, "remove-items", G_CALLBACK (cb_schedule_remove_items), NULL);
    gtk_box_pack_start (GTK_BOX (rules_box), schedule.view, TRUE, TRUE, 0);

    /* the rules have no icons */
    column = gtk_tree_view_get_column (GTK_TREE_VIEW (xfce_item_list_view_get_tree_view (XFCE_ITEM_LIST_VIEW (schedule.view))),
                                       XFCE_ITEM_LIST_VIEW_COLUMN_ICON);
    gtk_tree_view_column_set_visible (column, FALSE);

    schedule.status_label = gtk_label_new (NULL);
    gtk_label_set_xalign (GTK_LABEL (schedule.status_label), 0.0);
    gtk_label_set_line_wrap (GTK_LABEL (schedule.status_label), TRUE);
    gtk_box_pack_start (GTK_BOX (rules_box), schedule.status_label, FALSE, FALSE, 0);

    notebook = gtk_builder_get_object (builder, "plug-child");
    gtk_widget_show_all (page);
    /* TRANSLATORS: a 'Schedule' here is a table of start-times (hh:mm) on which e.g. theme changes will be triggered */
    gtk_notebook_append_page (GTK_NOTEBOOK (notebook), page, gtk_label_new_with_mnemonic (_("_Schedule")));

    schedule_update_status_label ();
    g_timeout_add_seconds (30, schedule_status_timeout, NULL);
}

static void
appearance_settings_dialog_response (GtkWidget *dialog,
                                     gint response_id)
{
    if (response_id == GTK_RESPONSE_HELP)
        xfce_dialog_show_help_with_version (GTK_WINDOW (dialog), "xfce4-settings", "appearance",
                                            NULL, VERSION_SHORT);
    else
        gtk_main_quit ();
}

gint
main (gint argc,
      gchar **argv)
{
    GObject *dialog;
    GtkBuilder *builder;
    GError *error = NULL;

    /* setup translation domain */
    xfce_textdomain (GETTEXT_PACKAGE, LOCALEDIR, "UTF-8");

    /* initialize Gtk+ */
    if (!gtk_init_with_args (&argc, &argv, NULL, option_entries, GETTEXT_PACKAGE, &error))
    {
        if (G_LIKELY (error))
        {
            /* print error */
            g_print ("%s: %s.\n", G_LOG_DOMAIN, error->message);
            g_print (_("Type '%s --help' for usage."), G_LOG_DOMAIN);
            g_print ("\n");

            /* cleanup */
            g_error_free (error);
        }
        else
        {
            g_critical ("Unable to open display.");
        }

        return EXIT_FAILURE;
    }

    /* print version information */
    if (G_UNLIKELY (opt_version))
    {
        g_print ("%s %s (Xfce %s)\n\n", G_LOG_DOMAIN, VERSION_FULL, xfce_version_string ());
        g_print ("%s\n", "Copyright (c) 2008-" COPYRIGHT_YEAR);
        g_print ("\t%s\n\n", _("The Xfce development team. All rights reserved."));
        g_print (_("Please report bugs to <%s>."), PACKAGE_BUGREPORT);
        g_print ("\n");

        return EXIT_SUCCESS;
    }

    /* initialize xfconf */
    if (!xfconf_init (&error))
    {
        /* print error and exit */
        g_critical ("Failed to connect to xfconf daemon: %s.", error->message);
        g_error_free (error);

        return EXIT_FAILURE;
    }

    /* open the xsettings channel */
    xsettings_channel = xfconf_channel_new ("xsettings");
    if (G_LIKELY (xsettings_channel))
    {
        GSettingsSchemaSource *source;

        /* hook to make sure the libxfce4ui library is linked */
        if (xfce_titled_dialog_get_type () == 0)
            return EXIT_FAILURE;

        /* to synchronize some properties with GSettings */
        source = g_settings_schema_source_get_default ();
        if (source != NULL)
        {
            GSettingsSchema *schema = g_settings_schema_source_lookup (source, "org.gnome.desktop.interface", TRUE);
            if (schema != NULL)
            {
                desktop_interface_gsettings = g_settings_new ("org.gnome.desktop.interface");
                g_settings_schema_unref (schema);
            }
            schema = g_settings_schema_source_lookup (source, "org.x.apps.portal", TRUE);
            if (schema != NULL)
            {
                xapps_portal_gsettings = g_settings_new ("org.x.apps.portal");
                g_settings_schema_unref (schema);
            }
        }

        /* load the gtk user interface file*/
        builder = gtk_builder_new ();
        if (gtk_builder_add_from_resource (builder, "/org/xfce/settings/appearance-dialog.glade", &error) != 0)
        {
            /* connect signal to monitor the channel */
            g_signal_connect (G_OBJECT (xsettings_channel), "property-changed",
                              G_CALLBACK (appearance_settings_dialog_channel_property_changed), builder);

            appearance_settings_dialog_configure_widgets (builder);
            appearance_settings_dialog_configure_schedule (builder);

#ifdef ENABLE_X11
            if (opt_socket_id != 0 && GDK_IS_X11_DISPLAY (gdk_display_get_default ()))
            {
                GtkWidget *plug;
                GObject *plug_child;

                /* Create plug widget */
                plug = gtk_plug_new (opt_socket_id);
                g_signal_connect (plug, "delete-event", G_CALLBACK (gtk_main_quit), NULL);
                gtk_widget_show (plug);

                /* Stop startup notification */
                gdk_notify_startup_complete ();

                /* Get plug child widget */
                plug_child = gtk_builder_get_object (builder, "plug-child");
                xfce_widget_reparent (GTK_WIDGET (plug_child), plug);
                gtk_widget_show (GTK_WIDGET (plug_child));

                /* To prevent the settings dialog to be saved in the session */
                gdk_x11_set_sm_client_id ("FAKE ID");

                /* Enter main loop */
                gtk_main ();
            }
            else
#endif
            {
                /* build the dialog */
                dialog = gtk_builder_get_object (builder, "dialog");

                g_signal_connect (dialog, "response",
                                  G_CALLBACK (appearance_settings_dialog_response), NULL);
                gtk_window_present (GTK_WINDOW (dialog));
#ifdef ENABLE_X11
                /* To prevent the settings dialog to be saved in the session */
                if (GDK_IS_X11_DISPLAY (gdk_display_get_default ()))
                    gdk_x11_set_sm_client_id ("FAKE ID");
#endif
                gtk_main ();
            }
        }
        else
        {
            g_critical ("Failed to load the UI file: %s.", error->message);
            g_error_free (error);
        }

        /* Release Builder */
        g_object_unref (G_OBJECT (builder));

        /* release the channel */
        g_object_unref (G_OBJECT (xsettings_channel));
        if (desktop_interface_gsettings != NULL)
            g_object_unref (desktop_interface_gsettings);
        if (xapps_portal_gsettings != NULL)
            g_object_unref (xapps_portal_gsettings);
    }

    /* shutdown xfconf */
    xfconf_shutdown ();

    return EXIT_SUCCESS;
}
