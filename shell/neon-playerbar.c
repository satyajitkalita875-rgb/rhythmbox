/*
 * neon-playerbar.c - Floating Apple Music style bottom mini-player bar
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"
#include "neon-playerbar.h"
#include "neon-theme.h"

#include <math.h>
#include <glib/gi18n.h>
#include <metadata/rb-ext-db.h>
#include <rhythmdb/rhythmdb-entry.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct _NeonPlayerBar {
	RBShellPlayer *player;
	RhythmDB *db;
	RBExtDB *art_store;
	RBExtDBKey *art_key;
	RhythmDBEntry *entry;
	GdkPixbuf *art_pixbuf;

	NeonPlayerBarOpenNPFunc on_open_np;
	gpointer user_data;

	GtkWidget *outer;
	GtkWidget *card;
	GtkWidget *art_area;
	GtkWidget *title_label;
	GtkWidget *artist_label;
	GtkWidget *play_btn;
	GtkWidget *play_icon_area;
	GtkWidget *lyrics_btn;
	GtkWidget *lyrics_icon_area;
	GtkWidget *expand_btn;
	GtkWidget *expand_icon_area;
	GtkWidget *seek_scale;
	GtkWidget *elapsed_label;
	GtkWidget *remaining_label;
	GtkWidget *vol_icon;
	GtkWidget *vol_scale;

	gboolean is_playing;
	gboolean scrubbing;
	gboolean syncing_volume;
	gint64 position_ms;
	gint64 duration_ms;

	double play_morph_t;
	double play_pulse_t;
	gboolean play_pressed;
	guint tick_id;
	gint64 last_frame_us;

	gulong sig_song_changed;
	gulong sig_playing_changed;
	gulong sig_elapsed_nano;
	gulong sig_volume;
	gulong sig_art_added;
};

static void
draw_rounded_rect_bar (cairo_t *cr, double x, double y, double w, double h, double r)
{
	double rad = CLAMP (r, 0.0, MIN (w, h) * 0.5);
	cairo_new_sub_path (cr);
	cairo_arc (cr, x + w - rad, y + rad, rad, -M_PI / 2.0, 0.0);
	cairo_arc (cr, x + w - rad, y + h - rad, rad, 0.0, M_PI / 2.0);
	cairo_arc (cr, x + rad, y + h - rad, rad, M_PI / 2.0, M_PI);
	cairo_arc (cr, x + rad, y + rad, rad, M_PI, 1.5 * M_PI);
	cairo_close_path (cr);
}

static char *
format_bar_time (gint64 ms, gboolean negative)
{
	gint64 s;
	if (ms < 0)
		ms = 0;
	s = ms / 1000;
	return g_strdup_printf ("%s%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT,
				negative ? "-" : "", s / 60, s % 60);
}

static gboolean
on_mini_art_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	double side = MIN ((double) w, (double) h);
	double x = ((double) w - side) * 0.5;
	double y = ((double) h - side) * 0.5;
	double rad = 8.0;
	gboolean light = neon_theme_is_light ();

	if (side <= 4.0)
		return FALSE;

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);

	cairo_save (cr);
	draw_rounded_rect_bar (cr, x, y, side, side, rad);
	cairo_clip (cr);

	if (bar->art_pixbuf != NULL) {
		int pw = gdk_pixbuf_get_width (bar->art_pixbuf);
		int ph = gdk_pixbuf_get_height (bar->art_pixbuf);
		double sc = MAX (side / (double) pw, side / (double) ph);
		double dx = x + (side - (double) pw * sc) * 0.5;
		double dy = y + (side - (double) ph * sc) * 0.5;
		cairo_translate (cr, dx, dy);
		cairo_scale (cr, sc, sc);
		gdk_cairo_set_source_pixbuf (cr, bar->art_pixbuf, 0, 0);
		cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_GOOD);
		cairo_paint (cr);
	} else {
		if (light)
			cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.065);
		else
			cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.09);
		cairo_paint (cr);

		{
			GtkIconTheme *theme = gtk_icon_theme_get_default ();
			g_autoptr (GdkPixbuf) icon = gtk_icon_theme_load_icon (theme,
									       "audio-x-generic-symbolic",
									       20,
									       GTK_ICON_LOOKUP_FORCE_SYMBOLIC,
									       NULL);
			if (icon != NULL) {
				cairo_surface_t *isurf = gdk_cairo_surface_create_from_pixbuf (icon, 1, NULL);
				double ix = x + (side - (double) gdk_pixbuf_get_width (icon)) * 0.5;
				double iy = y + (side - (double) gdk_pixbuf_get_height (icon)) * 0.5;
				if (light)
					cairo_set_source_rgba (cr, 0.11, 0.11, 0.12, 0.48);
				else
					cairo_set_source_rgba (cr, 0.96, 0.96, 0.98, 0.54);
				cairo_mask_surface (cr, isurf, ix, iy);
				cairo_surface_destroy (isurf);
			}
		}
	}
	cairo_restore (cr);

	draw_rounded_rect_bar (cr, x + 0.5, y + 0.5, side - 1.0, side - 1.0, rad);
	cairo_set_line_width (cr, 1.0);
	if (light)
		cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.09);
	else
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.12);
	cairo_stroke (cr);

	return FALSE;
}

static void
on_bar_art_received (RBExtDBKey *key, RBExtDBKey *store_key, const char *filename, GValue *data, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	GdkPixbuf *pixbuf = NULL;

	if (bar->entry == NULL)
		return;
	if (!rhythmdb_entry_matches_ext_db_key (bar->db, bar->entry, store_key))
		return;

	if (data != NULL && G_VALUE_HOLDS (data, GDK_TYPE_PIXBUF))
		pixbuf = GDK_PIXBUF (g_value_get_object (data));

	g_clear_object (&bar->art_pixbuf);
	if (pixbuf != NULL)
		bar->art_pixbuf = g_object_ref (pixbuf);

	if (bar->art_area != NULL)
		gtk_widget_queue_draw (bar->art_area);
}

static void
on_bar_art_added (RBExtDB *db, RBExtDBKey *key, const char *filename, GValue *data, gpointer user_data)
{
	on_bar_art_received (key, key, filename, data, user_data);
}

static gboolean
on_bar_frame_tick (GtkWidget *widget, GdkFrameClock *frame_clock, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	gint64 now_us = gdk_frame_clock_get_frame_time (frame_clock);
	double dt;
	double target_morph = bar->is_playing ? 1.0 : 0.0;
	gboolean still_anim = FALSE;

	if (!gtk_widget_get_mapped (bar->outer)) {
		bar->tick_id = 0;
		return G_SOURCE_REMOVE;
	}

	dt = (bar->last_frame_us > 0) ? (double) (now_us - bar->last_frame_us) / 1000000.0 : 0.0166;
	dt = CLAMP (dt, 0.004, 0.05);
	bar->last_frame_us = now_us;

	if (fabs (bar->play_morph_t - target_morph) > 0.004) {
		double k = 1.0 - exp (-dt * 18.0);
		bar->play_morph_t += (target_morph - bar->play_morph_t) * k;
		still_anim = TRUE;
	} else {
		bar->play_morph_t = target_morph;
	}

	if (bar->play_pulse_t < 0.999) {
		bar->play_pulse_t = MIN (1.0, bar->play_pulse_t + dt / 0.20);
		still_anim = TRUE;
	}

	if (bar->play_icon_area != NULL)
		gtk_widget_queue_draw (bar->play_icon_area);

	if (!still_anim) {
		bar->tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void
ensure_bar_tick (NeonPlayerBar *bar)
{
	if (bar->outer == NULL || !gtk_widget_get_mapped (bar->outer))
		return;
	if (bar->tick_id == 0) {
		bar->last_frame_us = 0;
		bar->tick_id = gtk_widget_add_tick_callback (bar->outer, on_bar_frame_tick, bar, NULL);
	}
}

static gboolean
on_bar_play_icon_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	double cx = (double) w * 0.5;
	double cy = (double) h * 0.5;
	double sz = 16.5;
	double t = CLAMP (bar->play_pulse_t, 0.0, 1.0);
	double morph = CLAMP (bar->play_morph_t, 0.0, 1.0);
	double scale = 1.0;

	if (w <= 4 || h <= 4)
		return FALSE;

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);

	if (t < 0.999) {
		double dip = -0.12 * sin (t * M_PI);
		double rebound = 0.04 * sin (t * 2.0 * M_PI) * (1.0 - t);
		scale = 1.0 + dip + rebound;
	}
	if (bar->play_pressed)
		scale *= 0.90;

	if (morph < 0.995) {
		double a = 1.0 - morph;
		double s = scale * (0.78 + 0.22 * a);
		double r = sz * 0.48;
		double ox = sz * 0.07;
		cairo_save (cr);
		cairo_translate (cr, cx, cy);
		cairo_rotate (cr, -0.18 * morph);
		cairo_scale (cr, s, s);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, a);
		cairo_new_sub_path (cr);
		cairo_move_to (cr, ox - r * 0.78, -r * 0.90);
		cairo_line_to (cr, ox + r * 0.92, 0.0);
		cairo_line_to (cr, ox - r * 0.78, r * 0.90);
		cairo_close_path (cr);
		cairo_fill_preserve (cr);
		cairo_set_line_width (cr, 1.4);
		cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
		cairo_stroke (cr);
		cairo_restore (cr);
	}

	if (morph > 0.005) {
		double a = morph;
		double s = scale * (0.78 + 0.22 * a);
		double bw = sz * 0.26;
		double bh = sz * 0.80;
		double gap = sz * 0.22;
		double rad = bw * 0.36;
		cairo_save (cr);
		cairo_translate (cr, cx, cy);
		cairo_rotate (cr, 0.18 * (1.0 - morph));
		cairo_scale (cr, s, s);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, a);
		draw_rounded_rect_bar (cr, -gap * 0.5 - bw, -bh * 0.5, bw, bh, rad);
		cairo_fill (cr);
		draw_rounded_rect_bar (cr, gap * 0.5, -bh * 0.5, bw, bh, rad);
		cairo_fill (cr);
		cairo_restore (cr);
	}
	return FALSE;
}

static gboolean
on_bar_play_press (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	if (event->button == 1) {
		bar->play_pressed = TRUE;
		if (bar->play_icon_area != NULL)
			gtk_widget_queue_draw (bar->play_icon_area);
	}
	return FALSE;
}

static gboolean
on_bar_play_release (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	if (bar->play_pressed) {
		bar->play_pressed = FALSE;
		bar->play_pulse_t = 0.0;
		ensure_bar_tick (bar);
	}
	return FALSE;
}

static void
on_bar_play_clicked (GtkButton *btn, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	bar->play_pressed = FALSE;
	bar->play_pulse_t = 0.0;
	ensure_bar_tick (bar);
}

static gboolean
on_bar_expand_icon_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	gboolean light = neon_theme_is_light ();
	GtkStateFlags flags = (bar->expand_btn != NULL)
		? gtk_widget_get_state_flags (bar->expand_btn) : GTK_STATE_FLAG_NORMAL;
	gboolean hover = (flags & GTK_STATE_FLAG_PRELIGHT) != 0;
	gboolean active = (flags & GTK_STATE_FLAG_ACTIVE) != 0;
	double cx = (double) w * 0.5;
	double cy = (double) h * 0.5;
	double s = active ? 4.4 : (hover ? 5.2 : 4.7);
	double head = 3.2;

	if (w <= 4 || h <= 4)
		return FALSE;

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);
	if (hover || active) {
		NeonSidebarColors sc;
		neon_theme_get_sidebar_colors (&sc);
		cairo_set_source_rgba (cr, sc.accent.red, sc.accent.green, sc.accent.blue, 0.98);
	} else if (light) {
		cairo_set_source_rgba (cr, 0.11, 0.11, 0.13, 0.80);
	} else {
		cairo_set_source_rgba (cr, 0.96, 0.96, 0.98, 0.86);
	}

	cairo_set_line_width (cr, 1.75);
	cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

	/* Top-right expand arrow */
	cairo_move_to (cr, cx + s - head, cy - s);
	cairo_line_to (cr, cx + s, cy - s);
	cairo_line_to (cr, cx + s, cy - s + head);
	cairo_move_to (cr, cx + 1.2, cy - 1.2);
	cairo_line_to (cr, cx + s - 0.3, cy - s + 0.3);
	cairo_stroke (cr);

	/* Bottom-left expand arrow */
	cairo_move_to (cr, cx - s + head, cy + s);
	cairo_line_to (cr, cx - s, cy + s);
	cairo_line_to (cr, cx - s, cy + s - head);
	cairo_move_to (cr, cx - 1.2, cy + 1.2);
	cairo_line_to (cr, cx - s + 0.3, cy + s - 0.3);
	cairo_stroke (cr);

	return FALSE;
}

