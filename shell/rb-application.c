/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 *  Copyright (C) 2012 Jonathan Matthew <jonathan@d14n.org>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  The Rhythmbox authors hereby grant permission for non-GPL compatible
 *  GStreamer plugins to be used and distributed together with GStreamer
 *  and Rhythmbox. This permission is above and beyond the permissions granted
 *  by the GPL license by which Rhythmbox is covered. If you modify this code
 *  you may extend this exception to your version of the code, but you are not
 *  obligated to do so. If you do not wish to do so, delete this exception
 *  statement from your version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA.
 *
 */

#include <config.h>

#include <glib/gi18n.h>

#include <shell/rb-application.h>
#include <shell/rb-shell.h>
#include <shell/neon-theme.h>
#include <lib/rb-debug.h>
#include <lib/rb-file-helpers.h>
#include <lib/rb-builder-helpers.h>
#include <lib/rb-stock-icons.h>
#include <widgets/rb-dialog.h>

/**
 * SECTION:rbapplication
 * @short_description: the rhythmbox subclass of GtkApplication
 *
 * RBApplication contains some interactions with the desktop
 * environment, such as the app menu and processing of files specified
 * on the command line.
 */

static void rb_application_class_init (RBApplicationClass *klass);
static void rb_application_init (RBApplication *app);

typedef struct {
	guint keyval;
	GdkModifierType mods;
	char *prefix;
	char *action;
	GVariant *parameter;
} RBApplicationAccel;

struct _RBApplicationPrivate
{
	RBShell *shell;

	GtkWidget *plugins;

	GHashTable *shared_menus;
	GHashTable *plugin_menus;

	gboolean autostarted;
	gboolean no_update;
	gboolean no_registration;
	gboolean dry_run;
	gboolean disable_plugins;
	char *rhythmdb_file;
	char *playlists_file;

	GList *accelerators;
};

G_DEFINE_TYPE (RBApplication, rb_application, GTK_TYPE_APPLICATION);

enum {
	PROP_0,
	PROP_SHELL
};

G_GNUC_NORETURN static gboolean
show_version_cb (const gchar *option_name,
		 const gchar *value,
		 gpointer     data,
		 GError     **error)
{
	g_print ("NEON Music (forked from GNOME %s %s)\n", PACKAGE, VERSION);

	exit (0);
}

static void
load_uri_action_cb (GSimpleAction *action, GVariant *parameters, gpointer user_data)
{
	RBApplication *rb = RB_APPLICATION (user_data);
	const char *uri;
	gboolean play;

	g_variant_get (parameters, "(&sb)", &uri, &play);

	rb_shell_load_uri (RB_SHELL (rb->priv->shell), uri, play, NULL);
}

static void
activate_source_action_cb (GSimpleAction *action, GVariant *parameters, gpointer user_data)
{
	RBApplication *rb = RB_APPLICATION (user_data);
	const char *source;
	guint play;

	g_variant_get (parameters, "(&su)", &source, &play);
	rb_shell_activate_source_by_uri (RB_SHELL (rb->priv->shell), source, play, NULL);
}

static void
quit_action_cb (GSimpleAction *action, GVariant *parameters, gpointer user_data)
{
	RBApplication *rb = RB_APPLICATION (user_data);
	rb_shell_quit (RB_SHELL (rb->priv->shell), NULL);
}

static void
preferences_action_cb (GSimpleAction *action, GVariant *parameters, gpointer user_data)
{
	RBApplication *app = RB_APPLICATION (user_data);
	RBShellPreferences *prefs;

	g_object_get (app->priv->shell, "prefs", &prefs, NULL);

	gtk_window_present (GTK_WINDOW (prefs));
	g_object_unref (prefs);
}

static gboolean
about_drag_press_cb (GtkWidget *widget, GdkEventButton *event, GtkWindow *win)
{
	if (event->button == 1 && event->type == GDK_BUTTON_PRESS) {
		gtk_window_begin_move_drag (win,
					    event->button,
					    (gint) event->x_root,
					    (gint) event->y_root,
					    event->time);
		return TRUE;
	}
	return FALSE;
}

static gboolean
about_key_press_cb (GtkWidget *widget, GdkEventKey *event, gpointer user_data)
{
	if (event->keyval == GDK_KEY_Escape) {
		gtk_widget_destroy (widget);
		return TRUE;
	}
	return FALSE;
}

static void
about_close_clicked_cb (GtkButton *btn, GtkWidget *win)
{
	gtk_widget_destroy (win);
}