static gboolean
on_bar_lyrics_icon_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	gboolean light = neon_theme_is_light ();
	gboolean hover = (bar->lyrics_btn != NULL &&
			  (gtk_widget_get_state_flags (bar->lyrics_btn) & GTK_STATE_FLAG_PRELIGHT) != 0);
	double bw = 16.0;
	double bh = 12.6;
	double bx = ((double) w - bw) * 0.5;
	double by = ((double) h - (bh + 2.8)) * 0.5;
	double rad = 3.0;
	double qy = by + bh * 0.49;
	double qx[2];
	int i;

	if (w <= 4 || h <= 4)
		return FALSE;

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);
	if (light)
		cairo_set_source_rgba (cr, 0.11, 0.11, 0.12, hover ? 0.96 : 0.72);
	else
		cairo_set_source_rgba (cr, 0.96, 0.96, 0.98, hover ? 0.98 : 0.76);

	cairo_new_sub_path (cr);
	cairo_arc (cr, bx + bw - rad, by + rad, rad, -M_PI * 0.5, 0.0);
	cairo_arc (cr, bx + bw - rad, by + bh - rad, rad, 0.0, M_PI * 0.5);
	cairo_line_to (cr, bx + bw * 0.47, by + bh);
	cairo_line_to (cr, bx + bw * 0.19, by + bh + 2.9);
	cairo_line_to (cr, bx + bw * 0.21, by + bh);
	cairo_arc (cr, bx + rad, by + bh - rad, rad, M_PI * 0.5, M_PI);
	cairo_arc (cr, bx + rad, by + rad, rad, M_PI, M_PI * 1.5);
	cairo_close_path (cr);
	cairo_set_line_width (cr, 1.45);
	cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
	cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
	cairo_stroke (cr);

	qx[0] = bx + bw * 0.355;
	qx[1] = bx + bw * 0.645;
	for (i = 0; i < 2; i++) {
		draw_rounded_rect_bar (cr, qx[i] - 1.15, qy - 1.95, 2.3, 2.25, 0.7);
		cairo_fill (cr);
		cairo_set_line_width (cr, 1.1);
		cairo_move_to (cr, qx[i] + 0.72, qy + 0.05);
		cairo_curve_to (cr, qx[i] + 0.75, qy + 1.35, qx[i] + 0.10, qy + 2.05, qx[i] - 0.75, qy + 2.20);
		cairo_stroke (cr);
	}
	return FALSE;
}

static void
sync_bar_play_btn (NeonPlayerBar *bar)
{
	if (bar->play_btn == NULL)
		return;
	gtk_widget_set_tooltip_text (bar->play_btn,
				     bar->is_playing ? _("Pause playback") : _("Play current track"));
	if (!gtk_widget_get_mapped (bar->outer))
		bar->play_morph_t = bar->is_playing ? 1.0 : 0.0;
	if (bar->play_icon_area != NULL)
		gtk_widget_queue_draw (bar->play_icon_area);
}

static void
sync_bar_time (NeonPlayerBar *bar)
{
	g_autofree char *el_str = NULL;
	g_autofree char *rem_str = NULL;

	if (bar->duration_ms > 0) {
		gint64 rem = MAX (0, bar->duration_ms - bar->position_ms);
		el_str = format_bar_time (bar->position_ms, FALSE);
		rem_str = format_bar_time (rem, TRUE);
		if (!bar->scrubbing && bar->seek_scale != NULL) {
			gtk_widget_set_sensitive (bar->seek_scale, TRUE);
			gtk_range_set_range (GTK_RANGE (bar->seek_scale), 0.0, (double) bar->duration_ms / 1000.0);
			gtk_range_set_value (GTK_RANGE (bar->seek_scale), (double) bar->position_ms / 1000.0);
		}
	} else {
		el_str = g_strdup ("0:00");
		rem_str = g_strdup ("-0:00");
		if (!bar->scrubbing && bar->seek_scale != NULL) {
			gtk_widget_set_sensitive (bar->seek_scale, FALSE);
			gtk_range_set_range (GTK_RANGE (bar->seek_scale), 0.0, 1.0);
			gtk_range_set_value (GTK_RANGE (bar->seek_scale), 0.0);
		}
	}

	gtk_label_set_text (GTK_LABEL (bar->elapsed_label), el_str);
	gtk_label_set_text (GTK_LABEL (bar->remaining_label), rem_str);
}