static void
about_github_clicked_cb (GtkButton *btn, GtkWindow *win)
{
	gtk_show_uri_on_window (win,
				"https://github.com/satyajitkalita875-rgb/rhythmbox",
				GDK_CURRENT_TIME,
				NULL);
}

static GtkWidget *
make_about_info_row (const char *key_text, const char *val_text)
{
	GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *k = gtk_label_new (key_text);
	GtkWidget *v = gtk_label_new (val_text);

	gtk_style_context_add_class (gtk_widget_get_style_context (row), "neon-about-row");
	gtk_label_set_xalign (GTK_LABEL (k), 0.0f);
	gtk_label_set_xalign (GTK_LABEL (v), 1.0f);
	gtk_style_context_add_class (gtk_widget_get_style_context (k), "neon-about-key");
	gtk_style_context_add_class (gtk_widget_get_style_context (v), "neon-about-val");
	gtk_box_pack_start (GTK_BOX (row), k, FALSE, FALSE, 0);
	gtk_box_pack_end (GTK_BOX (row), v, TRUE, TRUE, 0);
	return row;
}

static void
about_action_cb (GSimpleAction *action, GVariant *parameters, gpointer user_data)
{
	RBApplication *app = RB_APPLICATION (user_data);
	GtkWindow *parent = NULL;
	GtkWidget *win;
	GtkWidget *stub;
	GtkWidget *vbox;
	GtkWidget *drag_bar;
	GtkWidget *top_box;
	GtkWidget *close_btn;
	GtkWidget *close_img;
	GtkWidget *body;
	GtkWidget *logo_img;
	GdkPixbuf *logo_pb = NULL;
	GtkWidget *title_lbl;
	GtkWidget *ver_lbl;
	GtkWidget *desc_lbl;
	GtkWidget *group;
	GtkWidget *link_btn;
	GtkWidget *sep1;
	GtkWidget *sep2;
	g_autofree char *ver_text = NULL;

	g_object_get (app->priv->shell, "window", &parent, NULL);

	win = gtk_window_new (GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title (GTK_WINDOW (win), _("About NEON Music"));
	gtk_window_set_transient_for (GTK_WINDOW (win), parent);
	gtk_window_set_position (GTK_WINDOW (win), GTK_WIN_POS_CENTER_ON_PARENT);
	gtk_window_set_resizable (GTK_WINDOW (win), FALSE);
	gtk_window_set_default_size (GTK_WINDOW (win), 380, -1);
	gtk_style_context_add_class (gtk_widget_get_style_context (win), "neon-about-window");
	g_signal_connect (win, "key-press-event", G_CALLBACK (about_key_press_cb), NULL);

	/* Zero-height CSD stub so the About card matches NEON Music's frameless macOS chrome */
	stub = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_size_request (stub, -1, 0);
	gtk_style_context_add_class (gtk_widget_get_style_context (stub), "neon-zero-titlebar");
	gtk_window_set_titlebar (GTK_WINDOW (win), stub);
	gtk_widget_show (stub);

	vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_container_add (GTK_CONTAINER (win), vbox);

	/* Draggable top strip with native NEON DE close control */
	drag_bar = gtk_event_box_new ();
	gtk_event_box_set_visible_window (GTK_EVENT_BOX (drag_bar), FALSE);
	gtk_widget_add_events (drag_bar, GDK_BUTTON_PRESS_MASK);
	g_signal_connect (drag_bar, "button-press-event", G_CALLBACK (about_drag_press_cb), win);

	top_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_style_context_add_class (gtk_widget_get_style_context (top_box), "neon-about-top");
	gtk_container_add (GTK_CONTAINER (drag_bar), top_box);

	close_btn = gtk_button_new ();
	close_img = gtk_image_new_from_icon_name ("window-close-symbolic", GTK_ICON_SIZE_MENU);
	gtk_button_set_image (GTK_BUTTON (close_btn), close_img);
	gtk_button_set_always_show_image (GTK_BUTTON (close_btn), TRUE);
	gtk_button_set_focus_on_click (GTK_BUTTON (close_btn), FALSE);
	gtk_widget_set_valign (close_btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (close_btn), "titlebutton");
	gtk_style_context_add_class (gtk_widget_get_style_context (close_btn), "neon-wc-btn");
	gtk_style_context_add_class (gtk_widget_get_style_context (close_btn), "close");
	g_signal_connect (close_btn, "clicked", G_CALLBACK (about_close_clicked_cb), win);

	if (neon_theme_is_buttons_right ())
		gtk_box_pack_end (GTK_BOX (top_box), close_btn, FALSE, FALSE, 0);
	else
		gtk_box_pack_start (GTK_BOX (top_box), close_btn, FALSE, FALSE, 0);

	gtk_box_pack_start (GTK_BOX (vbox), drag_bar, FALSE, FALSE, 0);

	/* Centered About Card Body */
	body = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_style_context_add_class (gtk_widget_get_style_context (body), "neon-about-body");
	gtk_box_pack_start (GTK_BOX (vbox), body, TRUE, TRUE, 0);

	/* Load the custom NEON Music SVG app icon cleanly */
	{
		GtkIconTheme *theme = gtk_icon_theme_get_default ();
		if (theme != NULL) {
			logo_pb = gtk_icon_theme_load_icon (theme, "neon-music", 88,
							    GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
		}
		if (logo_pb == NULL) {
			g_autofree char *svg_path = g_build_filename (DATADIR, "icons", "hicolor",
								      "scalable", "apps", "neon-music.svg", NULL);
			logo_pb = gdk_pixbuf_new_from_file_at_scale (svg_path, 88, 88, TRUE, NULL);
		}
	}

	if (logo_pb != NULL) {
		logo_img = gtk_image_new_from_pixbuf (logo_pb);
		g_object_unref (logo_pb);
	} else {
		logo_img = gtk_image_new_from_icon_name ("neon-music", GTK_ICON_SIZE_DIALOG);
		gtk_image_set_pixel_size (GTK_IMAGE (logo_img), 84);
	}
	gtk_widget_set_halign (logo_img, GTK_ALIGN_CENTER);
	gtk_box_pack_start (GTK_BOX (body), logo_img, FALSE, FALSE, 0);

	title_lbl = gtk_label_new (_("NEON Music"));
	gtk_style_context_add_class (gtk_widget_get_style_context (title_lbl), "neon-about-title");
	gtk_widget_set_margin_top (title_lbl, 14);
	gtk_box_pack_start (GTK_BOX (body), title_lbl, FALSE, FALSE, 0);

	ver_text = g_strdup_printf ("Version %s · NEON Edition", VERSION);
	ver_lbl = gtk_label_new (ver_text);
	gtk_widget_set_halign (ver_lbl, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (ver_lbl), "neon-about-version");
	gtk_widget_set_margin_top (ver_lbl, 6);
	gtk_box_pack_start (GTK_BOX (body), ver_lbl, FALSE, FALSE, 0);

	desc_lbl = gtk_label_new (_("Minimalist music player built on GNOME Rhythmbox core\nwith live synced lyrics and NEON DE system theming."));
	gtk_label_set_justify (GTK_LABEL (desc_lbl), GTK_JUSTIFY_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (desc_lbl), "neon-about-desc");
	gtk_widget_set_margin_top (desc_lbl, 10);
	gtk_box_pack_start (GTK_BOX (body), desc_lbl, FALSE, FALSE, 0);

	group = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_style_context_add_class (gtk_widget_get_style_context (group), "neon-about-group");
	gtk_widget_set_margin_top (group, 18);

	sep1 = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
	sep2 = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
	gtk_style_context_add_class (gtk_widget_get_style_context (sep1), "neon-about-sep");
	gtk_style_context_add_class (gtk_widget_get_style_context (sep2), "neon-about-sep");

	gtk_box_pack_start (GTK_BOX (group), make_about_info_row (_("Core Engine"), "Rhythmbox " VERSION " · GStreamer"), FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (group), sep1, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (group), make_about_info_row (_("Synced Lyrics"), "Local .lrc · Embedded · LRCLIB"), FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (group), sep2, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (group), make_about_info_row (_("License"), "GNU GPL v2+"), FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (body), group, FALSE, FALSE, 0);

	link_btn = gtk_button_new_with_label (_("View Fork on GitHub"));
	gtk_button_set_focus_on_click (GTK_BUTTON (link_btn), FALSE);
	gtk_widget_set_halign (link_btn, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_top (link_btn, 16);
	gtk_style_context_add_class (gtk_widget_get_style_context (link_btn), "neon-about-link-btn");
	g_signal_connect (link_btn, "clicked", G_CALLBACK (about_github_clicked_cb), win);
	gtk_box_pack_start (GTK_BOX (body), link_btn, FALSE, FALSE, 0);

	gtk_widget_show_all (win);
	gtk_window_present (GTK_WINDOW (win));

	if (parent != NULL)
		g_object_unref (parent);
}

static void
help_action_cb (GSimpleAction *action, GVariant *parameters, gpointer user_data)
{
	RBApplication *app = RB_APPLICATION (user_data);
	GError *error = NULL;
	GtkWindow *window;

	g_object_get (app->priv->shell, "window", &window, NULL);

	gtk_show_uri (gtk_widget_get_screen (GTK_WIDGET (window)),
		      "help:rhythmbox",
		      gtk_get_current_event_time (),
		      &error);

	if (error != NULL) {
		rb_error_dialog (NULL, _("Couldn't display help"),
				 "%s", error->message);
		g_error_free (error);
	}

	g_object_unref (window);
}

static void
impl_activate (GApplication *app)
{
	RBApplication *rb = RB_APPLICATION (app);
	rb_shell_present (rb->priv->shell, gtk_get_current_event_time (), NULL);
}

static void
impl_open (GApplication *app, GFile **files, int n_files, const char *hint)
{
	RBApplication *rb = RB_APPLICATION (app);
	int i;

	for (i = 0; i < n_files; i++) {
		char *uri;

		uri = g_file_get_uri (files[i]);

		/*
		 * rb_uri_exists won't work if the location isn't mounted.
		 * however, things that are interesting to mount are generally
		 * non-local, so we'll process them anyway.
		 */
		if (rb_uri_is_local (uri) == FALSE || rb_uri_exists (uri)) {
			rb_shell_load_uri (rb->priv->shell, uri, TRUE, NULL);
		}
		g_free (uri);
	}
}

static void
load_state_changed_cb (GActionGroup *action_group, const char *action_name, GVariant *state, GPtrArray *files)
{
	gboolean loaded;
	gboolean scanned;

	if (g_strcmp0 (action_name, "load-uri") != 0) {
		return;
	}

	g_variant_get (state, "(bb)", &loaded, &scanned);
	if (loaded) {
		rb_debug ("opening files now");
		g_signal_handlers_disconnect_by_func (action_group, load_state_changed_cb, files);

		g_application_open (G_APPLICATION (action_group), (GFile **)files->pdata, files->len, "");
		g_ptr_array_free (files, TRUE);
	}
}

static void
impl_startup (GApplication *app)
{
	RBApplication *rb = RB_APPLICATION (app);
	GtkBuilder *builder;
	GMenuModel *menu;
	GtkCssProvider *provider;

	GActionEntry app_actions[] = {

		/* rhythmbox-client actions */
		{ "load-uri", load_uri_action_cb, "(sb)", "(false, false)" },
		{ "activate-source", activate_source_action_cb, "(su)" },

		/* app menu actions */
		{ "preferences", preferences_action_cb },
		{ "help", help_action_cb },
		{ "about", about_action_cb },
		{ "quit", quit_action_cb },
	};

	(* G_APPLICATION_CLASS (rb_application_parent_class)->startup) (app);

	neon_theme_init ();

	rb_stock_icons_init ();

	g_action_map_add_action_entries (G_ACTION_MAP (app),
					 app_actions,
					 G_N_ELEMENTS (app_actions),
					 app);

	builder = rb_builder_load ("app-menu.ui", NULL);
	menu = G_MENU_MODEL (gtk_builder_get_object (builder, "app-menu"));
	rb_application_link_shared_menus (rb, G_MENU (menu));
	rb_application_add_shared_menu (rb, "app-menu", menu);

	g_object_unref (builder);

	/* Use our own css provider */
	provider = gtk_css_provider_new ();
	gtk_css_provider_load_from_resource (provider, "/org/gnome/Rhythmbox/ui/style.css");
	gtk_style_context_add_provider_for_screen (gdk_screen_get_default(),
						  GTK_STYLE_PROVIDER (provider),
						  600);

	rb->priv->shell = RB_SHELL (g_object_new (RB_TYPE_SHELL,
				    "application", rb,
				    "autostarted", rb->priv->autostarted,
				    "no-registration", rb->priv->no_registration,
				    "no-update", rb->priv->no_update,
				    "dry-run", rb->priv->dry_run,
				    "rhythmdb-file", rb->priv->rhythmdb_file,
				    "playlists-file", rb->priv->playlists_file,
				    "disable-plugins", rb->priv->disable_plugins,
				    NULL));
}


static gboolean
impl_local_command_line (GApplication *app, gchar ***args, int *exit_status)
{
	RBApplication *rb = RB_APPLICATION (app);
	GError *error = NULL;
	gboolean scanned;
	gboolean loaded;
	GPtrArray *files;
	int n_files;
	int i;

	n_files = g_strv_length (*args) - 1;

	if (rb->priv->no_registration) {
		if (n_files > 0) {
			g_warning ("Unable to open files on the commandline with --no-registration");
			n_files = 0;
		}
	}

	if (!g_application_register (app, NULL, &error)) {
		g_critical ("%s", error->message);
		g_error_free (error);
		*exit_status = 1;
		return TRUE;
	}

	if (n_files <= 0) {
		g_application_activate (app);
		*exit_status = 0;
		return TRUE;
	}

	files = g_ptr_array_new_with_free_func (g_object_unref);
	for (i = 0; i < n_files; i++) {
		g_ptr_array_add (files, g_file_new_for_commandline_arg ((*args)[i + 1]));
	}

	g_variant_get (g_action_group_get_action_state (G_ACTION_GROUP (app), "load-uri"), "(bb)", &loaded, &scanned);
	if (loaded) {
		rb_debug ("opening files immediately");
		g_application_open (app, (GFile **)files->pdata, files->len, "");
		g_ptr_array_free (files, TRUE);
	} else {
		rb_debug ("opening files once db is loaded");
		g_signal_connect (app, "action-state-changed::load-uri", G_CALLBACK (load_state_changed_cb), files);
	}

	return TRUE;
}

static void
impl_shutdown (GApplication *app)
{
	RBApplication *rb = RB_APPLICATION (app);

	if (rb->priv->shell != NULL) {
		rb_shell_quit (rb->priv->shell, NULL);
		g_object_unref (rb->priv->shell);
		rb->priv->shell = NULL;
	}

	neon_theme_shutdown ();

	(* G_APPLICATION_CLASS (rb_application_parent_class)->shutdown) (app);
}


static void
impl_finalize (GObject *object)
{
	RBApplication *app = RB_APPLICATION (object);
	
	g_hash_table_destroy (app->priv->shared_menus);
	g_hash_table_destroy (app->priv->plugin_menus);
	rb_file_helpers_shutdown ();
	rb_stock_icons_shutdown ();
	rb_refstring_system_shutdown ();

	G_OBJECT_CLASS (rb_application_parent_class)->finalize (object);
}

static void
impl_dispose (GObject *object)
{
	RBApplication *app = RB_APPLICATION (object);

	g_clear_object (&app->priv->shell);

	G_OBJECT_CLASS (rb_application_parent_class)->dispose (object);
}

static void
impl_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
	/* RBApplication *app = RB_APPLICATION (object); */
	switch (prop_id) {
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
impl_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	RBApplication *app = RB_APPLICATION (object);
	switch (prop_id) {
	case PROP_SHELL:
		g_value_set_object (value, app->priv->shell);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
rb_application_init (RBApplication *app)
{
	app->priv = G_TYPE_INSTANCE_GET_PRIVATE (app,
						 RB_TYPE_APPLICATION,
						 RBApplicationPrivate);
	rb_user_data_dir ();
	rb_refstring_system_init ();

	rb_file_helpers_init ();
	app->priv->shared_menus = g_hash_table_new_full (g_str_hash,
							 g_str_equal,
							 (GDestroyNotify) g_free,
							 (GDestroyNotify) g_object_unref);
	app->priv->plugin_menus = g_hash_table_new_full (g_str_hash,
							 g_str_equal,
							 (GDestroyNotify) g_free,
							 (GDestroyNotify) g_object_unref);

	g_setenv ("PULSE_PROP_media.role", "music", TRUE);
}

static void
rb_application_class_init (RBApplicationClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GApplicationClass *app_class = G_APPLICATION_CLASS (klass);

	object_class->finalize = impl_finalize;
	object_class->dispose = impl_dispose;
	object_class->set_property = impl_set_property;
	object_class->get_property = impl_get_property;

	app_class->open = impl_open;
	app_class->activate = impl_activate;
	app_class->local_command_line = impl_local_command_line;
	app_class->startup = impl_startup;
	app_class->shutdown = impl_shutdown;

	g_object_class_install_property (object_class,
					 PROP_SHELL,
					 g_param_spec_object ("shell",
							      "shell",
							      "RBShell instance",
							      RB_TYPE_SHELL,
							      G_PARAM_READABLE));


	g_type_class_add_private (klass, sizeof (RBApplicationPrivate));
}

/**
 * rb_application_new:
 *
 * Creates the application instance.
 *
 * Return value: application instance
 */
GApplication *
rb_application_new (void)
{
	return G_APPLICATION (g_object_new (RB_TYPE_APPLICATION,
					    "application-id", "org.gnome.Rhythmbox3",
					    "flags", G_APPLICATION_HANDLES_OPEN,
					    NULL));
}

/**
 * rb_application_run:
 * @app: the application instance
 * @argc: arg count
 * @argv: arg values
 *
 * Runs the application
 *
 * Return value: exit code
 */
int
rb_application_run (RBApplication *app, int argc, char **argv)
{
	GOptionContext *context;
	gboolean debug = FALSE;
	char *debug_match = NULL;
	int nargc;
	char **nargv;

	GError *error = NULL;

	g_application_set_default (G_APPLICATION (app));
	app->priv->autostarted = (g_getenv ("DESKTOP_AUTOSTART_ID") != NULL);

	const GOptionEntry options []  = {
		{ "debug",           'd', 0, G_OPTION_ARG_NONE,         &debug,           N_("Enable debug output"), NULL },
		{ "debug-match",     'D', 0, G_OPTION_ARG_STRING,       &debug_match,     N_("Enable debug output matching a specified string"), NULL },
		{ "no-update",	       0, 0, G_OPTION_ARG_NONE,         &app->priv->no_update, N_("Do not update the library with file changes"), NULL },
		{ "no-registration", 'n', 0, G_OPTION_ARG_NONE,         &app->priv->no_registration, N_("Do not register the shell"), NULL },
		{ "dry-run",	       0, 0, G_OPTION_ARG_NONE,         &app->priv->dry_run,         N_("Don't save any data permanently (implies --no-registration)"), NULL },
		{ "disable-plugins",   0, 0, G_OPTION_ARG_NONE,		&app->priv->disable_plugins, N_("Disable loading of plugins"), NULL },
		{ "rhythmdb-file",     0, 0, G_OPTION_ARG_STRING,       &app->priv->rhythmdb_file,   N_("Path for database file to use"), NULL },
		{ "playlists-file",    0, 0, G_OPTION_ARG_STRING,       &app->priv->playlists_file,   N_("Path for playlists file to use"), NULL },
		{ "version",           0, G_OPTION_FLAG_NO_ARG, G_OPTION_ARG_CALLBACK, show_version_cb, N_("Show the version of the program"), NULL },
		{ NULL }
	};

	context = g_option_context_new (NULL);
	g_option_context_add_main_entries (context, options, GETTEXT_PACKAGE);
	g_option_context_add_group (context, gst_init_get_option_group ());
	g_option_context_add_group (context, gtk_get_option_group (TRUE));

	nargc = argc;
	nargv = argv;
	if (g_option_context_parse (context, &nargc, &nargv, &error) == FALSE) {
		g_print (_("%s\nRun '%s --help' to see a full list of available command line options.\n"),
			 error->message, argv[0]);
		g_error_free (error);
		g_option_context_free (context);
		return 1;
	}
	g_option_context_free (context);

	if (!debug && debug_match)
		rb_debug_init_match (debug_match);
	else
		rb_debug_init (debug);

	if (app->priv->no_registration) {
		GApplicationFlags flags;
		g_object_get (app, "flags", &flags, NULL);
		flags |= G_APPLICATION_NON_UNIQUE;
		g_object_set (app, "flags", flags, NULL);
	}

	return g_application_run (G_APPLICATION (app), nargc, nargv);
}

/**
 * rb_application_add_shared_menu:
 * @app: the application instance
 * @name: a name for the menu
 * @menu: #GMenuModel instance
 *
 * Adds a menu model to the set of shared menus
 * available for linking into other menus.
 */
void
rb_application_add_shared_menu (RBApplication *app, const char *name, GMenuModel *menu)
{
	g_assert (menu != NULL);
	g_hash_table_insert (app->priv->shared_menus, g_strdup (name), g_object_ref (menu));
}

/**
 * rb_application_get_shared_menu:
 * @app: the application instance
 * @name: name of menu to return
 *
 * Returns a shared menu instance added with @rb_application_add_shared_menu
 *
 * Return value: (transfer none): menu model instance, or NULL if not found
 */
GMenuModel *
rb_application_get_shared_menu (RBApplication *app, const char *name)
{
	return g_hash_table_lookup (app->priv->shared_menus, name);
}

/**
 * rb_application_get_plugin_menu:
 * @app: the application instance
 * @menu: name of plugin menu to return
 *
 * Returns a plugin menu instance.  Plugin menus are like shared menus except
 * they are created empty on first access, and they consist solely of entries
 * added through @rb_application_add_plugin_item.
 *
 * Return value: (transfer none): plugin menu instance.
 */
GMenuModel *
rb_application_get_plugin_menu (RBApplication *app, const char *menu)
{
	GMenuModel *pmenu;

	pmenu = g_hash_table_lookup (app->priv->plugin_menus, menu);
	if (pmenu == NULL) {
		pmenu = G_MENU_MODEL (g_menu_new ());
		g_object_ref_sink (pmenu);
		g_hash_table_insert (app->priv->plugin_menus, g_strdup (menu), pmenu);
	}

	return pmenu;
}

/**
 * rb_application_add_plugin_menu_item:
 * @app: the application instance
 * @menu: name of the menu to add to
 * @id: id of the item to add (used to remove it, must be unique within the menu)
 * @item: menu item to add
 *
 * Adds an item to a plugin menu.  The id can be used to remove the item.
 */
void
rb_application_add_plugin_menu_item (RBApplication *app, const char *menu, const char *id, GMenuItem *item)
{
	GMenuModel *pmenu;

	pmenu = rb_application_get_plugin_menu (app, menu);
	g_assert (pmenu != NULL);

	g_menu_item_set_attribute (item, "rb-plugin-item-id", "s", id);
	g_menu_append_item (G_MENU (pmenu), item);
}

/**
 * rb_application_remove_plugin_item:
 * @app: the application instance
 * @menu: plugin menu to remove the item from
 * @id: id of the item to remove
 *
 * Removes an item from a plugin menu.
 */
void
rb_application_remove_plugin_menu_item (RBApplication *app, const char *menu, const char *id)
{
	GMenuModel *pmenu;
	int i;

	pmenu = rb_application_get_plugin_menu (app, menu);
	g_assert (pmenu != NULL);

	for (i = 0; i < g_menu_model_get_n_items (pmenu); i++) {
		char *item_id;

		item_id = NULL;
		g_menu_model_get_item_attribute (pmenu, i, "rb-plugin-item-id", "s", &item_id);
		if (g_strcmp0 (item_id, id) == 0) {
			g_menu_remove (G_MENU (pmenu), i);
			g_free (item_id);
			return;
		}
		g_free (item_id);
	}
}



/**
 * rb_application_link_shared_menus:
 * @app: the #RBApplication
 * @menu: a #GMenu to process
 *
 * Processes shared menu links in the given menu.  Menu links take the
 * form of items with "rb-menu-link" or "rb-plugin-menu-link" and "rb-menu-link-type" attributes.
 * "rb-menu-link" specifies the name of a shared menu to link in,
 * "rb-plugin-menu-link" specifies the name of a plugin menu to link in,
 * "rb-menu-link-type" specifies the link type, either "section" or
 * "submenu".  A link item must have "rb-menu-link-type" and one of
 * "rb-menu-link" or "rb-plugin-menu-link".
 */
void
rb_application_link_shared_menus (RBApplication *app, GMenu *menu)
{
	int i;

	g_return_if_fail (menu != NULL);

	for (i = 0; i < g_menu_model_get_n_items (G_MENU_MODEL (menu)); i++) {
		GMenuModel *symlink_menu;
		GMenuLinkIter *iter;
		GMenuModel *link;
		const char *name;
		const char *symlink;

		symlink_menu = NULL;
		symlink = NULL;
		g_menu_model_get_item_attribute (G_MENU_MODEL (menu), i, "rb-menu-link", "s", &symlink);
		if (symlink != NULL) {
			symlink_menu = rb_application_get_shared_menu (app, symlink);
			if (symlink_menu == NULL) {
				g_warning ("can't find target menu for link %s", symlink);
				continue;
			}
		} else {
			g_menu_model_get_item_attribute (G_MENU_MODEL (menu), i, "rb-plugin-menu-link", "s", &symlink);
			if (symlink != NULL) {
				symlink_menu = rb_application_get_plugin_menu (app, symlink);
			}
		}

		iter = g_menu_model_iterate_item_links (G_MENU_MODEL (menu), i);

		if (symlink_menu != NULL) {
			GMenuAttributeIter *attrs;
			const char *attr;
			GVariant *value;
			GMenuItem *item;

			if (g_menu_link_iter_get_next (iter, &name, &link)) {
				/* replace the existing item, since we can't modify it */
				item = g_menu_item_new (NULL, NULL);
				attrs = g_menu_model_iterate_item_attributes (G_MENU_MODEL (menu), i);
				while (g_menu_attribute_iter_get_next (attrs, &attr, &value)) {
					g_menu_item_set_attribute_value (item, attr, value);
					g_variant_unref (value);
				}

				g_menu_item_set_link (item, name, symlink_menu);

				g_menu_remove (menu, i);
				g_menu_insert_item (menu, i, item);

				g_object_unref (link);
			}
		} else {
			/* recurse into submenus and sections */
			while (g_menu_link_iter_get_next (iter, &name, &link)) {
				if (G_IS_MENU (link)) {
					rb_application_link_shared_menus (app, G_MENU (link));
				}
				g_object_unref (link);
			}
		}
		g_object_unref (iter);
	}
}

static void
set_accelerator (RBApplication *app, GMenuModel *model, int item, gboolean enable)
{
	GMenuAttributeIter *iter;
	GVariant *value;
	GVariant *target = NULL;
	const char *key;
	const char *accel = NULL;
	const char *action = NULL;
	char *detailed_action;

	iter = g_menu_model_iterate_item_attributes (model, item);
	while (g_menu_attribute_iter_get_next (iter, &key, &value)) {
		if (g_str_equal (key, "action") && g_variant_is_of_type (value, G_VARIANT_TYPE_STRING))
			action = g_variant_get_string (value, NULL);
		else if (g_str_equal (key, "accel") && g_variant_is_of_type (value, G_VARIANT_TYPE_STRING))
			accel = g_variant_get_string (value, NULL);
		else if (g_str_equal (key, "target"))
			target = g_variant_ref (value);

		g_variant_unref (value);
	}
	g_object_unref (iter);

	if (accel && action) {
		const char *accels[2] = {
			NULL,
			NULL
		};

		if (enable)
			accels[0] = accel;

		detailed_action = g_action_print_detailed_name (action, target);
		gtk_application_set_accels_for_action (GTK_APPLICATION (app), detailed_action, accels);
		g_free (detailed_action);
	}

	if (target)
		g_variant_unref (target);
}

/**
 * rb_application_set_menu_accelerators:
 * @app: the #RBApplication
 * @menu: a #GMenuModel for which to enable or disable accelerators
 * @enable: %TRUE to enable accelerators, %FALSE to disable
 *
 * Enables or disables accelerators for items in @menu.
 */
void
rb_application_set_menu_accelerators (RBApplication *app, GMenuModel *menu, gboolean enable)
{
	int i;

	for (i = 0; i < g_menu_model_get_n_items (menu); i++) {
		GMenuLinkIter *iter;
		GMenuModel *more;
		const char *key;

		set_accelerator (app, menu, i, enable);

		iter = g_menu_model_iterate_item_links (menu, i);
		while (g_menu_link_iter_get_next (iter, &key, &more)) {
			rb_application_set_menu_accelerators (app, more, enable);
			g_object_unref (more);
		}
		g_object_unref (iter);
	}
}

/**
 * rb_application_add_accelerator:
 * @app: the #RBApplication
 * @accel: accelerator string
 * @action: the name of the action to activate
 * @parameter: (nullable): parameter to pass when activating the action, or NULL if
 *   the action does not accept an activation parameter.
 *
 * Like #gtk_application_add_accelerator, except the accelerator only applies
 * if the key was not handled by the focused widget.
 */
void
rb_application_add_accelerator (RBApplication *app, const char *accel, const char *action, GVariant *parameter)
{
	RBApplicationAccel *a = g_new0 (RBApplicationAccel, 1);
	char **bits;

	gtk_accelerator_parse (accel, &a->keyval, &a->mods);
	if (parameter != NULL)
		a->parameter = g_variant_ref (parameter);

	bits = g_strsplit (action, ".", 2);
	a->prefix = bits[0];
	a->action = bits[1];
	g_free (bits);

	app->priv->accelerators = g_list_append (app->priv->accelerators, a);
}

/**
 * rb_application_activate_key:
 * @app: the #RBApplication
 * @event: a #GdkEventKey
 *
 * Attempts to activate an accelerator registered using #rb_application_add_accelerator.
 *
 * Return value: %TRUE if an accelerator was activated
 */
gboolean
rb_application_activate_key (RBApplication *app, GdkEventKey *event)
{
	GList *l;
	GtkWidget *window;
	gboolean ret = FALSE;
	guint event_keyval;
	GdkModifierType event_mods;

	g_object_get (app->priv->shell, "window", &window, NULL);

	event_keyval = gdk_keyval_to_lower (event->keyval);
	event_mods = (gtk_accelerator_get_default_mod_mask () & event->state);

	for (l = app->priv->accelerators; l != NULL; l = l->next) {
		RBApplicationAccel *accel = l->data;
		if (accel->keyval == event_keyval &&
		    accel->mods == event_mods) {
			GActionGroup *group;

			group = gtk_widget_get_action_group (window, accel->prefix);
			if (group == NULL)
				group = G_ACTION_GROUP (app);

			g_action_group_activate_action (group,
							accel->action,
							accel->parameter);
			ret = TRUE;
			break;
		}
	}

	g_object_unref (window);
	return ret;
}