static void
sync_bar_entry (NeonPlayerBar *bar, RhythmDBEntry *entry)
{
	if (bar->entry != NULL) {
		rhythmdb_entry_unref (bar->entry);
		bar->entry = NULL;
	}
	if (entry != NULL)
		bar->entry = rhythmdb_entry_ref (entry);

	bar->position_ms = 0;

	if (bar->entry != NULL) {
		const char *title = rhythmdb_entry_get_string (bar->entry, RHYTHMDB_PROP_TITLE);
		const char *artist = rhythmdb_entry_get_string (bar->entry, RHYTHMDB_PROP_ARTIST);
		const char *album = rhythmdb_entry_get_string (bar->entry, RHYTHMDB_PROP_ALBUM);
		g_autofree char *sub = NULL;
		RBExtDBKey *key;

		bar->duration_ms = (gint64) rhythmdb_entry_get_ulong (bar->entry, RHYTHMDB_PROP_DURATION) * 1000;
		gtk_label_set_text (GTK_LABEL (bar->title_label),
				    (title != NULL && *title != '\0') ? title : _("Unknown Track"));

		if (artist != NULL && *artist != '\0' && album != NULL && *album != '\0')
			sub = g_strdup_printf ("%s · %s", artist, album);
		else if (artist != NULL && *artist != '\0')
			sub = g_strdup (artist);
		else if (album != NULL && *album != '\0')
			sub = g_strdup (album);
		else
			sub = g_strdup ("");
		gtk_label_set_text (GTK_LABEL (bar->artist_label), sub);

		g_clear_object (&bar->art_pixbuf);
		key = rhythmdb_entry_create_ext_db_key (bar->entry, RHYTHMDB_PROP_ALBUM);
		if (bar->art_key != NULL)
			rb_ext_db_key_free (bar->art_key);
		bar->art_key = rb_ext_db_key_copy (key);
		rb_ext_db_request (bar->art_store, key,
				   (RBExtDBRequestCallback) on_bar_art_received,
				   bar, NULL);
		rb_ext_db_key_free (key);
	} else {
		bar->duration_ms = 0;
		gtk_label_set_text (GTK_LABEL (bar->title_label), _("Not Playing"));
		gtk_label_set_text (GTK_LABEL (bar->artist_label), _("NEON Music"));
		g_clear_object (&bar->art_pixbuf);
	}

	sync_bar_time (bar);
	if (bar->art_area != NULL)
		gtk_widget_queue_draw (bar->art_area);
}

static void
on_bar_song_changed (RBShellPlayer *player, RhythmDBEntry *entry, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	sync_bar_entry (bar, entry);
}

static void
on_bar_playing_changed (RBShellPlayer *player, gboolean playing, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	gboolean changed = (bar->is_playing != playing);
	bar->is_playing = playing;
	if (changed)
		bar->play_pulse_t = 0.0;
	sync_bar_play_btn (bar);
	ensure_bar_tick (bar);
}

static void
on_bar_elapsed_nano (RBShellPlayer *player, gint64 elapsed_ns, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	if (elapsed_ns < 0)
		return;
	bar->position_ms = elapsed_ns / 1000000;
	sync_bar_time (bar);
}

static void
update_vol_icon (NeonPlayerBar *bar, double vol)
{
	const char *name;
	if (vol <= 0.01)
		name = "audio-volume-muted-symbolic";
	else if (vol < 0.35)
		name = "audio-volume-low-symbolic";
	else if (vol < 0.72)
		name = "audio-volume-medium-symbolic";
	else
		name = "audio-volume-high-symbolic";
	gtk_image_set_from_icon_name (GTK_IMAGE (bar->vol_icon), name, GTK_ICON_SIZE_MENU);
}

static void
on_bar_player_vol (RBShellPlayer *player, GParamSpec *pspec, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	double vol = 1.0;
	if (bar->syncing_volume || bar->vol_scale == NULL)
		return;
	if (rb_shell_player_get_volume (player, &vol, NULL)) {
		bar->syncing_volume = TRUE;
		gtk_range_set_value (GTK_RANGE (bar->vol_scale), CLAMP (vol, 0.0, 1.0));
		update_vol_icon (bar, vol);
		bar->syncing_volume = FALSE;
	}
}

static void
on_bar_vol_changed (GtkRange *range, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	double vol;
	if (bar->syncing_volume)
		return;
	vol = gtk_range_get_value (range);
	bar->syncing_volume = TRUE;
	rb_shell_player_set_volume (bar->player, vol, NULL);
	update_vol_icon (bar, vol);
	bar->syncing_volume = FALSE;
}

static gboolean
on_bar_seek_press (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	bar->scrubbing = TRUE;
	return FALSE;
}

static gboolean
on_bar_seek_release (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	double val = gtk_range_get_value (GTK_RANGE (widget));
	bar->scrubbing = FALSE;
	if (bar->entry != NULL && bar->duration_ms > 0) {
		rb_shell_player_set_playing_time (bar->player, (guint) MAX (0.0, val), NULL);
		bar->position_ms = (gint64) (val * 1000.0);
		sync_bar_time (bar);
	}
	return FALSE;
}

static void
on_open_nowplaying_clicked (GtkButton *btn, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	if (bar->on_open_np != NULL)
		bar->on_open_np (FALSE, bar->user_data);
}

static void
on_open_lyrics_clicked (GtkButton *btn, gpointer user_data)
{
	NeonPlayerBar *bar = (NeonPlayerBar *) user_data;
	if (bar->on_open_np != NULL)
		bar->on_open_np (TRUE, bar->user_data);
}

static GtkWidget *
make_bar_icon_btn (const char *icon_name,
		   const char *tooltip,
		   const char *action_name,
		   gboolean    is_toggle,
		   const char *extra_class)
{
	GtkWidget *btn = is_toggle ? gtk_toggle_button_new () : gtk_button_new ();
	GtkWidget *img = gtk_image_new_from_icon_name (icon_name, GTK_ICON_SIZE_MENU);
	gtk_button_set_image (GTK_BUTTON (btn), img);
	gtk_button_set_always_show_image (GTK_BUTTON (btn), TRUE);
	gtk_button_set_focus_on_click (GTK_BUTTON (btn), FALSE);
	gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (btn), "neon-bar-btn");
	if (extra_class != NULL)
		gtk_style_context_add_class (gtk_widget_get_style_context (btn), extra_class);
	if (tooltip != NULL)
		gtk_widget_set_tooltip_text (btn, tooltip);
	if (action_name != NULL)
		gtk_actionable_set_action_name (GTK_ACTIONABLE (btn), action_name);
	return btn;
}

NeonPlayerBar *
neon_playerbar_new (RBShellPlayer           *player,
		    RhythmDB                *db,
		    NeonPlayerBarOpenNPFunc  on_open_np,
		    gpointer                 user_data)
{
	NeonPlayerBar *bar;
	GtkWidget *left_btn;
	GtkWidget *left_box;
	GtkWidget *meta_vbox;
	GtkWidget *center_vbox;
	GtkWidget *transport_row;
	GtkWidget *shuffle_btn;
	GtkWidget *prev_btn;
	GtkWidget *next_btn;
	GtkWidget *repeat_btn;
	GtkWidget *seek_row;
	GtkWidget *right_box;
	GtkWidget *queue_btn;
	RhythmDBEntry *cur_entry;
	gboolean playing = FALSE;
	double vol = 1.0;

	bar = g_new0 (NeonPlayerBar, 1);
	bar->player = g_object_ref (player);
	bar->db = g_object_ref (db);
	bar->on_open_np = on_open_np;
	bar->user_data = user_data;
	bar->play_pulse_t = 1.0;

	bar->art_store = rb_ext_db_new ("album-art");
	bar->sig_art_added = g_signal_connect (bar->art_store, "added",
					       G_CALLBACK (on_bar_art_added), bar);

	bar->outer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->outer), "neon-playerbar-wrap");

	bar->card = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 16);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->card), "neon-playerbar-card");
	gtk_widget_set_hexpand (bar->card, TRUE);
	gtk_box_pack_start (GTK_BOX (bar->outer), bar->card, TRUE, TRUE, 0);

	/* Left: clickable Track Info + Rounded Artwork -> opens Now Playing */
	left_btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (left_btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (left_btn), FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (left_btn), "neon-bar-track-btn");
	gtk_widget_set_tooltip_text (left_btn, _("Open Now Playing"));
	gtk_widget_set_size_request (left_btn, 240, -1);
	g_signal_connect (left_btn, "clicked", G_CALLBACK (on_open_nowplaying_clicked), bar);

	left_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
	bar->art_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (bar->art_area, 48, 48);
	gtk_widget_set_valign (bar->art_area, GTK_ALIGN_CENTER);
	g_signal_connect (bar->art_area, "draw", G_CALLBACK (on_mini_art_draw), bar);
	gtk_box_pack_start (GTK_BOX (left_box), bar->art_area, FALSE, FALSE, 0);

	meta_vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
	gtk_widget_set_valign (meta_vbox, GTK_ALIGN_CENTER);
	bar->title_label = gtk_label_new (_("Not Playing"));
	gtk_label_set_xalign (GTK_LABEL (bar->title_label), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (bar->title_label), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars (GTK_LABEL (bar->title_label), 24);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->title_label), "neon-bar-title");

	bar->artist_label = gtk_label_new (_("NEON Music"));
	gtk_label_set_xalign (GTK_LABEL (bar->artist_label), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (bar->artist_label), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars (GTK_LABEL (bar->artist_label), 24);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->artist_label), "neon-bar-artist");

	gtk_box_pack_start (GTK_BOX (meta_vbox), bar->title_label, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (meta_vbox), bar->artist_label, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (left_box), meta_vbox, TRUE, TRUE, 0);
	gtk_container_add (GTK_CONTAINER (left_btn), left_box);

	gtk_box_pack_start (GTK_BOX (bar->card), left_btn, FALSE, FALSE, 0);

	/* Center: Transport + Slim Seek Scrubber */
	center_vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_hexpand (center_vbox, TRUE);
	gtk_widget_set_valign (center_vbox, GTK_ALIGN_CENTER);

	transport_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_halign (transport_row, GTK_ALIGN_CENTER);

	shuffle_btn = make_bar_icon_btn ("media-playlist-shuffle-symbolic", _("Shuffle"),
					 "app.play-shuffle", TRUE, "neon-mode-btn");
	gtk_actionable_set_action_target_value (GTK_ACTIONABLE (shuffle_btn), g_variant_new_boolean (TRUE));

	prev_btn = make_bar_icon_btn ("media-skip-backward-symbolic", _("Previous Track"),
				      "app.play-previous", FALSE, NULL);

	bar->play_btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (bar->play_btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (bar->play_btn), FALSE);
	gtk_widget_set_valign (bar->play_btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->play_btn), "neon-bar-btn");
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->play_btn), "neon-play-btn");
	gtk_widget_set_tooltip_text (bar->play_btn, _("Play / Pause"));
	gtk_actionable_set_action_name (GTK_ACTIONABLE (bar->play_btn), "app.play");
	bar->play_icon_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (bar->play_icon_area, 26, 26);
	g_signal_connect (bar->play_icon_area, "draw", G_CALLBACK (on_bar_play_icon_draw), bar);
	gtk_container_add (GTK_CONTAINER (bar->play_btn), bar->play_icon_area);
	g_signal_connect (bar->play_btn, "button-press-event", G_CALLBACK (on_bar_play_press), bar);
	g_signal_connect (bar->play_btn, "button-release-event", G_CALLBACK (on_bar_play_release), bar);
	g_signal_connect (bar->play_btn, "clicked", G_CALLBACK (on_bar_play_clicked), bar);

	next_btn = make_bar_icon_btn ("media-skip-forward-symbolic", _("Next Track"),
				      "app.play-next", FALSE, NULL);

	repeat_btn = make_bar_icon_btn ("media-playlist-repeat-symbolic", _("Repeat"),
					"app.play-repeat", TRUE, "neon-mode-btn");
	gtk_actionable_set_action_target_value (GTK_ACTIONABLE (repeat_btn), g_variant_new_boolean (TRUE));

	gtk_box_pack_start (GTK_BOX (transport_row), shuffle_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), prev_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), bar->play_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), next_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), repeat_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (center_vbox), transport_row, FALSE, FALSE, 0);

	seek_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_hexpand (seek_row, TRUE);
	bar->elapsed_label = gtk_label_new ("0:00");
	bar->remaining_label = gtk_label_new ("-0:00");
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->elapsed_label), "neon-bar-time");
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->remaining_label), "neon-bar-time");

	bar->seek_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 1.0);
	gtk_scale_set_draw_value (GTK_SCALE (bar->seek_scale), FALSE);
	gtk_widget_set_can_focus (bar->seek_scale, FALSE);
	gtk_widget_set_hexpand (bar->seek_scale, TRUE);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->seek_scale), "neon-seek-scale");
	g_signal_connect (bar->seek_scale, "button-press-event", G_CALLBACK (on_bar_seek_press), bar);
	g_signal_connect (bar->seek_scale, "button-release-event", G_CALLBACK (on_bar_seek_release), bar);

	gtk_box_pack_start (GTK_BOX (seek_row), bar->elapsed_label, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (seek_row), bar->seek_scale, TRUE, TRUE, 0);
	gtk_box_pack_start (GTK_BOX (seek_row), bar->remaining_label, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (center_vbox), seek_row, FALSE, FALSE, 0);

	gtk_box_pack_start (GTK_BOX (bar->card), center_vbox, TRUE, TRUE, 0);

	/* Right: Lyrics, Queue, Inline Volume, Expand Now Playing */
	right_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_valign (right_box, GTK_ALIGN_CENTER);

	bar->lyrics_btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (bar->lyrics_btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (bar->lyrics_btn), FALSE);
	gtk_widget_set_valign (bar->lyrics_btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->lyrics_btn), "neon-bar-btn");
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->lyrics_btn), "neon-lyrics-trigger-btn");
	gtk_widget_set_tooltip_text (bar->lyrics_btn, _("Synced Lyrics — open live time-synced lyrics (Ctrl+L)"));
	bar->lyrics_icon_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (bar->lyrics_icon_area, 22, 22);
	g_signal_connect (bar->lyrics_icon_area, "draw", G_CALLBACK (on_bar_lyrics_icon_draw), bar);
	gtk_container_add (GTK_CONTAINER (bar->lyrics_btn), bar->lyrics_icon_area);
	g_signal_connect (bar->lyrics_btn, "clicked", G_CALLBACK (on_open_lyrics_clicked), bar);

	queue_btn = make_bar_icon_btn ("view-list-symbolic", _("Play Queue — toggle sidebar queue (Ctrl+K)"),
				       "win.queue-as-sidebar", TRUE, NULL);

	bar->vol_icon = gtk_image_new_from_icon_name ("audio-volume-high-symbolic", GTK_ICON_SIZE_MENU);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->vol_icon), "neon-bar-vol-icon");

	bar->vol_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 0.02);
	gtk_scale_set_draw_value (GTK_SCALE (bar->vol_scale), FALSE);
	gtk_widget_set_can_focus (bar->vol_scale, FALSE);
	gtk_widget_set_size_request (bar->vol_scale, 76, -1);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->vol_scale), "neon-bar-vol-scale");
	if (rb_shell_player_get_volume (player, &vol, NULL)) {
		bar->syncing_volume = TRUE;
		gtk_range_set_value (GTK_RANGE (bar->vol_scale), CLAMP (vol, 0.0, 1.0));
		update_vol_icon (bar, vol);
		bar->syncing_volume = FALSE;
	}
	g_signal_connect (bar->vol_scale, "value-changed", G_CALLBACK (on_bar_vol_changed), bar);

	bar->expand_btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (bar->expand_btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (bar->expand_btn), FALSE);
	gtk_widget_set_valign (bar->expand_btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (bar->expand_btn), "neon-bar-expand-btn");
	gtk_widget_set_tooltip_text (bar->expand_btn, _("Now Playing View — expand full player & album art"));
	bar->expand_icon_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (bar->expand_icon_area, 20, 20);
	g_signal_connect (bar->expand_icon_area, "draw", G_CALLBACK (on_bar_expand_icon_draw), bar);
	gtk_container_add (GTK_CONTAINER (bar->expand_btn), bar->expand_icon_area);
	g_signal_connect (bar->expand_btn, "clicked", G_CALLBACK (on_open_nowplaying_clicked), bar);

	gtk_box_pack_start (GTK_BOX (right_box), bar->lyrics_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (right_box), queue_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (right_box), bar->vol_icon, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (right_box), bar->vol_scale, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (right_box), bar->expand_btn, FALSE, FALSE, 0);

	gtk_box_pack_end (GTK_BOX (bar->card), right_box, FALSE, FALSE, 0);

	/* Connect player signals */
	bar->sig_song_changed = g_signal_connect (player, "playing-song-changed",
						  G_CALLBACK (on_bar_song_changed), bar);
	bar->sig_playing_changed = g_signal_connect (player, "playing-changed",
						     G_CALLBACK (on_bar_playing_changed), bar);
	bar->sig_elapsed_nano = g_signal_connect (player, "elapsed-nano-changed",
						  G_CALLBACK (on_bar_elapsed_nano), bar);
	bar->sig_volume = g_signal_connect (player, "notify::volume",
					    G_CALLBACK (on_bar_player_vol), bar);

	if (rb_shell_player_get_playing (player, &playing, NULL))
		bar->is_playing = playing;
	bar->play_morph_t = bar->is_playing ? 1.0 : 0.0;
	sync_bar_play_btn (bar);

	cur_entry = rb_shell_player_get_playing_entry (player);
	if (cur_entry != NULL) {
		sync_bar_entry (bar, cur_entry);
		rhythmdb_entry_unref (cur_entry);
	}

	gtk_widget_show_all (bar->outer);
	return bar;
}

GtkWidget *
neon_playerbar_get_widget (NeonPlayerBar *bar)
{
	return (bar != NULL) ? bar->outer : NULL;
}

void
neon_playerbar_destroy (NeonPlayerBar *bar)
{
	if (bar == NULL)
		return;
	if (bar->tick_id != 0 && bar->outer != NULL) {
		gtk_widget_remove_tick_callback (bar->outer, bar->tick_id);
		bar->tick_id = 0;
	}
	if (bar->player != NULL) {
		if (bar->sig_song_changed) g_signal_handler_disconnect (bar->player, bar->sig_song_changed);
		if (bar->sig_playing_changed) g_signal_handler_disconnect (bar->player, bar->sig_playing_changed);
		if (bar->sig_elapsed_nano) g_signal_handler_disconnect (bar->player, bar->sig_elapsed_nano);
		if (bar->sig_volume) g_signal_handler_disconnect (bar->player, bar->sig_volume);
		g_clear_object (&bar->player);
	}
	if (bar->art_store != NULL) {
		if (bar->sig_art_added) g_signal_handler_disconnect (bar->art_store, bar->sig_art_added);
		rb_ext_db_cancel_requests (bar->art_store, (RBExtDBRequestCallback) on_bar_art_received, bar);
		g_clear_object (&bar->art_store);
	}
	if (bar->art_key != NULL) {
		rb_ext_db_key_free (bar->art_key);
		bar->art_key = NULL;
	}
	if (bar->entry != NULL) {
		rhythmdb_entry_unref (bar->entry);
		bar->entry = NULL;
	}
	g_clear_object (&bar->db);
	g_clear_object (&bar->art_pixbuf);
	g_free (bar);
}
