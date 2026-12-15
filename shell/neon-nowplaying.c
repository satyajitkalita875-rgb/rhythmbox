/*
 * neon-nowplaying.c - Unified Apple Music Now Playing, Queue & Blurred-Depth Synced Lyrics
 *
 * Matches Apple Music's iconic vertical Now Playing experience:
 *  - Frameless ambient blurred album-art backdrop (cached per track/size -> <0.2ms blit)
 *  - Centered vertical column with 3 seamless modes inside a single unified stage:
 *      1. Art Focus (large rounded hero cover + bold title/artist)
 *      2. Queue (compact track header, "Playing from ...", Now Playing row,
 *                scrollable Queue with real 40x40 rounded cover thumbnails)
 *      3. Synced Lyrics (compact track header, 60fps Cairo/Pango kinetic lyrics
 *                        with cached A8 soft-blur masks on inactive lines & crisp
 *                        white active focus, click-to-seek, smooth emergence)
 *  - Persistent bottom playback deck: live 1-line lyric preview / source caption,
 *    full-width seek bar + codec quality badge, spacious transport controls,
 *    volume slider, and bottom Lyrics / Shuffle-Repeat / Queue icon dock.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"
#include "neon-nowplaying.h"
#include "neon-lyrics.h"
#include "neon-theme.h"

#include <math.h>
#include <string.h>
#include <glib/gi18n.h>
#include <metadata/rb-ext-db.h>
#include <rhythmdb/rhythmdb-entry.h>
#include <rhythmdb/rhythmdb-query-model.h>
#include <sources/rb-source.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef enum {
	NP_MODE_ART = 0,
	NP_MODE_LYRICS,
	NP_MODE_QUEUE
} NeonNPMode;

typedef struct {
	double r;
	double g;
	double b;
} NeonRGB;

typedef struct {
	double           y;
	double           height;
	double           anim_opacity;
	double           anim_focus;   /* 0.0 = soft-blurred inactive, 1.0 = razor-sharp active */
	PangoLayout     *layout;
	cairo_surface_t *blur_mask;    /* Pre-blurred A8 alpha mask for 60fps Apple Music depth */
	int              mask_pad;
} LyricLineLayout;

typedef struct {
	NeonNowPlaying  *np;
	RhythmDBEntry   *entry;
	RBSource        *source;
	GtkWidget       *art_area;
	cairo_surface_t *cached_surf;
	gboolean         art_requested;
	gboolean         alive;
} QueueRowCtx;

struct _NeonNowPlaying {
	RBShellPlayer *player;
	RhythmDB *db;
	GtkWindow *window;
	RBExtDB *art_store;
	RBExtDBKey *art_key;

	NeonNowPlayingCloseFunc on_close;
	gpointer close_data;

	/* Root & top chrome */
	GtkWidget *root;              /* GtkEventBox painting cached ambient backdrop */
	GtkWidget *top_bar;
	GtkWidget *wc_left_box;
	GtkWidget *wc_right_box;
	GtkWidget *grab_zone;
	GtkWidget *grab_pill;
	gboolean grab_hovered;
	gboolean grab_dragging;
	double grab_start_y_root;
	double grab_last_y_root;
	gint64 grab_last_time;
	double grab_velocity_y;
	gboolean sheet_rounded;
	NeonNowPlayingSheetDragFunc on_sheet_drag;
	gpointer sheet_drag_data;

	/* Centered vertical column (~560px max width) */
	GtkWidget *center_col;

	/* Compact mini track header (shown in Lyrics & Queue modes) */
	GtkWidget *compact_revealer;
	GtkWidget *mini_art_area;
	GtkWidget *mini_title_lbl;
	GtkWidget *mini_artist_lbl;
	GtkWidget *lyrics_tools_revealer;
	GtkWidget *mini_lib_btn;

	/* Middle 3-mode stage */
	GtkWidget *mode_stack;        /* "art", "lyrics", "queue" */

	/* Mode 0: Hero Art */
	GtkWidget *hero_art_area;
	GtkWidget *hero_title_lbl;
	GtkWidget *hero_artist_lbl;

	/* Mode 1: Apple Music Synced Lyrics */
	GtkWidget *lyrics_overlay;
	GtkWidget *lyrics_area;
	GtkWidget *lyrics_refresh_btn;
	GtkWidget *lyrics_load_btn;

	/* Mode 2: Queue / Up Next */
	GtkWidget *queue_source_lbl;
	GtkWidget *queue_now_art;
	GtkWidget *queue_now_title;
	GtkWidget *queue_now_artist;
	GtkWidget *queue_list_box;
	GPtrArray *queue_row_ctxs;    /* tracks alive QueueRowCtx* for safe async art cancellation */
	cairo_surface_t *shared_queue_fallback;
	gboolean queue_dirty;
	guint queue_prewarm_id;
	guint queue_art_idle_id;
	guint queue_art_next_idx;

	/* Persistent Bottom Playback Deck */
	GtkWidget *preview_btn;
	GtkWidget *preview_lbl;
	GtkWidget *seek_scale;
	GtkWidget *elapsed_label;
	GtkWidget *quality_label;
	GtkWidget *remaining_label;
	GtkWidget *prev_btn;
	GtkWidget *play_btn;
	GtkWidget *play_icon_area;
	GtkWidget *next_btn;
	GtkWidget *vol_scale;

	/* Bottom Mode Dock: Lyrics icon | Shuffle/Repeat pill | Queue icon */
	GtkWidget *dock_lyrics_btn;
	GtkWidget *dock_lyrics_icon;
	GtkWidget *dock_shuffle_btn;
	GtkWidget *dock_repeat_btn;
	GtkWidget *dock_queue_btn;
	GtkWidget *device_label;

	/* State */
	RhythmDBEntry *entry;
	NeonNPMode mode;
	gboolean is_playing;
	gboolean is_active;
	gboolean scrubbing;
	gboolean syncing_volume;
	gboolean syncing_dock;
	gint64 position_ms;
	gint64 duration_ms;

	/* Play/Pause subtle click & morph animation state */
	double play_morph_t;          /* 0.0 = Play triangle, 1.0 = Pause bars */
	double play_pulse_t;          /* 0.0 -> 1.0 click spring impulse (1.0 = settled) */
	gboolean play_pressed;

	/* Cached surfaces */
	GdkPixbuf *art_pixbuf;
	cairo_surface_t *blur_small;
	cairo_surface_t *cached_backdrop;
	int cached_bg_w;
	int cached_bg_h;
	cairo_surface_t *cached_hero_art;
	int cached_hero_side;
	cairo_surface_t *cached_mini_art;
	NeonRGB palette[4];
	double art_scale_anim;

	/* Synced lyrics + VSync animation */
	GCancellable *lyrics_cancel;
	NeonLyricsResult *lyrics;
	NeonLyricsStatus lyrics_status;
	GArray *layouts;
	int cached_layout_width;
	double total_lyrics_height;
	int active_line;
	int hovered_line;
	double scroll_y;
	double target_scroll_y;
	double lyrics_reveal_t;       /* 0 -> 1 smooth transition from bottom Lyrics icon */
	double pulse_phase;
	gint64 manual_scroll_until_us;

	guint tick_id;
	gint64 last_frame_us;

	gulong sig_song_changed;
	gulong sig_playing_changed;
	gulong sig_elapsed_nano;
	gulong sig_volume;
	gulong sig_art_added;
};

static void ensure_vsync_tick (NeonNowPlaying *np);
static void rebuild_queue_view (NeonNowPlaying *np);
static void schedule_queue_prewarm (NeonNowPlaying *np);
static void set_np_mode (NeonNowPlaying *np, NeonNPMode mode);
static void draw_rounded_rect_path (cairo_t *cr, double x, double y, double w, double h, double r);

/* ---------- Apple Music Vector Icons (Speech-Bubble Lyrics + Animated Play/Pause) ---------- */

static void
build_speech_bubble_path (cairo_t *cr, double x, double y, double w, double h, double r)
{
	double rad = CLAMP (r, 0.0, MIN (w, h) * 0.45);
	double tail_right = x + w * 0.47;
	double tail_tip_x = x + w * 0.19;
	double tail_tip_y = y + h + 3.4;
	double tail_left = x + w * 0.21;

	cairo_new_sub_path (cr);
	cairo_arc (cr, x + w - rad, y + rad, rad, -M_PI * 0.5, 0.0);
	cairo_arc (cr, x + w - rad, y + h - rad, rad, 0.0, M_PI * 0.5);
	cairo_line_to (cr, tail_right, y + h);
	cairo_line_to (cr, tail_tip_x, tail_tip_y);
	cairo_line_to (cr, tail_left, y + h);
	cairo_arc (cr, x + rad, y + h - rad, rad, M_PI * 0.5, M_PI);
	cairo_arc (cr, x + rad, y + rad, rad, M_PI, M_PI * 1.5);
	cairo_close_path (cr);
}

static void
draw_quote_mark (cairo_t *cr, double cx, double cy)
{
	/* Crisp Apple Music right-style quotation glyph (rounded head + short curved tail) */
	draw_rounded_rect_path (cr, cx - 1.35, cy - 2.25, 2.7, 2.65, 0.85);
	cairo_fill (cr);

	cairo_set_line_width (cr, 1.25);
	cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to (cr, cx + 0.85, cy + 0.05);
	cairo_curve_to (cr, cx + 0.90, cy + 1.55, cx + 0.15, cy + 2.35, cx - 0.85, cy + 2.55);
	cairo_stroke (cr);
}

static void
set_grab_cursor (NeonNowPlaying *np, const char *cursor_name)
{
	GdkWindow *win = (np->grab_zone != NULL) ? gtk_widget_get_window (np->grab_zone) : NULL;
	GdkCursor *cursor;

	if (win == NULL)
		return;
	if (cursor_name == NULL) {
		gdk_window_set_cursor (win, NULL);
		return;
	}
	cursor = gdk_cursor_new_from_name (gdk_window_get_display (win), cursor_name);
	gdk_window_set_cursor (win, cursor);
	g_clear_object (&cursor);
}

static gboolean
on_grab_pill_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	double pw, ph, alpha, px, py;

	if (w <= 8 || h <= 4)
		return FALSE;

	if (np->grab_dragging) {
		pw = 74.0;
		ph = 5.5;
		alpha = 1.0;
	} else if (np->grab_hovered) {
		pw = 66.0;
		ph = 5.0;
		alpha = 0.94;
	} else {
		pw = 54.0;
		ph = 4.6;
		alpha = 0.72;
	}

	pw = MIN (pw, (double) w - 4.0);
	px = ((double) w - pw) * 0.5;
	py = ((double) h - ph) * 0.5;

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);

	/* Soft drop shadow behind handle bar so it reads over light artwork */
	draw_rounded_rect_path (cr, px, py + 0.9, pw, ph, ph * 0.5);
	cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.24);
	cairo_fill (cr);

	/* Crisp white pill bar */
	draw_rounded_rect_path (cr, px, py, pw, ph, ph * 0.5);
	cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, alpha);
	cairo_fill (cr);

	return FALSE;
}

static void
finish_grab_drag (NeonNowPlaying *np, gboolean notify)
{
	double total_dy;

	if (!np->grab_dragging)
		return;

	np->grab_dragging = FALSE;
	total_dy = np->grab_last_y_root - np->grab_start_y_root;

	if (np->grab_zone != NULL)
		gtk_grab_remove (np->grab_zone);
	set_grab_cursor (np, np->grab_hovered ? "grab" : NULL);
	if (np->grab_pill != NULL)
		gtk_widget_queue_draw (np->grab_pill);

	if (notify && np->on_sheet_drag != NULL) {
		gint64 age_us = g_get_monotonic_time () - np->grab_last_time;
		double release_vy = (age_us > 90000) ? 0.0 : np->grab_velocity_y;
		np->on_sheet_drag (FALSE, total_dy, release_vy, TRUE, np->sheet_drag_data);
	}
}

static gboolean
on_grab_enter (GtkWidget *widget, GdkEventCrossing *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	np->grab_hovered = TRUE;
	set_grab_cursor (np, np->grab_dragging ? "grabbing" : "grab");
	if (np->grab_pill != NULL)
		gtk_widget_queue_draw (np->grab_pill);
	return FALSE;
}

static gboolean
on_grab_leave (GtkWidget *widget, GdkEventCrossing *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	np->grab_hovered = FALSE;
	if (!np->grab_dragging)
		set_grab_cursor (np, NULL);
	if (np->grab_pill != NULL)
		gtk_widget_queue_draw (np->grab_pill);
	return FALSE;
}

static gboolean
on_grab_press (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;

	if (event->button != 1 || event->type != GDK_BUTTON_PRESS)
		return FALSE;

	np->grab_dragging = TRUE;
	np->grab_start_y_root = event->y_root;
	np->grab_last_y_root = event->y_root;
	np->grab_last_time = g_get_monotonic_time ();
	np->grab_velocity_y = 0.0;

	gtk_grab_add (widget);
	set_grab_cursor (np, "grabbing");
	if (np->grab_pill != NULL)
		gtk_widget_queue_draw (np->grab_pill);

	if (np->on_sheet_drag != NULL)
		np->on_sheet_drag (TRUE, 0.0, 0.0, FALSE, np->sheet_drag_data);

	return TRUE;
}

static gboolean
on_grab_motion (GtkWidget *widget, GdkEventMotion *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	gint64 now;
	double dt;

	if (!np->grab_dragging)
		return FALSE;

	now = g_get_monotonic_time ();
	dt = (double) (now - np->grab_last_time) / 1000000.0;
	if (dt > 0.001 && dt < 0.25) {
		double inst_v = (event->y_root - np->grab_last_y_root) / dt;
		np->grab_velocity_y = np->grab_velocity_y * 0.55 + inst_v * 0.45;
	}
	np->grab_last_y_root = event->y_root;
	np->grab_last_time = now;

	if (np->on_sheet_drag != NULL)
		np->on_sheet_drag (FALSE, event->y_root - np->grab_start_y_root,
				   np->grab_velocity_y, FALSE, np->sheet_drag_data);

	return TRUE;
}

static gboolean
on_grab_release (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;

	if (!np->grab_dragging || event->button != 1)
		return FALSE;

	np->grab_last_y_root = event->y_root;
	finish_grab_drag (np, TRUE);
	return TRUE;
}

static gboolean
on_grab_broken (GtkWidget *widget, GdkEventGrabBroken *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	finish_grab_drag (np, TRUE);
	return FALSE;
}

static gboolean
on_dock_lyrics_icon_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	gboolean active;
	gboolean hover;
	double bw = 18.0;
	double bh = 14.2;
	double bx = ((double) w - bw) * 0.5;
	double by = ((double) h - (bh + 3.2)) * 0.5;
	double qy = by + bh * 0.49;

	if (w <= 4 || h <= 4)
		return FALSE;

	active = (np->mode == NP_MODE_LYRICS);
	hover = (np->dock_lyrics_btn != NULL &&
		 (gtk_widget_get_state_flags (np->dock_lyrics_btn) & GTK_STATE_FLAG_PRELIGHT) != 0);

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);

	if (active) {
		build_speech_bubble_path (cr, bx, by, bw, bh, 3.6);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.96);
		cairo_fill (cr);

		cairo_set_source_rgba (cr, 0.10, 0.10, 0.12, 0.92);
		draw_quote_mark (cr, bx + bw * 0.355, qy);
		draw_quote_mark (cr, bx + bw * 0.645, qy);
	} else {
		double alpha = hover ? 0.96 : 0.68;
		build_speech_bubble_path (cr, bx + 0.5, by + 0.5, bw - 1.0, bh - 1.0, 3.4);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, alpha);
		cairo_set_line_width (cr, 1.55);
		cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
		cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
		cairo_stroke (cr);

		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, alpha);
		draw_quote_mark (cr, bx + bw * 0.355, qy);
		draw_quote_mark (cr, bx + bw * 0.645, qy);
	}
	return FALSE;
}

static void
draw_rounded_play_triangle (cairo_t *cr, double cx, double cy, double sz)
{
	double r = sz * 0.46;
	double ox = sz * 0.065; /* optical horizontal centering for play triangle */
	double x1 = cx + ox - r * 0.78;
	double y1 = cy - r * 0.90;
	double x2 = cx + ox + r * 0.92;
	double y2 = cy;
	double x3 = cx + ox - r * 0.78;
	double y3 = cy + r * 0.90;

	cairo_new_sub_path (cr);
	cairo_move_to (cr, x1, y1);
	cairo_line_to (cr, x2, y2);
	cairo_line_to (cr, x3, y3);
	cairo_close_path (cr);
	cairo_fill_preserve (cr);
	cairo_set_line_width (cr, sz * 0.085);
	cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
	cairo_stroke (cr);
}

static void
draw_rounded_pause_bars (cairo_t *cr, double cx, double cy, double sz)
{
	double bar_w = sz * 0.255;
	double bar_h = sz * 0.78;
	double gap = sz * 0.22;
	double rad = bar_w * 0.36;
	double lx = cx - gap * 0.5 - bar_w;
	double rx = cx + gap * 0.5;
	double ty = cy - bar_h * 0.5;

	draw_rounded_rect_path (cr, lx, ty, bar_w, bar_h, rad);
	cairo_fill (cr);
	draw_rounded_rect_path (cr, rx, ty, bar_w, bar_h, rad);
	cairo_fill (cr);
}

static gboolean
on_play_icon_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	double cx = (double) w * 0.5;
	double cy = (double) h * 0.5;
	double glyph_sz = 30.0;
	double t = CLAMP (np->play_pulse_t, 0.0, 1.0);
	double morph = CLAMP (np->play_morph_t, 0.0, 1.0);
	double scale = 1.0;
	double halo_alpha = 0.0;

	if (w <= 4 || h <= 4)
		return FALSE;

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);

	/* Subtle tactile click spring (press -> soft rebound -> crisp rest) */
	if (t < 0.999) {
		double dip = -0.11 * sin (t * M_PI);
		double rebound = 0.035 * sin (t * 2.0 * M_PI) * (1.0 - t);
		scale = 1.0 + dip + rebound;
		halo_alpha = 0.16 * (1.0 - t) * (1.0 - t);
	}
	if (np->play_pressed)
		scale *= 0.91;

	/* Subtle soft pulse ring on click */
	if (halo_alpha > 0.004) {
		double rad = (MIN ((double) w, (double) h) * 0.34) + t * 8.0;
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, halo_alpha);
		cairo_arc (cr, cx, cy, rad, 0.0, 2.0 * M_PI);
		cairo_fill (cr);
	}

	/* Play triangle (fades/scales out gently as morph -> 1.0) */
	if (morph < 0.995) {
		double a = 1.0 - morph;
		double s = scale * (0.80 + 0.20 * a);
		double rot = -0.18 * morph;
		cairo_save (cr);
		cairo_translate (cr, cx, cy);
		cairo_rotate (cr, rot);
		cairo_scale (cr, s, s);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, a);
		draw_rounded_play_triangle (cr, 0.0, 0.0, glyph_sz);
		cairo_restore (cr);
	}

	/* Pause bars (fade/scale in smoothly as morph -> 1.0) */
	if (morph > 0.005) {
		double a = morph;
		double s = scale * (0.80 + 0.20 * a);
		double rot = 0.18 * (1.0 - morph);
		cairo_save (cr);
		cairo_translate (cr, cx, cy);
		cairo_rotate (cr, rot);
		cairo_scale (cr, s, s);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, a);
		draw_rounded_pause_bars (cr, 0.0, 0.0, glyph_sz);
		cairo_restore (cr);
	}

	return FALSE;
}

static gboolean
on_play_btn_press (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (event->button == 1) {
		np->play_pressed = TRUE;
		if (np->play_icon_area != NULL)
			gtk_widget_queue_draw (np->play_icon_area);
	}
	return FALSE;
}

static gboolean
on_play_btn_release (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (np->play_pressed) {
		np->play_pressed = FALSE;
		np->play_pulse_t = 0.0;
		ensure_vsync_tick (np);
		if (np->play_icon_area != NULL)
			gtk_widget_queue_draw (np->play_icon_area);
	}
	return FALSE;
}

static void
on_play_btn_clicked (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	np->play_pressed = FALSE;
	np->play_pulse_t = 0.0;
	ensure_vsync_tick (np);
	if (np->play_icon_area != NULL)
		gtk_widget_queue_draw (np->play_icon_area);
}

/* ---------- Color, Blur & Surface Cache Helpers ---------- */

static void
rgb_to_hsl_np (double r, double g, double b, double *h, double *s, double *l)
{
	double maxv = MAX (r, MAX (g, b));
	double minv = MIN (r, MIN (g, b));
	double d = maxv - minv;
	*l = (maxv + minv) * 0.5;
	if (d < 1e-6) {
		*h = 0.0;
		*s = 0.0;
		return;
	}
	*s = (*l > 0.5) ? d / (2.0 - maxv - minv) : d / (maxv + minv);
	if (maxv == r)
		*h = (g - b) / d + (g < b ? 6.0 : 0.0);
	else if (maxv == g)
		*h = (b - r) / d + 2.0;
	else
		*h = (r - g) / d + 4.0;
	*h /= 6.0;
}

static double
hue_q (double p, double q, double t)
{
	if (t < 0.0) t += 1.0;
	if (t > 1.0) t -= 1.0;
	if (t < 1.0 / 6.0) return p + (q - p) * 6.0 * t;
	if (t < 0.5) return q;
	if (t < 2.0 / 3.0) return p + (q - p) * (2.0 / 3.0 - t) * 6.0;
	return p;
}

static NeonRGB
hsl_to_rgb_np (double h, double s, double l)
{
	NeonRGB out;
	if (s < 1e-6) {
		out.r = out.g = out.b = l;
		return out;
	}
	{
		double q = (l < 0.5) ? l * (1.0 + s) : l + s - l * s;
		double p = 2.0 * l - q;
		out.r = hue_q (p, q, h + 1.0 / 3.0);
		out.g = hue_q (p, q, h);
		out.b = hue_q (p, q, h - 1.0 / 3.0);
	}
	return out;
}

static void
set_default_palette (NeonNowPlaying *np)
{
	np->palette[0].r = 0.20; np->palette[0].g = 0.16; np->palette[0].b = 0.13;
	np->palette[1].r = 0.14; np->palette[1].g = 0.18; np->palette[1].b = 0.28;
	np->palette[2].r = 0.16; np->palette[2].g = 0.12; np->palette[2].b = 0.10;
	np->palette[3].r = 0.10; np->palette[3].g = 0.11; np->palette[3].b = 0.16;
}

static void
invalidate_backdrop_cache (NeonNowPlaying *np)
{
	g_clear_pointer (&np->cached_backdrop, cairo_surface_destroy);
	np->cached_bg_w = 0;
	np->cached_bg_h = 0;
}

static void
invalidate_art_caches (NeonNowPlaying *np)
{
	g_clear_pointer (&np->cached_hero_art, cairo_surface_destroy);
	np->cached_hero_side = 0;
	g_clear_pointer (&np->cached_mini_art, cairo_surface_destroy);
}

static void
draw_rounded_rect_path (cairo_t *cr, double x, double y, double w, double h, double r)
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
format_mm_ss (gint64 ms, gboolean negative)
{
	gint64 s;
	if (ms < 0)
		ms = 0;
	s = ms / 1000;
	return g_strdup_printf ("%s%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT,
				negative ? "-" : "", s / 60, s % 60);
}

static cairo_surface_t *
create_rounded_art_surface (GdkPixbuf *pixbuf, int side, double radius)
{
	cairo_surface_t *surf = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, side, side);
	cairo_t *cr = cairo_create (surf);

	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);
	cairo_save (cr);
	draw_rounded_rect_path (cr, 0.0, 0.0, (double) side, (double) side, radius);
	cairo_clip (cr);

	if (pixbuf != NULL) {
		int pw = gdk_pixbuf_get_width (pixbuf);
		int ph = gdk_pixbuf_get_height (pixbuf);
		double sc = MAX ((double) side / (double) pw, (double) side / (double) ph);
		double dx = ((double) side - (double) pw * sc) * 0.5;
		double dy = ((double) side - (double) ph * sc) * 0.5;
		cairo_translate (cr, dx, dy);
		cairo_scale (cr, sc, sc);
		gdk_cairo_set_source_pixbuf (cr, pixbuf, 0, 0);
		cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_GOOD);
		cairo_paint (cr);
	} else {
		cairo_pattern_t *bg = cairo_pattern_create_linear (0, 0, side, side);
		cairo_pattern_add_color_stop_rgba (bg, 0.0, 1.0, 1.0, 1.0, 0.14);
		cairo_pattern_add_color_stop_rgba (bg, 1.0, 1.0, 1.0, 1.0, 0.06);
		cairo_set_source (cr, bg);
		cairo_paint (cr);
		cairo_pattern_destroy (bg);

		{
			GtkIconTheme *theme = gtk_icon_theme_get_default ();
			int icon_px = (int) CLAMP (side * 0.42, 18.0, 88.0);
			g_autoptr (GdkPixbuf) icon = gtk_icon_theme_load_icon (theme,
									       "audio-x-generic-symbolic",
									       icon_px,
									       GTK_ICON_LOOKUP_FORCE_SYMBOLIC,
									       NULL);
			if (icon != NULL) {
				cairo_surface_t *isurf = gdk_cairo_surface_create_from_pixbuf (icon, 1, NULL);
				double ix = ((double) side - (double) gdk_pixbuf_get_width (icon)) * 0.5;
				double iy = ((double) side - (double) gdk_pixbuf_get_height (icon)) * 0.5;
				cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.46);
				cairo_mask_surface (cr, isurf, ix, iy);
				cairo_surface_destroy (isurf);
			}
		}
	}
	cairo_restore (cr);

	draw_rounded_rect_path (cr, 0.5, 0.5, (double) side - 1.0, (double) side - 1.0, radius);
	cairo_set_line_width (cr, 1.0);
	cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.16);
	cairo_stroke (cr);

	cairo_destroy (cr);
	return surf;
}

static void
extract_palette_and_blur (NeonNowPlaying *np, GdkPixbuf *pixbuf)
{
	g_autoptr (GdkPixbuf) small = NULL;
	const guchar *pixels;
	int w, h, rs, nc;
	int q;
	int bw = 40, bh = 40;
	guchar *buf;
	guchar *tmp;
	int pass, y, x, c;
	cairo_surface_t *surf;
	unsigned char *dst;
	int dst_stride;

	g_clear_pointer (&np->blur_small, cairo_surface_destroy);
	invalidate_backdrop_cache (np);
	invalidate_art_caches (np);

	if (pixbuf == NULL) {
		set_default_palette (np);
		return;
	}

	small = gdk_pixbuf_scale_simple (pixbuf, bw, bh, GDK_INTERP_BILINEAR);
	if (small == NULL) {
		set_default_palette (np);
		return;
	}

	pixels = gdk_pixbuf_get_pixels (small);
	w = gdk_pixbuf_get_width (small);
	h = gdk_pixbuf_get_height (small);
	rs = gdk_pixbuf_get_rowstride (small);
	nc = gdk_pixbuf_get_n_channels (small);

	for (q = 0; q < 4; q++) {
		int x0 = (q & 1) ? w / 2 : 0;
		int x1 = (q & 1) ? w : w / 2;
		int y0 = (q & 2) ? h / 2 : 0;
		int y1 = (q & 2) ? h : h / 2;
		double sr = 0.0, sg = 0.0, sb = 0.0;
		int count = 0;
		double hh, ss, ll;

		for (y = y0; y < y1; y++) {
			const guchar *row = pixels + y * rs;
			for (x = x0; x < x1; x++) {
				sr += row[x * nc + 0] / 255.0;
				sg += row[x * nc + 1] / 255.0;
				sb += row[x * nc + 2] / 255.0;
				count++;
			}
		}
		if (count > 0) {
			sr /= count;
			sg /= count;
			sb /= count;
		}
		rgb_to_hsl_np (sr, sg, sb, &hh, &ss, &ll);
		ss = CLAMP (ss * 1.35 + 0.08, 0.18, 0.72);
		ll = CLAMP (ll * 0.65 + 0.07, 0.11, 0.36);
		np->palette[q] = hsl_to_rgb_np (hh, ss, ll);
	}

	buf = g_malloc ((gsize) (bw * bh * 3));
	tmp = g_malloc ((gsize) (bw * bh * 3));
	for (y = 0; y < bh; y++) {
		const guchar *row = pixels + y * rs;
		for (x = 0; x < bw; x++) {
			buf[(y * bw + x) * 3 + 0] = row[x * nc + 0];
			buf[(y * bw + x) * 3 + 1] = row[x * nc + 1];
			buf[(y * bw + x) * 3 + 2] = row[x * nc + 2];
		}
	}

	for (pass = 0; pass < 4; pass++) {
		int rad = 3;
		for (y = 0; y < bh; y++) {
			for (x = 0; x < bw; x++) {
				int acc[3] = { 0, 0, 0 };
				int cnt = 0;
				int dx;
				for (dx = -rad; dx <= rad; dx++) {
					int sx = CLAMP (x + dx, 0, bw - 1);
					for (c = 0; c < 3; c++)
						acc[c] += buf[(y * bw + sx) * 3 + c];
					cnt++;
				}
				for (c = 0; c < 3; c++)
					tmp[(y * bw + x) * 3 + c] = (guchar) (acc[c] / cnt);
			}
		}
		for (y = 0; y < bh; y++) {
			for (x = 0; x < bw; x++) {
				int acc[3] = { 0, 0, 0 };
				int cnt = 0;
				int dy;
				for (dy = -rad; dy <= rad; dy++) {
					int sy = CLAMP (y + dy, 0, bh - 1);
					for (c = 0; c < 3; c++)
						acc[c] += tmp[(sy * bw + x) * 3 + c];
					cnt++;
				}
				for (c = 0; c < 3; c++)
					buf[(y * bw + x) * 3 + c] = (guchar) (acc[c] / cnt);
			}
		}
	}

	surf = cairo_image_surface_create (CAIRO_FORMAT_RGB24, bw, bh);
	dst = cairo_image_surface_get_data (surf);
	dst_stride = cairo_image_surface_get_stride (surf);
	for (y = 0; y < bh; y++) {
		guint32 *row32 = (guint32 *) (void *) (dst + y * dst_stride);
		for (x = 0; x < bw; x++) {
			guint32 r = buf[(y * bw + x) * 3 + 0];
			guint32 g = buf[(y * bw + x) * 3 + 1];
			guint32 b = buf[(y * bw + x) * 3 + 2];
			row32[x] = (r << 16) | (g << 8) | b;
		}
	}
	cairo_surface_mark_dirty (surf);
	np->blur_small = surf;

	g_free (buf);
	g_free (tmp);
}

static void
ensure_cached_backdrop (NeonNowPlaying *np, int w, int h)
{
	cairo_t *cr;
	double bx[4];
	double by[4];
	double rad;
	int i;

	if (np->cached_backdrop != NULL && np->cached_bg_w == w && np->cached_bg_h == h)
		return;

	g_clear_pointer (&np->cached_backdrop, cairo_surface_destroy);
	np->cached_backdrop = cairo_image_surface_create (CAIRO_FORMAT_RGB24, w, h);
	np->cached_bg_w = w;
	np->cached_bg_h = h;

	cr = cairo_create (np->cached_backdrop);
	cairo_set_source_rgb (cr, 0.055, 0.05, 0.055);
	cairo_rectangle (cr, 0, 0, w, h);
	cairo_fill (cr);

	if (np->blur_small != NULL) {
		int sw = cairo_image_surface_get_width (np->blur_small);
		int sh = cairo_image_surface_get_height (np->blur_small);
		double scale = MAX ((double) w / (double) sw, (double) h / (double) sh) * 1.12;
		double ox = ((double) w - (double) sw * scale) * 0.5;
		double oy = ((double) h - (double) sh * scale) * 0.5;

		cairo_save (cr);
		cairo_translate (cr, ox, oy);
		cairo_scale (cr, scale, scale);
		cairo_set_source_surface (cr, np->blur_small, 0, 0);
		cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
		cairo_paint_with_alpha (cr, 0.72);
		cairo_restore (cr);
	}

	rad = MAX ((double) w, (double) h) * 0.68;
	bx[0] = w * 0.25; by[0] = h * 0.22;
	bx[1] = w * 0.76; by[1] = h * 0.25;
	bx[2] = w * 0.30; by[2] = h * 0.78;
	bx[3] = w * 0.74; by[3] = h * 0.78;

	for (i = 0; i < 4; i++) {
		cairo_pattern_t *pat = cairo_pattern_create_radial (bx[i], by[i], 0.0,
								    bx[i], by[i], rad);
		cairo_pattern_add_color_stop_rgba (pat, 0.0,
						   np->palette[i].r, np->palette[i].g, np->palette[i].b, 0.52);
		cairo_pattern_add_color_stop_rgba (pat, 1.0,
						   np->palette[i].r, np->palette[i].g, np->palette[i].b, 0.0);
		cairo_set_source (cr, pat);
		cairo_rectangle (cr, 0, 0, w, h);
		cairo_fill (cr);
		cairo_pattern_destroy (pat);
	}

	/* Warm atmospheric Apple Music contrast scrim */
	{
		cairo_pattern_t *scrim = cairo_pattern_create_linear (0, 0, 0, h);
		cairo_pattern_add_color_stop_rgba (scrim, 0.0, 0.02, 0.02, 0.025, 0.42);
		cairo_pattern_add_color_stop_rgba (scrim, 0.5, 0.02, 0.02, 0.025, 0.34);
		cairo_pattern_add_color_stop_rgba (scrim, 1.0, 0.01, 0.01, 0.015, 0.60);
		cairo_set_source (cr, scrim);
		cairo_rectangle (cr, 0, 0, w, h);
		cairo_fill (cr);
		cairo_pattern_destroy (scrim);
	}

	cairo_destroy (cr);
}

static gboolean
on_backdrop_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);

	if (w <= 0 || h <= 0)
		return FALSE;

	ensure_cached_backdrop (np, w, h);

	if (np->sheet_rounded) {
		double r = MIN (16.0, MIN ((double) w, (double) h) * 0.25);

		cairo_save (cr);
		cairo_new_sub_path (cr);
		cairo_arc (cr, r, r, r, G_PI, 1.5 * G_PI);
		cairo_arc (cr, (double) w - r, r, r, 1.5 * G_PI, 0.0);
		cairo_line_to (cr, (double) w, (double) h);
		cairo_line_to (cr, 0.0, (double) h);
		cairo_close_path (cr);
		cairo_clip (cr);
		cairo_set_source_surface (cr, np->cached_backdrop, 0, 0);
		cairo_paint (cr);
		cairo_restore (cr);

		/* Subtle 1px top sheet edge highlight as the layer peels down */
		cairo_save (cr);
		cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);
		cairo_new_sub_path (cr);
		cairo_arc (cr, r + 0.5, r + 0.5, r, G_PI, 1.5 * G_PI);
		cairo_arc (cr, (double) w - r - 0.5, r + 0.5, r, 1.5 * G_PI, 0.0);
		cairo_set_line_width (cr, 1.0);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.24);
		cairo_stroke (cr);
		cairo_restore (cr);
		return FALSE;
	}

	cairo_set_source_surface (cr, np->cached_backdrop, 0, 0);
	cairo_paint (cr);
	return FALSE;
}

static gboolean
on_mini_art_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	int side = MIN (w, h);

	if (side <= 4)
		return FALSE;

	if (np->cached_mini_art == NULL || cairo_image_surface_get_width (np->cached_mini_art) != side) {
		g_clear_pointer (&np->cached_mini_art, cairo_surface_destroy);
		np->cached_mini_art = create_rounded_art_surface (np->art_pixbuf, side, 8.0);
	}

	cairo_set_source_surface (cr, np->cached_mini_art, (w - side) * 0.5, (h - side) * 0.5);
	cairo_paint (cr);
	return FALSE;
}

static gboolean
on_hero_art_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	double pad = 16.0;
	double base_side = MIN ((double) w - pad * 2.0, (double) h - pad * 2.0);
	double side;
	double x, y;
	double radius;
	int cache_px;

	if (base_side <= 16.0)
		return FALSE;

	cache_px = (int) round (base_side);
	if (np->cached_hero_art == NULL || np->cached_hero_side != cache_px) {
		g_clear_pointer (&np->cached_hero_art, cairo_surface_destroy);
		np->cached_hero_art = create_rounded_art_surface (np->art_pixbuf, cache_px,
								  CLAMP (cache_px * 0.052, 12.0, 18.0));
		np->cached_hero_side = cache_px;
	}

	side = base_side * np->art_scale_anim;
	x = ((double) w - side) * 0.5;
	y = ((double) h - side) * 0.5;
	radius = CLAMP (side * 0.052, 12.0, 18.0);

	draw_rounded_rect_path (cr, x - 4.0, y + 10.0, side + 8.0, side + 4.0, radius + 3.0);
	cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, np->is_playing ? 0.24 : 0.16);
	cairo_fill (cr);

	cairo_save (cr);
	cairo_translate (cr, x, y);
	if (fabs (np->art_scale_anim - 1.0) > 0.001) {
		double sc = side / (double) cache_px;
		cairo_scale (cr, sc, sc);
	}
	cairo_set_source_surface (cr, np->cached_hero_art, 0, 0);
	cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
	cairo_paint (cr);
	cairo_restore (cr);
	return FALSE;
}

/* ---------- Fast Pre-Blurred A8 Alpha Mask for Inactive Lyrics ---------- */

static cairo_surface_t *
create_blurred_lyric_mask (PangoLayout *layout, int pad)
{
	int pw = 0, ph = 0;
	int mw, mh;
	cairo_surface_t *surf;
	cairo_t *cr;
	unsigned char *data;
	int stride;
	unsigned char *tmp;
	int pass, y, x;
	const int rad = 2;

	pango_layout_get_pixel_size (layout, &pw, &ph);
	if (pw <= 0 || ph <= 0)
		return NULL;

	mw = pw + pad * 2;
	mh = ph + pad * 2;
	surf = cairo_image_surface_create (CAIRO_FORMAT_A8, mw, mh);
	if (cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy (surf);
		return NULL;
	}

	cr = cairo_create (surf);
	cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 1.0);
	cairo_move_to (cr, pad, pad);
	pango_cairo_show_layout (cr, layout);
	cairo_destroy (cr);

	cairo_surface_flush (surf);
	data = cairo_image_surface_get_data (surf);
	stride = cairo_image_surface_get_stride (surf);
	tmp = g_malloc ((gsize) (stride * mh));

	/* 2-pass separable box blur on tiny single-channel A8 buffer (<0.15ms per line) */
	for (pass = 0; pass < 2; pass++) {
		for (y = 0; y < mh; y++) {
			unsigned char *src_row = data + y * stride;
			unsigned char *dst_row = tmp + y * stride;
			for (x = 0; x < mw; x++) {
				int sum = 0;
				int k;
				for (k = -rad; k <= rad; k++) {
					int sx = CLAMP (x + k, 0, mw - 1);
					sum += src_row[sx];
				}
				dst_row[x] = (unsigned char) (sum / (rad * 2 + 1));
			}
		}
		for (y = 0; y < mh; y++) {
			unsigned char *dst_row = data + y * stride;
			for (x = 0; x < mw; x++) {
				int sum = 0;
				int k;
				for (k = -rad; k <= rad; k++) {
					int sy = CLAMP (y + k, 0, mh - 1);
					sum += tmp[sy * stride + x];
				}
				dst_row[x] = (unsigned char) (sum / (rad * 2 + 1));
			}
		}
	}

	g_free (tmp);
	cairo_surface_mark_dirty (surf);
	return surf;
}

static void
clear_lyrics_layouts (NeonNowPlaying *np)
{
	guint i;
	if (np->layouts == NULL)
		return;
	for (i = 0; i < np->layouts->len; i++) {
		LyricLineLayout *lay = &g_array_index (np->layouts, LyricLineLayout, i);
		g_clear_object (&lay->layout);
		g_clear_pointer (&lay->blur_mask, cairo_surface_destroy);
	}
	g_array_set_size (np->layouts, 0);
}

static void
rebuild_lyrics_layout (NeonNowPlaying *np, PangoContext *pctx, int area_width)
{
	guint i;
	double y_cursor = 56.0;
	int content_w;
	PangoFontDescription *desc;
	PangoFontDescription *bg_desc;
	gboolean is_synced;

	if (np->layouts == NULL)
		np->layouts = g_array_new (FALSE, TRUE, sizeof (LyricLineLayout));
	clear_lyrics_layouts (np);

	if (np->lyrics == NULL || np->lyrics->lines == NULL || np->lyrics->lines->len == 0) {
		np->total_lyrics_height = 0.0;
		np->cached_layout_width = area_width;
		return;
	}

	is_synced = (np->lyrics->status == NEON_LYRICS_STATUS_SYNCED);
	content_w = MAX (220, area_width - 28);

	desc = pango_font_description_from_string (is_synced ? "Inter Bold 23" : "Inter SemiBold 19");
	if (desc == NULL)
		desc = pango_font_description_from_string ("Sans Bold 22");
	bg_desc = pango_font_description_from_string ("Inter SemiBold 16");
	if (bg_desc == NULL)
		bg_desc = pango_font_description_from_string ("Sans SemiBold 16");

	for (i = 0; i < np->lyrics->lines->len; i++) {
		NeonLyricLine *line = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, i);
		LyricLineLayout lay;
		double lh = 40.0;

		memset (&lay, 0, sizeof (lay));
		lay.mask_pad = 6;
		if (line->text != NULL && line->text[0] != '\0') {
			PangoLayout *pl = pango_layout_new (pctx);
			int pw = 0, ph = 0;
			pango_layout_set_font_description (pl, line->is_bg ? bg_desc : desc);
			pango_layout_set_width (pl, content_w * PANGO_SCALE);
			pango_layout_set_wrap (pl, PANGO_WRAP_WORD_CHAR);
			pango_layout_set_alignment (pl, line->is_duet ? PANGO_ALIGN_RIGHT : PANGO_ALIGN_LEFT);
			pango_layout_set_spacing (pl, 4 * PANGO_SCALE);
			pango_layout_set_text (pl, line->text, -1);
			pango_layout_get_pixel_size (pl, &pw, &ph);
			lh = MAX (line->is_bg ? 28.0 : 36.0, (double) ph + 12.0);
			lay.layout = pl;
			if (is_synced)
				lay.blur_mask = create_blurred_lyric_mask (pl, lay.mask_pad);
		} else {
			lh = is_synced ? 42.0 : 22.0;
		}

		lay.y = y_cursor;
		lay.height = lh;
		lay.anim_opacity = is_synced ? ((int) i == np->active_line ? 1.0 : 0.36) : 0.88;
		lay.anim_focus = (!is_synced || (int) i == np->active_line) ? 1.0 : 0.0;
		g_array_append_val (np->layouts, lay);

		y_cursor += lh + (line->is_bg ? 10.0 : (is_synced ? 18.0 : 10.0));
	}

	pango_font_description_free (desc);
	pango_font_description_free (bg_desc);

	np->total_lyrics_height = y_cursor + 200.0;
	np->cached_layout_width = area_width;
}

static void
update_target_lyrics_scroll (NeonNowPlaying *np)
{
	int h;

	if (np->lyrics_area == NULL || np->layouts == NULL || np->layouts->len == 0)
		return;
	if (np->lyrics == NULL || np->lyrics->status != NEON_LYRICS_STATUS_SYNCED)
		return;
	if (g_get_monotonic_time () < np->manual_scroll_until_us)
		return;

	h = gtk_widget_get_allocated_height (np->lyrics_area);
	if (h <= 0)
		return;

	if (np->active_line >= 0 && (guint) np->active_line < np->layouts->len) {
		LyricLineLayout *lay = &g_array_index (np->layouts, LyricLineLayout, np->active_line);
		double desired = lay->y - (double) h * 0.32 + lay->height * 0.5;
		double max_scroll = MAX (0.0, np->total_lyrics_height - (double) h);
		np->target_scroll_y = CLAMP (desired, 0.0, max_scroll);
	} else {
		np->target_scroll_y = 0.0;
	}
}

static void
sync_live_preview_bar (NeonNowPlaying *np)
{
	if (np->preview_lbl == NULL)
		return;

	if (np->mode == NP_MODE_LYRICS) {
		if (np->lyrics != NULL && np->lyrics->source != NULL && np->lyrics->source[0] != '\0' &&
		    np->lyrics_status != NEON_LYRICS_STATUS_NOT_FOUND) {
			gtk_label_set_text (GTK_LABEL (np->preview_lbl), np->lyrics->source);
		} else if (np->lyrics_status == NEON_LYRICS_STATUS_LOADING) {
			gtk_label_set_text (GTK_LABEL (np->preview_lbl), _("Finding lyrics…"));
		} else {
			gtk_label_set_text (GTK_LABEL (np->preview_lbl), _("Lyrics"));
		}
		return;
	}

	/* In Queue or Art mode, show the live active lyric line right above the seek bar! */
	if (np->lyrics != NULL && np->lyrics->status == NEON_LYRICS_STATUS_SYNCED &&
	    np->active_line >= 0 && (guint) np->active_line < np->lyrics->lines->len) {
		NeonLyricLine *line = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, np->active_line);
		if (line->text != NULL && line->text[0] != '\0') {
			g_autofree char *s = g_strdup_printf ("%s  ›", line->text);
			gtk_label_set_text (GTK_LABEL (np->preview_lbl), s);
			return;
		}
	}

	if (np->lyrics != NULL && np->lyrics->status == NEON_LYRICS_STATUS_SYNCED)
		gtk_label_set_text (GTK_LABEL (np->preview_lbl), _("View synced lyrics  ›"));
	else if (np->lyrics != NULL && np->lyrics->status == NEON_LYRICS_STATUS_PLAIN)
		gtk_label_set_text (GTK_LABEL (np->preview_lbl), _("View lyrics  ›"));
	else
		gtk_label_set_text (GTK_LABEL (np->preview_lbl), _("Lyrics  ›"));
}

static double
smoothstep (double edge0, double edge1, double x)
{
	double t = CLAMP ((x - edge0) / (edge1 - edge0), 0.0, 1.0);
	return t * t * (3.0 - 2.0 * t);
}

static void
draw_pulsing_dots (cairo_t *cr, double x, double cy, double phase, double alpha_base)
{
	int d;
	for (d = 0; d < 3; d++) {
		double p = 0.5 + 0.5 * sin (phase * 3.6 - d * 0.85);
		double r = 4.0 + p * 1.6;
		double a = alpha_base * (0.42 + 0.58 * p);
		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, a);
		cairo_arc (cr, x + d * 16.0 + 6.0, cy, r, 0.0, 2.0 * M_PI);
		cairo_fill (cr);
	}
}

static gboolean
on_lyrics_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	PangoContext *pctx;
	double rev_e;
	double rev_ty;

	if (w <= 20 || h <= 20)
		return FALSE;

	/* Smooth ease-out cubic emergence rising cleanly from the bottom Lyrics icon */
	rev_e = 1.0 - pow (1.0 - CLAMP (np->lyrics_reveal_t, 0.0, 1.0), 3.0);
	if (rev_e <= 0.005)
		return FALSE;
	rev_ty = (1.0 - rev_e) * 44.0;

	pctx = gtk_widget_get_pango_context (widget);
	cairo_save (cr);
	cairo_translate (cr, 0.0, rev_ty);

	if (np->entry == NULL ||
	    np->lyrics_status == NEON_LYRICS_STATUS_IDLE ||
	    np->lyrics_status == NEON_LYRICS_STATUS_LOADING ||
	    np->lyrics_status == NEON_LYRICS_STATUS_NOT_FOUND ||
	    np->lyrics == NULL || np->lyrics->lines == NULL || np->lyrics->lines->len == 0) {
		PangoLayout *pl = pango_layout_new (pctx);
		PangoFontDescription *desc = pango_font_description_from_string ("Inter SemiBold 18");
		const char *msg;
		int pw = 0, ph = 0;

		if (np->entry == NULL)
			msg = _("Play a song to see live lyrics");
		else if (np->lyrics_status == NEON_LYRICS_STATUS_LOADING)
			msg = _("Finding lyrics…");
		else
			msg = _("No lyrics available for this song");

		pango_layout_set_font_description (pl, desc);
		pango_layout_set_alignment (pl, PANGO_ALIGN_CENTER);
		pango_layout_set_width (pl, MAX (160, w - 40) * PANGO_SCALE);
		pango_layout_set_text (pl, msg, -1);
		pango_layout_get_pixel_size (pl, &pw, &ph);

		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0,
				       (np->lyrics_status == NEON_LYRICS_STATUS_LOADING ? 0.72 : 0.48) * rev_e);
		cairo_move_to (cr, (w - MAX (160, w - 40)) * 0.5, (h - ph) * 0.45);
		pango_cairo_show_layout (cr, pl);

		if (np->lyrics_status == NEON_LYRICS_STATUS_LOADING) {
			draw_pulsing_dots (cr, w * 0.5 - 22.0, (h - ph) * 0.45 + ph + 26.0,
					   np->pulse_phase, 0.75 * rev_e);
		}

		pango_font_description_free (desc);
		g_object_unref (pl);
		cairo_restore (cr);
		return FALSE;
	}

	if (np->cached_layout_width != w || np->layouts == NULL ||
	    np->layouts->len != np->lyrics->lines->len) {
		rebuild_lyrics_layout (np, pctx, w);
		update_target_lyrics_scroll (np);
		np->scroll_y = np->target_scroll_y;
	}

	{
		gboolean is_synced = (np->lyrics->status == NEON_LYRICS_STATUS_SYNCED);
		int content_w = MAX (220, w - 28);
		double left_x = 14.0;
		guint i;

		if (is_synced && np->active_line < 0 && np->lyrics->lines->len > 0) {
			NeonLyricLine *first = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, 0);
			if (first->time_ms > 1800) {
				double intro_y = 28.0 - np->scroll_y;
				if (intro_y > -20.0 && intro_y < h + 20.0) {
					draw_pulsing_dots (cr, left_x + 2.0, intro_y,
							   np->pulse_phase, 0.85 * rev_e);
				}
			}
		}

		for (i = 0; i < np->lyrics->lines->len; i++) {
			NeonLyricLine *line = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, i);
			LyricLineLayout *lay = &g_array_index (np->layouts, LyricLineLayout, i);
			double draw_y = lay->y - np->scroll_y;
			double center_y = draw_y + lay->height * 0.5;
			double edge_fade;
			gboolean is_active = (is_synced && (int) i == np->active_line);
			gboolean is_hover = (is_synced && (int) i == np->hovered_line);

			if (draw_y + lay->height < -24.0 || draw_y > (double) h + 24.0)
				continue;

			edge_fade = smoothstep (-4.0, 56.0, center_y) *
				    smoothstep ((double) h + 4.0, (double) h - 68.0, center_y) *
				    rev_e;
			if (edge_fade <= 0.008)
				continue;

			if (lay->layout == NULL) {
				if (is_active) {
					draw_pulsing_dots (cr, left_x + 2.0, center_y,
							   np->pulse_phase, 0.90 * edge_fade);
				}
				continue;
			}

			if (is_hover) {
				draw_rounded_rect_path (cr, left_x - 10.0, draw_y - 4.0,
							content_w + 20.0, lay->height + 4.0, 12.0);
				cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.09 * edge_fade);
				cairo_fill (cr);
			}

			{
				double focus = is_hover ? 1.0 : lay->anim_focus;
				double alpha = is_hover ? MAX (lay->anim_opacity, 0.90) : lay->anim_opacity;
				double tx = left_x;
				double ty = draw_y + 3.0;
				if (line->is_bg)
					alpha *= 0.78;
				alpha = CLAMP (alpha * edge_fade, 0.0, 1.0);

				/* Soft-blurred inactive depth mask (blitted in <0.05ms!) */
				if (lay->blur_mask != NULL && focus < 0.995) {
					double ba = alpha * (1.0 - focus);
					if (ba > 0.005) {
						cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, ba);
						cairo_mask_surface (cr, lay->blur_mask,
								    tx - lay->mask_pad,
								    ty - lay->mask_pad);
					}
				}

				/* Razor-sharp focused text when active, hovered, or plain lyrics */
				if (lay->blur_mask == NULL || focus > 0.005) {
					double sa = (lay->blur_mask == NULL) ? alpha : (alpha * focus);
					if (sa > 0.005) {
						cairo_move_to (cr, tx, ty);
						cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, sa);
						pango_cairo_show_layout (cr, lay->layout);
					}
				}
			}
		}
	}

	cairo_restore (cr);
	return FALSE;
}

static int
hit_test_lyric_line (NeonNowPlaying *np, double pointer_y)
{
	guint i;
	double doc_y;

	if (np->lyrics == NULL || np->lyrics->status != NEON_LYRICS_STATUS_SYNCED ||
	    np->layouts == NULL || np->lyrics->lines == NULL)
		return -1;

	doc_y = pointer_y + np->scroll_y;
	for (i = 0; i < np->layouts->len; i++) {
		LyricLineLayout *lay = &g_array_index (np->layouts, LyricLineLayout, i);
		if (lay->layout == NULL)
			continue;
		if (doc_y >= lay->y - 6.0 && doc_y <= lay->y + lay->height + 6.0)
			return (int) i;
	}
	return -1;
}

static gboolean
on_lyrics_motion (GtkWidget *widget, GdkEventMotion *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int hit = hit_test_lyric_line (np, event->y);

	if (hit != np->hovered_line) {
		GdkWindow *gw = gtk_widget_get_window (widget);
		np->hovered_line = hit;
		if (gw != NULL) {
			g_autoptr (GdkCursor) cur = (hit >= 0)
				? gdk_cursor_new_from_name (gdk_window_get_display (gw), "pointer")
				: NULL;
			gdk_window_set_cursor (gw, cur);
		}
		gtk_widget_queue_draw (widget);
	}
	return FALSE;
}

static gboolean
on_lyrics_leave (GtkWidget *widget, GdkEventCrossing *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (np->hovered_line != -1) {
		GdkWindow *gw = gtk_widget_get_window (widget);
		np->hovered_line = -1;
		if (gw != NULL)
			gdk_window_set_cursor (gw, NULL);
		gtk_widget_queue_draw (widget);
	}
	return FALSE;
}

static gboolean
on_lyrics_button_press (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int hit;

	if (event->button != 1)
		return FALSE;

	hit = hit_test_lyric_line (np, event->y);
	if (hit >= 0 && np->lyrics != NULL && (guint) hit < np->lyrics->lines->len) {
		NeonLyricLine *line = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, hit);
		if (line->time_ms >= 0) {
			guint sec = (guint) (line->time_ms / 1000);
			rb_shell_player_set_playing_time (np->player, sec, NULL);
			np->position_ms = line->time_ms;
			np->active_line = hit;
			np->manual_scroll_until_us = 0;
			update_target_lyrics_scroll (np);
			sync_live_preview_bar (np);
			ensure_vsync_tick (np);
			return TRUE;
		}
	}
	return FALSE;
}

static gboolean
on_lyrics_scroll (GtkWidget *widget, GdkEventScroll *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	double delta = 0.0;
	int h = gtk_widget_get_allocated_height (widget);
	double max_scroll = MAX (0.0, np->total_lyrics_height - (double) h);

	if (event->direction == GDK_SCROLL_UP)
		delta = -64.0;
	else if (event->direction == GDK_SCROLL_DOWN)
		delta = 64.0;
	else if (event->direction == GDK_SCROLL_SMOOTH)
		delta = event->delta_y * 48.0;
	else
		return FALSE;

	if (fabs (delta) < 0.01)
		return FALSE;

	np->target_scroll_y = CLAMP (np->target_scroll_y + delta, 0.0, max_scroll);
	np->manual_scroll_until_us = g_get_monotonic_time () + 3500000;
	ensure_vsync_tick (np);
	return TRUE;
}

/* ---------- On-Demand VSync FrameClock Tick (0% Idle CPU) ---------- */

static gboolean
on_frame_tick (GtkWidget *widget, GdkFrameClock *frame_clock, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	gint64 now_us = gdk_frame_clock_get_frame_time (frame_clock);
	double dt;
	double target_art_scale;
	gboolean still_animating = FALSE;
	gboolean redraw_lyrics = FALSE;
	gboolean redraw_art = FALSE;
	gboolean redraw_play = FALSE;
	double target_play_morph;
	guint i;

	if (!np->is_active || !gtk_widget_get_mapped (np->root)) {
		np->tick_id = 0;
		return G_SOURCE_REMOVE;
	}

	dt = (np->last_frame_us > 0) ? (double) (now_us - np->last_frame_us) / 1000000.0 : 0.0166;
	dt = CLAMP (dt, 0.004, 0.05);
	np->last_frame_us = now_us;

	/* 0. Subtle Play/Pause click spring & glyph morph */
	target_play_morph = np->is_playing ? 1.0 : 0.0;
	if (fabs (np->play_morph_t - target_play_morph) > 0.004) {
		double k_play = 1.0 - exp (-dt * 18.0);
		np->play_morph_t += (target_play_morph - np->play_morph_t) * k_play;
		redraw_play = TRUE;
		still_animating = TRUE;
	} else if (np->play_morph_t != target_play_morph) {
		np->play_morph_t = target_play_morph;
		redraw_play = TRUE;
	}

	if (np->play_pulse_t < 0.999) {
		np->play_pulse_t = MIN (1.0, np->play_pulse_t + dt / 0.22);
		redraw_play = TRUE;
		still_animating = TRUE;
	}

	/* 1. Hero Artwork Play/Pause Breathing Scale */
	if (np->mode == NP_MODE_ART) {
		target_art_scale = np->is_playing ? 1.0 : 0.91;
		if (fabs (np->art_scale_anim - target_art_scale) > 0.0008) {
			double k = 1.0 - exp (-dt * 12.0);
			np->art_scale_anim += (target_art_scale - np->art_scale_anim) * k;
			redraw_art = TRUE;
			still_animating = TRUE;
		} else {
			np->art_scale_anim = target_art_scale;
		}
	}

	/* 2. Smooth Lyrics Reveal Emergence & Kinetic Scroll */
	if (np->mode == NP_MODE_LYRICS) {
		double k_scroll = 1.0 - exp (-dt * 11.5);
		double k_line = 1.0 - exp (-dt * 13.0);

		if (np->lyrics_reveal_t < 0.996) {
			np->lyrics_reveal_t = MIN (1.0, np->lyrics_reveal_t + dt / 0.21);
			redraw_lyrics = TRUE;
			still_animating = TRUE;
		} else {
			np->lyrics_reveal_t = 1.0;
		}

		if (np->lyrics != NULL && np->lyrics->status == NEON_LYRICS_STATUS_SYNCED) {
			if (np->manual_scroll_until_us > 0 && now_us >= np->manual_scroll_until_us) {
				np->manual_scroll_until_us = 0;
				update_target_lyrics_scroll (np);
			}
		}

		if (fabs (np->scroll_y - np->target_scroll_y) > 0.35) {
			np->scroll_y += (np->target_scroll_y - np->scroll_y) * k_scroll;
			redraw_lyrics = TRUE;
			still_animating = TRUE;
		} else if (np->scroll_y != np->target_scroll_y) {
			np->scroll_y = np->target_scroll_y;
			redraw_lyrics = TRUE;
		}

		if (np->layouts != NULL && np->lyrics != NULL &&
		    np->lyrics->status == NEON_LYRICS_STATUS_SYNCED) {
			for (i = 0; i < np->layouts->len; i++) {
				LyricLineLayout *lay = &g_array_index (np->layouts, LyricLineLayout, i);
				double want_op;
				double want_focus;

				if ((int) i == np->active_line) {
					want_op = 1.0;
					want_focus = 1.0;
				} else if (np->active_line >= 0 && (int) i < np->active_line) {
					want_op = 0.28;
					want_focus = 0.0;
				} else {
					int dist = (np->active_line >= 0) ? ((int) i - np->active_line) : (int) i;
					want_op = (dist <= 2) ? 0.44 : 0.34;
					want_focus = 0.0;
				}

				if (fabs (lay->anim_opacity - want_op) > 0.006 ||
				    fabs (lay->anim_focus - want_focus) > 0.008) {
					lay->anim_opacity += (want_op - lay->anim_opacity) * k_line;
					lay->anim_focus += (want_focus - lay->anim_focus) * k_line;
					redraw_lyrics = TRUE;
					still_animating = TRUE;
				} else {
					lay->anim_opacity = want_op;
					lay->anim_focus = want_focus;
				}
			}

			if (np->is_playing && np->active_line < 0 && np->lyrics->lines->len > 0) {
				NeonLyricLine *first = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, 0);
				if (first->time_ms > 1800) {
					np->pulse_phase += dt;
					redraw_lyrics = TRUE;
					still_animating = TRUE;
				}
			} else if (np->is_playing && np->active_line >= 0 &&
				   (guint) np->active_line < np->lyrics->lines->len) {
				NeonLyricLine *cur = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, np->active_line);
				if (cur->text == NULL || cur->text[0] == '\0') {
					np->pulse_phase += dt;
					redraw_lyrics = TRUE;
					still_animating = TRUE;
				}
			}
		} else if (np->lyrics_status == NEON_LYRICS_STATUS_LOADING) {
			np->pulse_phase += dt;
			redraw_lyrics = TRUE;
			still_animating = TRUE;
		}
	}

	if (redraw_art && np->hero_art_area != NULL)
		gtk_widget_queue_draw (np->hero_art_area);
	if (redraw_lyrics && np->lyrics_area != NULL)
		gtk_widget_queue_draw (np->lyrics_area);
	if (redraw_play && np->play_icon_area != NULL)
		gtk_widget_queue_draw (np->play_icon_area);

	if (!still_animating) {
		np->tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void
ensure_vsync_tick (NeonNowPlaying *np)
{
	if (!np->is_active || np->root == NULL)
		return;
	if (np->tick_id == 0) {
		np->last_frame_us = 0;
		np->tick_id = gtk_widget_add_tick_callback (np->root, on_frame_tick, np, NULL);
	}
}

static void
stop_vsync_tick (NeonNowPlaying *np)
{
	if (np->tick_id != 0 && np->root != NULL) {
		gtk_widget_remove_tick_callback (np->root, np->tick_id);
		np->tick_id = 0;
	}
}

/* ---------- Queue View with Cached Rounded Album Art Thumbnails ---------- */

static gboolean
on_queue_thumb_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	QueueRowCtx *rc = (QueueRowCtx *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	int side = MIN (w, h);
	cairo_surface_t *surf;

	if (side <= 4 || rc == NULL || !rc->alive || rc->np == NULL)
		return FALSE;

	if (rc->cached_surf != NULL) {
		surf = rc->cached_surf;
	} else {
		if (rc->np->shared_queue_fallback == NULL)
			rc->np->shared_queue_fallback = create_rounded_art_surface (NULL, 40, 6.0);
		surf = rc->np->shared_queue_fallback;
	}

	if (surf != NULL) {
		int sw = cairo_image_surface_get_width (surf);
		cairo_set_source_surface (cr, surf, (w - sw) * 0.5, (h - sw) * 0.5);
		cairo_paint (cr);
	}
	return FALSE;
}

static void
on_queue_row_art_cb (RBExtDBKey *key, RBExtDBKey *store_key, const char *filename, GValue *data, gpointer user_data)
{
	QueueRowCtx *rc = (QueueRowCtx *) user_data;
	if (rc == NULL || !rc->alive)
		return;
	if (data != NULL && G_VALUE_HOLDS (data, GDK_TYPE_PIXBUF)) {
		GdkPixbuf *px = GDK_PIXBUF (g_value_get_object (data));
		if (px != NULL) {
			g_clear_pointer (&rc->cached_surf, cairo_surface_destroy);
			rc->cached_surf = create_rounded_art_surface (px, 40, 6.0);
			if (rc->art_area != NULL && GTK_IS_WIDGET (rc->art_area))
				gtk_widget_queue_draw (rc->art_area);
		}
	}
}

static gboolean
on_queue_art_batch_idle (gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int dispatched = 0;

	if (np->queue_row_ctxs == NULL || np->art_store == NULL) {
		np->queue_art_idle_id = 0;
		return G_SOURCE_REMOVE;
	}

	while (np->queue_art_next_idx < np->queue_row_ctxs->len && dispatched < 3) {
		QueueRowCtx *rc = (QueueRowCtx *) g_ptr_array_index (np->queue_row_ctxs, np->queue_art_next_idx);
		np->queue_art_next_idx++;
		if (rc != NULL && rc->alive && !rc->art_requested && rc->entry != NULL) {
			RBExtDBKey *key = rhythmdb_entry_create_ext_db_key (rc->entry, RHYTHMDB_PROP_ALBUM);
			rc->art_requested = TRUE;
			rb_ext_db_request (np->art_store, key,
					   (RBExtDBRequestCallback) on_queue_row_art_cb,
					   rc, NULL);
			rb_ext_db_key_free (key);
			dispatched++;
		}
	}

	if (np->queue_art_next_idx >= np->queue_row_ctxs->len) {
		np->queue_art_idle_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void
on_queue_row_clicked (GtkButton *btn, gpointer user_data)
{
	QueueRowCtx *rc = (QueueRowCtx *) user_data;
	if (rc == NULL || !rc->alive || rc->np == NULL || rc->entry == NULL)
		return;
	rb_shell_player_play_entry (rc->np->player, rc->entry, rc->source);
}

static void
clear_queue_row_ctxs (NeonNowPlaying *np)
{
	guint i;

	if (np->queue_art_idle_id != 0) {
		g_source_remove (np->queue_art_idle_id);
		np->queue_art_idle_id = 0;
	}
	np->queue_art_next_idx = 0;

	if (np->queue_row_ctxs == NULL)
		return;
	for (i = 0; i < np->queue_row_ctxs->len; i++) {
		QueueRowCtx *rc = (QueueRowCtx *) g_ptr_array_index (np->queue_row_ctxs, i);
		rc->alive = FALSE;
		if (rc->art_requested && np->art_store != NULL)
			rb_ext_db_cancel_requests (np->art_store, (RBExtDBRequestCallback) on_queue_row_art_cb, rc);
		if (rc->entry != NULL)
			rhythmdb_entry_unref (rc->entry);
		g_clear_object (&rc->source);
		g_clear_pointer (&rc->cached_surf, cairo_surface_destroy);
		g_free (rc);
	}
	g_ptr_array_set_size (np->queue_row_ctxs, 0);
}

static void
append_queue_track_row (NeonNowPlaying *np, RhythmDBEntry *entry, RBSource *source)
{
	QueueRowCtx *rc;
	GtkWidget *btn;
	GtkWidget *hbox;
	GtkWidget *grip;
	GtkWidget *vbox;
	GtkWidget *title_lbl;
	GtkWidget *artist_lbl;
	GtkWidget *dur_lbl;
	const char *title;
	const char *artist;
	gint64 dur_sec;
	g_autofree char *dur_str = NULL;

	title = rhythmdb_entry_get_string (entry, RHYTHMDB_PROP_TITLE);
	artist = rhythmdb_entry_get_string (entry, RHYTHMDB_PROP_ARTIST);
	dur_sec = (gint64) rhythmdb_entry_get_ulong (entry, RHYTHMDB_PROP_DURATION);
	dur_str = format_mm_ss (dur_sec * 1000, FALSE);

	rc = g_new0 (QueueRowCtx, 1);
	rc->np = np;
	rc->entry = rhythmdb_entry_ref (entry);
	rc->source = source != NULL ? g_object_ref (source) : NULL;
	rc->alive = TRUE;
	g_ptr_array_add (np->queue_row_ctxs, rc);

	btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (btn), FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (btn), "neon-queue-row");

	hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);

	grip = gtk_image_new_from_icon_name ("open-menu-symbolic", GTK_ICON_SIZE_MENU);
	gtk_style_context_add_class (gtk_widget_get_style_context (grip), "neon-queue-grip");
	gtk_box_pack_start (GTK_BOX (hbox), grip, FALSE, FALSE, 0);

	rc->art_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (rc->art_area, 40, 40);
	gtk_widget_set_valign (rc->art_area, GTK_ALIGN_CENTER);
	g_signal_connect (rc->art_area, "draw", G_CALLBACK (on_queue_thumb_draw), rc);
	gtk_box_pack_start (GTK_BOX (hbox), rc->art_area, FALSE, FALSE, 0);

	vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
	gtk_widget_set_hexpand (vbox, TRUE);
	gtk_widget_set_valign (vbox, GTK_ALIGN_CENTER);

	title_lbl = gtk_label_new ((title != NULL && *title != '\0') ? title : _("Unknown Track"));
	gtk_label_set_xalign (GTK_LABEL (title_lbl), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (title_lbl), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (title_lbl), "neon-upnext-title");

	artist_lbl = gtk_label_new ((artist != NULL && *artist != '\0') ? artist : _("Unknown Artist"));
	gtk_label_set_xalign (GTK_LABEL (artist_lbl), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (artist_lbl), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (artist_lbl), "neon-upnext-artist");

	dur_lbl = gtk_label_new (dur_str);
	gtk_widget_set_valign (dur_lbl, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (dur_lbl), "neon-upnext-dur");

	gtk_box_pack_start (GTK_BOX (vbox), title_lbl, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (vbox), artist_lbl, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (hbox), vbox, TRUE, TRUE, 0);
	gtk_box_pack_end (GTK_BOX (hbox), dur_lbl, FALSE, FALSE, 0);
	gtk_container_add (GTK_CONTAINER (btn), hbox);

	g_signal_connect (btn, "clicked", G_CALLBACK (on_queue_row_clicked), rc);
	gtk_box_pack_start (GTK_BOX (np->queue_list_box), btn, FALSE, FALSE, 0);
}

static void
rebuild_queue_view (NeonNowPlaying *np)
{
	GList *children;
	GList *l;
	RBSource *queue_src = NULL;
	RBSource *src = NULL;
	int added = 0;
	const int max_items = 14;

	if (np->queue_list_box == NULL)
		return;

	if (np->queue_prewarm_id != 0) {
		g_source_remove (np->queue_prewarm_id);
		np->queue_prewarm_id = 0;
	}

	clear_queue_row_ctxs (np);

	children = gtk_container_get_children (GTK_CONTAINER (np->queue_list_box));
	for (l = children; l != NULL; l = l->next)
		gtk_widget_destroy (GTK_WIDGET (l->data));
	g_list_free (children);

	/* Update "Playing from ..." subtitle */
	src = rb_shell_player_get_playing_source (np->player);
	if (src == NULL)
		src = rb_shell_player_get_active_source (np->player);
	if (np->queue_source_lbl != NULL) {
		g_autofree char *src_name = NULL;
		g_autofree char *from_txt = NULL;
		if (src != NULL)
			g_object_get (src, "name", &src_name, NULL);
		from_txt = g_strdup_printf (_("Playing from %s"),
					    (src_name != NULL && *src_name != '\0') ? src_name : _("Music"));
		gtk_label_set_text (GTK_LABEL (np->queue_source_lbl), from_txt);
	}

	/* 1. Play Queue entries first */
	g_object_get (np->player, "queue-source", &queue_src, NULL);
	if (queue_src != NULL) {
		RhythmDBQueryModel *qmodel = NULL;
		GtkTreeIter iter;
		g_object_get (queue_src, "query-model", &qmodel, NULL);
		if (qmodel != NULL && gtk_tree_model_get_iter_first (GTK_TREE_MODEL (qmodel), &iter)) {
			do {
				RhythmDBEntry *e = rhythmdb_query_model_iter_to_entry (qmodel, &iter);
				if (e != NULL) {
					if (e != np->entry) {
						append_queue_track_row (np, e, queue_src);
						added++;
					}
					rhythmdb_entry_unref (e);
				}
			} while (added < max_items && gtk_tree_model_iter_next (GTK_TREE_MODEL (qmodel), &iter));
		}
		g_clear_object (&qmodel);
		g_object_unref (queue_src);
	}

	/* 2. Upcoming songs from playing/active source */
	if (src != NULL && added < max_items) {
		RhythmDBQueryModel *model = NULL;
		GtkTreeIter iter;
		gboolean have_iter = FALSE;

		g_object_get (src, "query-model", &model, NULL);
		if (model != NULL) {
			if (np->entry != NULL && rhythmdb_query_model_entry_to_iter (model, np->entry, &iter))
				have_iter = gtk_tree_model_iter_next (GTK_TREE_MODEL (model), &iter);
			else
				have_iter = gtk_tree_model_get_iter_first (GTK_TREE_MODEL (model), &iter);

			while (have_iter && added < max_items) {
				RhythmDBEntry *e = rhythmdb_query_model_iter_to_entry (model, &iter);
				if (e != NULL) {
					if (e != np->entry) {
						append_queue_track_row (np, e, src);
						added++;
					}
					rhythmdb_entry_unref (e);
				}
				have_iter = gtk_tree_model_iter_next (GTK_TREE_MODEL (model), &iter);
			}
			g_object_unref (model);
		}
	}

	if (added == 0) {
		GtkWidget *empty = gtk_label_new (_("No upcoming songs in queue"));
		gtk_style_context_add_class (gtk_widget_get_style_context (empty), "neon-upnext-empty");
		gtk_box_pack_start (GTK_BOX (np->queue_list_box), empty, FALSE, FALSE, 12);
	}

	gtk_widget_show_all (np->queue_list_box);
	np->queue_dirty = FALSE;

	/* Stagger album-art fetches across idle frames so opening Queue never hitches */
	if (np->queue_row_ctxs->len > 0) {
		np->queue_art_next_idx = 0;
		np->queue_art_idle_id = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
							 on_queue_art_batch_idle,
							 np, NULL);
	}
}

static gboolean
on_queue_prewarm_timeout (gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	np->queue_prewarm_id = 0;
	if (np->is_active && np->queue_dirty)
		rebuild_queue_view (np);
	return G_SOURCE_REMOVE;
}

static void
schedule_queue_prewarm (NeonNowPlaying *np)
{
	if (np->queue_prewarm_id != 0)
		g_source_remove (np->queue_prewarm_id);
	np->queue_prewarm_id = g_timeout_add_full (G_PRIORITY_LOW, 180,
						   on_queue_prewarm_timeout,
						   np, NULL);
}

/* ---------- Mode Switching & Sync ---------- */

static void
set_np_mode (NeonNowPlaying *np, NeonNPMode mode)
{
	const char *child_name;
	gboolean compact_hdr;

	np->mode = mode;

	if (mode == NP_MODE_LYRICS) {
		child_name = "lyrics";
		compact_hdr = TRUE;
		np->lyrics_reveal_t = 0.0; /* Emerge cleanly from bottom Lyrics icon */
		np->manual_scroll_until_us = 0;
		update_target_lyrics_scroll (np);
		np->scroll_y = np->target_scroll_y;
	} else if (mode == NP_MODE_QUEUE) {
		child_name = "queue";
		compact_hdr = TRUE;
		if (np->queue_dirty)
			rebuild_queue_view (np);
	} else {
		child_name = "art";
		compact_hdr = FALSE;
	}

	gtk_revealer_set_reveal_child (GTK_REVEALER (np->compact_revealer), compact_hdr);
	if (np->lyrics_tools_revealer != NULL)
		gtk_revealer_set_reveal_child (GTK_REVEALER (np->lyrics_tools_revealer), mode == NP_MODE_LYRICS);
	gtk_stack_set_visible_child_name (GTK_STACK (np->mode_stack), child_name);

	np->syncing_dock = TRUE;
	gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (np->dock_lyrics_btn), mode == NP_MODE_LYRICS);
	gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (np->dock_queue_btn), mode == NP_MODE_QUEUE);
	np->syncing_dock = FALSE;

	if (np->dock_lyrics_icon != NULL)
		gtk_widget_queue_draw (np->dock_lyrics_icon);

	sync_live_preview_bar (np);
	ensure_vsync_tick (np);
}

static void
on_dock_lyrics_toggled (GtkToggleButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (np->syncing_dock)
		return;
	if (gtk_toggle_button_get_active (btn))
		set_np_mode (np, NP_MODE_LYRICS);
	else
		set_np_mode (np, NP_MODE_ART);
}

static void
on_dock_queue_toggled (GtkToggleButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (np->syncing_dock)
		return;
	if (gtk_toggle_button_get_active (btn))
		set_np_mode (np, NP_MODE_QUEUE);
	else
		set_np_mode (np, NP_MODE_ART);
}

static void
on_preview_clicked (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (np->mode != NP_MODE_LYRICS)
		set_np_mode (np, NP_MODE_LYRICS);
}

/* ---------- Lyrics Fetching & Load .lrc ---------- */

static void
apply_lyrics_result (NeonNowPlaying *np, NeonLyricsResult *res)
{
	g_clear_pointer (&np->lyrics, neon_lyrics_result_free);
	np->lyrics = res;
	np->lyrics_status = (res != NULL) ? res->status : NEON_LYRICS_STATUS_NOT_FOUND;
	np->cached_layout_width = -1;
	clear_lyrics_layouts (np);
	np->active_line = neon_lyrics_find_active_index (np->lyrics, np->position_ms);
	np->hovered_line = -1;
	np->scroll_y = 0.0;
	np->target_scroll_y = 0.0;
	np->manual_scroll_until_us = 0;

	sync_live_preview_bar (np);
	if (np->lyrics_area != NULL)
		gtk_widget_queue_draw (np->lyrics_area);
	ensure_vsync_tick (np);
}

static void
on_lyrics_fetched (NeonLyricsResult *result, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	apply_lyrics_result (np, result);
}

static void
trigger_lyrics_fetch (NeonNowPlaying *np, gboolean bypass_cache)
{
	const char *uri;
	const char *title;
	const char *artist;
	const char *album;
	gint64 dur_sec;

	if (np->lyrics_cancel != NULL) {
		g_cancellable_cancel (np->lyrics_cancel);
		g_clear_object (&np->lyrics_cancel);
	}

	g_clear_pointer (&np->lyrics, neon_lyrics_result_free);
	clear_lyrics_layouts (np);
	np->cached_layout_width = -1;
	np->active_line = -1;
	np->hovered_line = -1;
	np->scroll_y = 0.0;
	np->target_scroll_y = 0.0;

	if (np->entry == NULL) {
		np->lyrics_status = NEON_LYRICS_STATUS_IDLE;
		sync_live_preview_bar (np);
		if (np->lyrics_area != NULL)
			gtk_widget_queue_draw (np->lyrics_area);
		return;
	}

	np->lyrics_status = NEON_LYRICS_STATUS_LOADING;
	sync_live_preview_bar (np);
	if (np->lyrics_area != NULL)
		gtk_widget_queue_draw (np->lyrics_area);
	ensure_vsync_tick (np);

	uri = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_LOCATION);
	title = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_TITLE);
	artist = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_ARTIST);
	album = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_ALBUM);
	dur_sec = (gint64) rhythmdb_entry_get_ulong (np->entry, RHYTHMDB_PROP_DURATION);

	np->lyrics_cancel = g_cancellable_new ();
	neon_lyrics_fetch_async (uri, title, artist, album, dur_sec,
				 bypass_cache, np->lyrics_cancel,
				 on_lyrics_fetched, np);
}

static void
on_refresh_lyrics_clicked (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	trigger_lyrics_fetch (np, TRUE);
}

static void
on_load_lrc_clicked (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	GtkWidget *dlg;
	GtkFileFilter *filter;

	if (np->entry == NULL)
		return;

	dlg = gtk_file_chooser_dialog_new (_("Load Lyrics File (.lrc / .txt)"),
					   np->window,
					   GTK_FILE_CHOOSER_ACTION_OPEN,
					   _("_Cancel"), GTK_RESPONSE_CANCEL,
					   _("_Open"), GTK_RESPONSE_ACCEPT,
					   NULL);

	filter = gtk_file_filter_new ();
	gtk_file_filter_set_name (filter, _("Lyrics files (*.lrc, *.txt)"));
	gtk_file_filter_add_pattern (filter, "*.lrc");
	gtk_file_filter_add_pattern (filter, "*.LRC");
	gtk_file_filter_add_pattern (filter, "*.txt");
	gtk_file_chooser_add_filter (GTK_FILE_CHOOSER (dlg), filter);

	if (gtk_dialog_run (GTK_DIALOG (dlg)) == GTK_RESPONSE_ACCEPT) {
		g_autofree char *path = gtk_file_chooser_get_filename (GTK_FILE_CHOOSER (dlg));
		g_autofree char *raw = NULL;
		gsize len = 0;

		if (path != NULL && g_file_get_contents (path, &raw, &len, NULL) && len > 0) {
			const char *title = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_TITLE);
			const char *artist = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_ARTIST);
			NeonLyricsResult *res = neon_lyrics_parse_text (raw, "Synced Lyrics · Custom .lrc");
			if (res->status != NEON_LYRICS_STATUS_NOT_FOUND) {
				neon_lyrics_save_cache (title, artist, raw,
							res->status == NEON_LYRICS_STATUS_SYNCED);
				apply_lyrics_result (np, res);
			} else {
				neon_lyrics_result_free (res);
			}
		}
	}

	gtk_widget_destroy (dlg);
}

/* ---------- Album Art & Player Sync ---------- */

static void
on_art_received (RBExtDBKey *key, RBExtDBKey *store_key, const char *filename, GValue *data, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	GdkPixbuf *pixbuf = NULL;

	if (np->entry == NULL)
		return;
	if (!rhythmdb_entry_matches_ext_db_key (np->db, np->entry, store_key))
		return;

	if (data != NULL && G_VALUE_HOLDS (data, GDK_TYPE_PIXBUF))
		pixbuf = GDK_PIXBUF (g_value_get_object (data));

	g_clear_object (&np->art_pixbuf);
	if (pixbuf != NULL)
		np->art_pixbuf = g_object_ref (pixbuf);

	extract_palette_and_blur (np, np->art_pixbuf);

	if (np->hero_art_area != NULL) gtk_widget_queue_draw (np->hero_art_area);
	if (np->mini_art_area != NULL) gtk_widget_queue_draw (np->mini_art_area);
	if (np->queue_now_art != NULL) gtk_widget_queue_draw (np->queue_now_art);
	if (np->root != NULL) gtk_widget_queue_draw (np->root);
}

static void
on_art_added (RBExtDB *db, RBExtDBKey *key, const char *filename, GValue *data, gpointer user_data)
{
	on_art_received (key, key, filename, data, user_data);
}

static void
sync_play_button (NeonNowPlaying *np)
{
	if (np->play_btn == NULL)
		return;
	gtk_widget_set_tooltip_text (np->play_btn,
				     np->is_playing ? _("Pause playback") : _("Play current track"));
	if (!np->is_active)
		np->play_morph_t = np->is_playing ? 1.0 : 0.0;
	if (np->play_icon_area != NULL)
		gtk_widget_queue_draw (np->play_icon_area);
}

static void
sync_time_ui (NeonNowPlaying *np)
{
	g_autofree char *el_str = NULL;
	g_autofree char *rem_str = NULL;

	if (np->duration_ms > 0) {
		gint64 rem = MAX (0, np->duration_ms - np->position_ms);
		el_str = format_mm_ss (np->position_ms, FALSE);
		rem_str = format_mm_ss (rem, TRUE);

		if (!np->scrubbing && np->seek_scale != NULL) {
			gtk_widget_set_sensitive (np->seek_scale, TRUE);
			gtk_range_set_range (GTK_RANGE (np->seek_scale), 0.0, (double) np->duration_ms / 1000.0);
			gtk_range_set_value (GTK_RANGE (np->seek_scale), (double) np->position_ms / 1000.0);
		}
	} else {
		el_str = g_strdup ("0:00");
		rem_str = g_strdup ("-0:00");
		if (!np->scrubbing && np->seek_scale != NULL) {
			gtk_widget_set_sensitive (np->seek_scale, FALSE);
			gtk_range_set_range (GTK_RANGE (np->seek_scale), 0.0, 1.0);
			gtk_range_set_value (GTK_RANGE (np->seek_scale), 0.0);
		}
	}

	if (np->elapsed_label != NULL)
		gtk_label_set_text (GTK_LABEL (np->elapsed_label), el_str);
	if (np->remaining_label != NULL)
		gtk_label_set_text (GTK_LABEL (np->remaining_label), rem_str);
}

static void
sync_quality_badge (NeonNowPlaying *np)
{
	const char *media;
	const char *uri;
	gulong bitrate;
	g_autofree char *badge = NULL;

	if (np->quality_label == NULL)
		return;

	if (np->entry == NULL) {
		gtk_label_set_text (GTK_LABEL (np->quality_label), "");
		return;
	}

	media = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_MEDIA_TYPE);
	uri = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_LOCATION);
	bitrate = rhythmdb_entry_get_ulong (np->entry, RHYTHMDB_PROP_BITRATE);

	if ((media != NULL && (strstr (media, "flac") != NULL || strstr (media, "alac") != NULL || strstr (media, "wav") != NULL)) ||
	    (uri != NULL && (g_str_has_suffix (uri, ".flac") || g_str_has_suffix (uri, ".FLAC") || g_str_has_suffix (uri, ".wav")))) {
		badge = g_strdup ("Lossless");
	} else if (bitrate >= 256) {
		badge = g_strdup_printf ("High quality · %lu kbps", bitrate);
	} else {
		badge = g_strdup ("High quality");
	}
	gtk_label_set_text (GTK_LABEL (np->quality_label), badge);
}

static void
sync_entry (NeonNowPlaying *np, RhythmDBEntry *entry)
{
	if (np->entry != NULL) {
		rhythmdb_entry_unref (np->entry);
		np->entry = NULL;
	}
	if (entry != NULL)
		np->entry = rhythmdb_entry_ref (entry);

	np->position_ms = 0;

	if (np->entry != NULL) {
		const char *title = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_TITLE);
		const char *artist = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_ARTIST);
		const char *safe_title = (title != NULL && *title != '\0') ? title : _("Unknown Track");
		const char *safe_artist = (artist != NULL && *artist != '\0') ? artist : _("Unknown Artist");
		RBExtDBKey *key;

		np->duration_ms = (gint64) rhythmdb_entry_get_ulong (np->entry, RHYTHMDB_PROP_DURATION) * 1000;

		gtk_label_set_text (GTK_LABEL (np->mini_title_lbl), safe_title);
		gtk_label_set_text (GTK_LABEL (np->mini_artist_lbl), safe_artist);
		gtk_label_set_text (GTK_LABEL (np->hero_title_lbl), safe_title);
		gtk_label_set_text (GTK_LABEL (np->hero_artist_lbl), safe_artist);
		gtk_label_set_text (GTK_LABEL (np->queue_now_title), safe_title);
		gtk_label_set_text (GTK_LABEL (np->queue_now_artist), safe_artist);

		g_clear_object (&np->art_pixbuf);
		extract_palette_and_blur (np, NULL);
		key = rhythmdb_entry_create_ext_db_key (np->entry, RHYTHMDB_PROP_ALBUM);
		if (np->art_key != NULL)
			rb_ext_db_key_free (np->art_key);
		np->art_key = rb_ext_db_key_copy (key);
		rb_ext_db_request (np->art_store, key,
				   (RBExtDBRequestCallback) on_art_received,
				   np, NULL);
		rb_ext_db_key_free (key);
	} else {
		np->duration_ms = 0;
		gtk_label_set_text (GTK_LABEL (np->mini_title_lbl), _("Not Playing"));
		gtk_label_set_text (GTK_LABEL (np->mini_artist_lbl), _("NEON Music"));
		gtk_label_set_text (GTK_LABEL (np->hero_title_lbl), _("Not Playing"));
		gtk_label_set_text (GTK_LABEL (np->hero_artist_lbl), _("Select a track from your library"));
		gtk_label_set_text (GTK_LABEL (np->queue_now_title), _("Not Playing"));
		gtk_label_set_text (GTK_LABEL (np->queue_now_artist), "");
		g_clear_object (&np->art_pixbuf);
		extract_palette_and_blur (np, NULL);
	}

	sync_time_ui (np);
	sync_quality_badge (np);
	trigger_lyrics_fetch (np, FALSE);
	np->queue_dirty = TRUE;
	if (np->mode == NP_MODE_QUEUE)
		rebuild_queue_view (np);
	else if (np->is_active)
		schedule_queue_prewarm (np);

	if (np->hero_art_area != NULL) gtk_widget_queue_draw (np->hero_art_area);
	if (np->mini_art_area != NULL) gtk_widget_queue_draw (np->mini_art_area);
	if (np->queue_now_art != NULL) gtk_widget_queue_draw (np->queue_now_art);
	if (np->root != NULL) gtk_widget_queue_draw (np->root);
}

static void
on_playing_song_changed (RBShellPlayer *player, RhythmDBEntry *entry, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	sync_entry (np, entry);
}

static void
on_playing_changed (RBShellPlayer *player, gboolean playing, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	gboolean changed = (np->is_playing != playing);
	np->is_playing = playing;
	if (changed && np->is_active)
		np->play_pulse_t = 0.0;
	sync_play_button (np);
	ensure_vsync_tick (np);
}

static void
on_elapsed_nano_changed (RBShellPlayer *player, gint64 elapsed_ns, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int new_active;

	if (elapsed_ns < 0)
		return;

	np->position_ms = elapsed_ns / 1000000;
	sync_time_ui (np);

	if (np->lyrics != NULL && np->lyrics->status == NEON_LYRICS_STATUS_SYNCED) {
		new_active = neon_lyrics_find_active_index (np->lyrics, np->position_ms);
		if (new_active != np->active_line) {
			np->active_line = new_active;
			update_target_lyrics_scroll (np);
			sync_live_preview_bar (np);
			ensure_vsync_tick (np);
		}
	}
}

static void
on_player_volume_notify (RBShellPlayer *player, GParamSpec *pspec, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	double vol = 1.0;

	if (np->syncing_volume || np->vol_scale == NULL)
		return;
	if (rb_shell_player_get_volume (player, &vol, NULL)) {
		np->syncing_volume = TRUE;
		gtk_range_set_value (GTK_RANGE (np->vol_scale), CLAMP (vol, 0.0, 1.0));
		np->syncing_volume = FALSE;
	}
}

static void
on_vol_scale_changed (GtkRange *range, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (np->syncing_volume)
		return;
	np->syncing_volume = TRUE;
	rb_shell_player_set_volume (np->player, gtk_range_get_value (range), NULL);
	np->syncing_volume = FALSE;
}

static gboolean
on_seek_press (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	np->scrubbing = TRUE;
	return FALSE;
}

static gboolean
on_seek_release (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	double val = gtk_range_get_value (GTK_RANGE (widget));
	np->scrubbing = FALSE;
	if (np->entry != NULL && np->duration_ms > 0) {
		rb_shell_player_set_playing_time (np->player, (guint) MAX (0.0, val), NULL);
		np->position_ms = (gint64) (val * 1000.0);
		np->manual_scroll_until_us = 0;
		sync_time_ui (np);
		ensure_vsync_tick (np);
	}
	return FALSE;
}

static void
on_seek_value_changed (GtkRange *range, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (!np->scrubbing)
		return;
	{
		gint64 preview_ms = (gint64) (gtk_range_get_value (range) * 1000.0);
		gint64 rem = MAX (0, np->duration_ms - preview_ms);
		g_autofree char *el_str = format_mm_ss (preview_ms, FALSE);
		g_autofree char *rem_str = format_mm_ss (rem, TRUE);
		gtk_label_set_text (GTK_LABEL (np->elapsed_label), el_str);
		gtk_label_set_text (GTK_LABEL (np->remaining_label), rem_str);
	}
}

/* ---------- Chrome & Window Controls ---------- */

static gboolean
on_topbar_button_press (GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (event->button != 1)
		return FALSE;

	if (event->type == GDK_2BUTTON_PRESS) {
		if (gdk_window_get_state (gtk_widget_get_window (GTK_WIDGET (np->window))) & GDK_WINDOW_STATE_MAXIMIZED)
			gtk_window_unmaximize (np->window);
		else
			gtk_window_maximize (np->window);
		return TRUE;
	}

	if (event->type == GDK_BUTTON_PRESS) {
		gtk_window_begin_move_drag (np->window,
					    event->button,
					    (gint) event->x_root,
					    (gint) event->y_root,
					    event->time);
		return TRUE;
	}
	return FALSE;
}

static void
on_wc_close (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	gtk_window_close (np->window);
}

static void
on_wc_minimize (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	gtk_window_iconify (np->window);
}

static void
on_wc_maximize (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (gdk_window_get_state (gtk_widget_get_window (GTK_WIDGET (np->window))) & GDK_WINDOW_STATE_MAXIMIZED)
		gtk_window_unmaximize (np->window);
	else
		gtk_window_maximize (np->window);
}

static GtkWidget *
make_wc_button (const char *cls, const char *icon_name, GCallback cb, NeonNowPlaying *np)
{
	GtkWidget *btn = gtk_button_new ();
	GtkWidget *img = gtk_image_new_from_icon_name (icon_name, GTK_ICON_SIZE_MENU);
	gtk_button_set_image (GTK_BUTTON (btn), img);
	gtk_button_set_always_show_image (GTK_BUTTON (btn), TRUE);
	gtk_button_set_focus_on_click (GTK_BUTTON (btn), FALSE);
	gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (btn), "titlebutton");
	gtk_style_context_add_class (gtk_widget_get_style_context (btn), "neon-wc-btn");
	gtk_style_context_add_class (gtk_widget_get_style_context (btn), cls);
	g_signal_connect (btn, "clicked", cb, np);
	return btn;
}

static void
populate_wc_box (GtkWidget *box, gboolean macos_left_order, NeonNowPlaying *np)
{
	GList *children = gtk_container_get_children (GTK_CONTAINER (box));
	GList *l;
	for (l = children; l != NULL; l = l->next)
		gtk_widget_destroy (GTK_WIDGET (l->data));
	g_list_free (children);

	if (macos_left_order) {
		gtk_box_pack_start (GTK_BOX (box), make_wc_button ("close", "window-close-symbolic", G_CALLBACK (on_wc_close), np), FALSE, FALSE, 0);
		gtk_box_pack_start (GTK_BOX (box), make_wc_button ("minimize", "window-minimize-symbolic", G_CALLBACK (on_wc_minimize), np), FALSE, FALSE, 0);
		gtk_box_pack_start (GTK_BOX (box), make_wc_button ("maximize", "window-maximize-symbolic", G_CALLBACK (on_wc_maximize), np), FALSE, FALSE, 0);
	} else {
		gtk_box_pack_start (GTK_BOX (box), make_wc_button ("minimize", "window-minimize-symbolic", G_CALLBACK (on_wc_minimize), np), FALSE, FALSE, 0);
		gtk_box_pack_start (GTK_BOX (box), make_wc_button ("maximize", "window-maximize-symbolic", G_CALLBACK (on_wc_maximize), np), FALSE, FALSE, 0);
		gtk_box_pack_start (GTK_BOX (box), make_wc_button ("close", "window-close-symbolic", G_CALLBACK (on_wc_close), np), FALSE, FALSE, 0);
	}
	gtk_widget_show_all (box);
}

void
neon_nowplaying_refresh_chrome (NeonNowPlaying *np)
{
	gboolean right;

	if (np == NULL)
		return;
	right = neon_theme_is_buttons_right ();
	if (right) {
		gtk_widget_hide (np->wc_left_box);
		populate_wc_box (np->wc_right_box, FALSE, np);
		gtk_widget_show (np->wc_right_box);
	} else {
		gtk_widget_hide (np->wc_right_box);
		populate_wc_box (np->wc_left_box, TRUE, np);
		gtk_widget_show (np->wc_left_box);
	}
}

static void
on_back_clicked (GtkButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	if (np->on_close != NULL)
		np->on_close (np->close_data);
}

static GtkWidget *
make_np_icon_btn (const char *icon_name,
		  int         pixel_size,
		  const char *tooltip,
		  const char *action_name,
		  gboolean    is_toggle,
		  const char *extra_class)
{
	GtkWidget *btn = is_toggle ? gtk_toggle_button_new () : gtk_button_new ();
	GtkWidget *img = gtk_image_new_from_icon_name (icon_name, GTK_ICON_SIZE_MENU);
	if (pixel_size > 0)
		gtk_image_set_pixel_size (GTK_IMAGE (img), pixel_size);
	gtk_button_set_image (GTK_BUTTON (btn), img);
	gtk_button_set_always_show_image (GTK_BUTTON (btn), TRUE);
	gtk_button_set_focus_on_click (GTK_BUTTON (btn), FALSE);
	gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (btn), "neon-np-btn");
	if (extra_class != NULL)
		gtk_style_context_add_class (gtk_widget_get_style_context (btn), extra_class);
	if (tooltip != NULL)
		gtk_widget_set_tooltip_text (btn, tooltip);
	if (action_name != NULL)
		gtk_actionable_set_action_name (GTK_ACTIONABLE (btn), action_name);
	return btn;
}

/* ---------- Public Lifecycle ---------- */

NeonNowPlaying *
neon_nowplaying_new (RBShellPlayer           *player,
		     RhythmDB                *db,
		     GtkWindow               *window,
		     NeonNowPlayingCloseFunc  on_close,
		     gpointer                 close_data)
{
	NeonNowPlaying *np;
	GtkWidget *main_vbox;
	GtkWidget *top_hbox;
	GtkWidget *compact_box;
	GtkWidget *compact_meta;
	GtkWidget *compact_actions;
	GtkWidget *lyrics_tools_box;
	GtkWidget *art_page;
	GtkWidget *art_meta_row;
	GtkWidget *art_meta_vbox;
	GtkWidget *queue_page;
	GtkWidget *queue_title;
	GtkWidget *queue_now_lbl;
	GtkWidget *queue_now_row;
	GtkWidget *queue_now_meta;
	GtkWidget *queue_next_lbl;
	GtkWidget *queue_scroll;
	GtkWidget *deck_vbox;
	GtkWidget *time_row;
	GtkWidget *transport_row;
	GtkWidget *vol_row;
	GtkWidget *vol_lo;
	GtkWidget *vol_hi;
	GtkWidget *dock_row;
	GtkWidget *order_pill;
	g_autofree char *host_str = NULL;
	RhythmDBEntry *cur_entry;
	gboolean playing = FALSE;
	double vol = 1.0;

	np = g_new0 (NeonNowPlaying, 1);
	np->player = g_object_ref (player);
	np->db = g_object_ref (db);
	np->window = window;
	np->on_close = on_close;
	np->close_data = close_data;
	np->mode = NP_MODE_LYRICS;
	np->lyrics_reveal_t = 1.0;
	np->active_line = -1;
	np->hovered_line = -1;
	np->art_scale_anim = 0.91;
	np->play_morph_t = 0.0;
	np->play_pulse_t = 1.0;
	np->queue_dirty = TRUE;
	np->queue_row_ctxs = g_ptr_array_new ();
	set_default_palette (np);

	np->art_store = rb_ext_db_new ("album-art");
	np->sig_art_added = g_signal_connect (np->art_store, "added",
					      G_CALLBACK (on_art_added), np);

	/* Root canvas with cached warm blurred album-art backdrop */
	np->root = gtk_event_box_new ();
	gtk_widget_set_app_paintable (np->root, TRUE);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->root), "neon-nowplaying-view");
	g_signal_connect (np->root, "draw", G_CALLBACK (on_backdrop_draw), np);

	main_vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_container_add (GTK_CONTAINER (np->root), main_vbox);

	/* Top Minimal Strip: centered draggable sheet bar + window controls */
	np->top_bar = gtk_event_box_new ();
	gtk_event_box_set_visible_window (GTK_EVENT_BOX (np->top_bar), FALSE);
	gtk_widget_add_events (np->top_bar, GDK_BUTTON_PRESS_MASK);
	g_signal_connect (np->top_bar, "button-press-event", G_CALLBACK (on_topbar_button_press), np);

	top_hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_style_context_add_class (gtk_widget_get_style_context (top_hbox), "neon-np-topbar");
	gtk_container_add (GTK_CONTAINER (np->top_bar), top_hbox);

	np->wc_left_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 7);
	gtk_widget_set_valign (np->wc_left_box, GTK_ALIGN_CENTER);
	gtk_box_pack_start (GTK_BOX (top_hbox), np->wc_left_box, FALSE, FALSE, 0);

	np->grab_zone = gtk_event_box_new ();
	gtk_event_box_set_visible_window (GTK_EVENT_BOX (np->grab_zone), TRUE);
	gtk_widget_set_app_paintable (np->grab_zone, TRUE);
	gtk_widget_set_size_request (np->grab_zone, 180, 32);
	gtk_widget_set_halign (np->grab_zone, GTK_ALIGN_CENTER);
	gtk_widget_set_valign (np->grab_zone, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text (np->grab_zone, _("Drag down to reveal Library (or press Esc)"));
	gtk_style_context_add_class (gtk_widget_get_style_context (np->grab_zone), "neon-np-grab-zone");
	gtk_widget_add_events (np->grab_zone,
			       GDK_ENTER_NOTIFY_MASK |
			       GDK_LEAVE_NOTIFY_MASK |
			       GDK_BUTTON_PRESS_MASK |
			       GDK_BUTTON_RELEASE_MASK |
			       GDK_POINTER_MOTION_MASK);
	g_signal_connect (np->grab_zone, "enter-notify-event", G_CALLBACK (on_grab_enter), np);
	g_signal_connect (np->grab_zone, "leave-notify-event", G_CALLBACK (on_grab_leave), np);
	g_signal_connect (np->grab_zone, "button-press-event", G_CALLBACK (on_grab_press), np);
	g_signal_connect (np->grab_zone, "motion-notify-event", G_CALLBACK (on_grab_motion), np);
	g_signal_connect (np->grab_zone, "button-release-event", G_CALLBACK (on_grab_release), np);
	g_signal_connect (np->grab_zone, "grab-broken-event", G_CALLBACK (on_grab_broken), np);

	np->grab_pill = gtk_drawing_area_new ();
	gtk_widget_set_size_request (np->grab_pill, 96, 20);
	gtk_widget_set_halign (np->grab_pill, GTK_ALIGN_CENTER);
	gtk_widget_set_valign (np->grab_pill, GTK_ALIGN_CENTER);
	g_signal_connect (np->grab_pill, "draw", G_CALLBACK (on_grab_pill_draw), np);
	gtk_container_add (GTK_CONTAINER (np->grab_zone), np->grab_pill);
	gtk_box_set_center_widget (GTK_BOX (top_hbox), np->grab_zone);

	np->wc_right_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 7);
	gtk_widget_set_valign (np->wc_right_box, GTK_ALIGN_CENTER);
	gtk_box_pack_end (GTK_BOX (top_hbox), np->wc_right_box, FALSE, FALSE, 0);

	gtk_box_pack_start (GTK_BOX (main_vbox), np->top_bar, FALSE, FALSE, 0);

	/* Centered Vertical Apple Music Column */
	np->center_col = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_halign (np->center_col, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request (np->center_col, 560, -1);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->center_col), "neon-np-column");
	gtk_box_pack_start (GTK_BOX (main_vbox), np->center_col, TRUE, TRUE, 0);

	/* Compact Track Header (visible in Lyrics & Queue modes, hides in Hero Art mode) */
	np->compact_revealer = gtk_revealer_new ();
	gtk_revealer_set_transition_type (GTK_REVEALER (np->compact_revealer),
					  GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
	gtk_revealer_set_transition_duration (GTK_REVEALER (np->compact_revealer), 180);
	gtk_revealer_set_reveal_child (GTK_REVEALER (np->compact_revealer), TRUE);

	compact_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_style_context_add_class (gtk_widget_get_style_context (compact_box), "neon-np-compact-hdr");

	np->mini_art_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (np->mini_art_area, 48, 48);
	gtk_widget_set_valign (np->mini_art_area, GTK_ALIGN_CENTER);
	g_signal_connect (np->mini_art_area, "draw", G_CALLBACK (on_mini_art_draw), np);
	gtk_box_pack_start (GTK_BOX (compact_box), np->mini_art_area, FALSE, FALSE, 0);

	compact_meta = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_valign (compact_meta, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand (compact_meta, TRUE);
	np->mini_title_lbl = gtk_label_new (_("Not Playing"));
	gtk_label_set_xalign (GTK_LABEL (np->mini_title_lbl), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->mini_title_lbl), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->mini_title_lbl), "neon-np-compact-title");
	np->mini_artist_lbl = gtk_label_new (_("NEON Music"));
	gtk_label_set_xalign (GTK_LABEL (np->mini_artist_lbl), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->mini_artist_lbl), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->mini_artist_lbl), "neon-np-compact-artist");
	gtk_box_pack_start (GTK_BOX (compact_meta), np->mini_title_lbl, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (compact_meta), np->mini_artist_lbl, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (compact_box), compact_meta, TRUE, TRUE, 0);

	compact_actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_valign (compact_actions, GTK_ALIGN_CENTER);

	np->lyrics_tools_revealer = gtk_revealer_new ();
	gtk_revealer_set_transition_type (GTK_REVEALER (np->lyrics_tools_revealer),
					  GTK_REVEALER_TRANSITION_TYPE_CROSSFADE);
	gtk_revealer_set_transition_duration (GTK_REVEALER (np->lyrics_tools_revealer), 150);
	gtk_revealer_set_reveal_child (GTK_REVEALER (np->lyrics_tools_revealer), TRUE);

	lyrics_tools_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
	np->lyrics_refresh_btn = make_np_icon_btn ("view-refresh-symbolic", 15,
						   _("Reload Lyrics — re-fetch synced lyrics from track tags or online"),
						   NULL, FALSE, "neon-np-top-icon-btn");
	g_signal_connect (np->lyrics_refresh_btn, "clicked", G_CALLBACK (on_refresh_lyrics_clicked), np);

	np->lyrics_load_btn = make_np_icon_btn ("document-open-symbolic", 15,
						_("Import Lyrics — load a local .lrc or .txt lyrics file for this song"),
						NULL, FALSE, "neon-np-top-icon-btn");
	g_signal_connect (np->lyrics_load_btn, "clicked", G_CALLBACK (on_load_lrc_clicked), np);

	gtk_box_pack_start (GTK_BOX (lyrics_tools_box), np->lyrics_refresh_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (lyrics_tools_box), np->lyrics_load_btn, FALSE, FALSE, 0);
	gtk_container_add (GTK_CONTAINER (np->lyrics_tools_revealer), lyrics_tools_box);

	np->mini_lib_btn = make_np_icon_btn ("view-grid-symbolic", 15,
					     _("Open Full Library — return to songs, albums, and playlists"),
					     NULL, FALSE, "neon-np-top-icon-btn");
	g_signal_connect (np->mini_lib_btn, "clicked", G_CALLBACK (on_back_clicked), np);

	gtk_box_pack_start (GTK_BOX (compact_actions), np->lyrics_tools_revealer, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (compact_actions), np->mini_lib_btn, FALSE, FALSE, 0);
	gtk_box_pack_end (GTK_BOX (compact_box), compact_actions, FALSE, FALSE, 0);

	gtk_container_add (GTK_CONTAINER (np->compact_revealer), compact_box);
	gtk_box_pack_start (GTK_BOX (np->center_col), np->compact_revealer, FALSE, FALSE, 0);

	/* Middle 3-Mode Stage Stack */
	np->mode_stack = gtk_stack_new ();
	gtk_stack_set_transition_type (GTK_STACK (np->mode_stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
	gtk_stack_set_transition_duration (GTK_STACK (np->mode_stack), 160);
	gtk_widget_set_vexpand (np->mode_stack, TRUE);
	gtk_box_pack_start (GTK_BOX (np->center_col), np->mode_stack, TRUE, TRUE, 0);

	/* --- Page 0: Hero Artwork Focus --- */
	art_page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_valign (art_page, GTK_ALIGN_CENTER);

	np->hero_art_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (np->hero_art_area, 340, 340);
	gtk_widget_set_halign (np->hero_art_area, GTK_ALIGN_CENTER);
	g_signal_connect (np->hero_art_area, "draw", G_CALLBACK (on_hero_art_draw), np);
	gtk_box_pack_start (GTK_BOX (art_page), np->hero_art_area, FALSE, FALSE, 0);

	art_meta_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_margin_start (art_meta_row, 14);
	gtk_widget_set_margin_end (art_meta_row, 14);
	gtk_widget_set_margin_top (art_meta_row, 6);
	art_meta_vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
	np->hero_title_lbl = gtk_label_new (_("Not Playing"));
	gtk_label_set_xalign (GTK_LABEL (np->hero_title_lbl), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->hero_title_lbl), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->hero_title_lbl), "neon-np-title");
	np->hero_artist_lbl = gtk_label_new (_("Select a track from your library"));
	gtk_label_set_xalign (GTK_LABEL (np->hero_artist_lbl), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->hero_artist_lbl), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->hero_artist_lbl), "neon-np-subtitle");
	gtk_box_pack_start (GTK_BOX (art_meta_vbox), np->hero_title_lbl, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (art_meta_vbox), np->hero_artist_lbl, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (art_meta_row), art_meta_vbox, TRUE, TRUE, 0);
	gtk_box_pack_start (GTK_BOX (art_page), art_meta_row, FALSE, FALSE, 0);
	gtk_stack_add_named (GTK_STACK (np->mode_stack), art_page, "art");

	/* --- Page 1: Apple Music Blurred-Depth Synced Lyrics --- */
	np->lyrics_overlay = gtk_overlay_new ();
	np->lyrics_area = gtk_drawing_area_new ();
	gtk_widget_set_hexpand (np->lyrics_area, TRUE);
	gtk_widget_set_vexpand (np->lyrics_area, TRUE);
	gtk_widget_add_events (np->lyrics_area,
			       GDK_POINTER_MOTION_MASK |
			       GDK_LEAVE_NOTIFY_MASK |
			       GDK_BUTTON_PRESS_MASK |
			       GDK_SCROLL_MASK |
			       GDK_SMOOTH_SCROLL_MASK);
	g_signal_connect (np->lyrics_area, "draw", G_CALLBACK (on_lyrics_draw), np);
	g_signal_connect (np->lyrics_area, "motion-notify-event", G_CALLBACK (on_lyrics_motion), np);
	g_signal_connect (np->lyrics_area, "leave-notify-event", G_CALLBACK (on_lyrics_leave), np);
	g_signal_connect (np->lyrics_area, "button-press-event", G_CALLBACK (on_lyrics_button_press), np);
	g_signal_connect (np->lyrics_area, "scroll-event", G_CALLBACK (on_lyrics_scroll), np);
	gtk_container_add (GTK_CONTAINER (np->lyrics_overlay), np->lyrics_area);
	gtk_stack_add_named (GTK_STACK (np->mode_stack), np->lyrics_overlay, "lyrics");

	/* --- Page 2: Apple Music Queue / Playing Next --- */
	queue_page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
	gtk_style_context_add_class (gtk_widget_get_style_context (queue_page), "neon-queue-page");

	queue_title = gtk_label_new (_("Queue"));
	gtk_label_set_xalign (GTK_LABEL (queue_title), 0.0f);
	gtk_style_context_add_class (gtk_widget_get_style_context (queue_title), "neon-queue-title");
	gtk_box_pack_start (GTK_BOX (queue_page), queue_title, FALSE, FALSE, 0);

	np->queue_source_lbl = gtk_label_new (_("Playing from Music"));
	gtk_label_set_xalign (GTK_LABEL (np->queue_source_lbl), 0.0f);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->queue_source_lbl), "neon-queue-sub");
	gtk_box_pack_start (GTK_BOX (queue_page), np->queue_source_lbl, FALSE, FALSE, 0);

	queue_now_lbl = gtk_label_new (_("Now playing"));
	gtk_label_set_xalign (GTK_LABEL (queue_now_lbl), 0.0f);
	gtk_widget_set_margin_top (queue_now_lbl, 8);
	gtk_style_context_add_class (gtk_widget_get_style_context (queue_now_lbl), "neon-queue-sec");
	gtk_box_pack_start (GTK_BOX (queue_page), queue_now_lbl, FALSE, FALSE, 0);

	queue_now_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_style_context_add_class (gtk_widget_get_style_context (queue_now_row), "neon-queue-now-row");
	np->queue_now_art = gtk_drawing_area_new ();
	gtk_widget_set_size_request (np->queue_now_art, 40, 40);
	gtk_widget_set_valign (np->queue_now_art, GTK_ALIGN_CENTER);
	g_signal_connect (np->queue_now_art, "draw", G_CALLBACK (on_mini_art_draw), np);
	gtk_box_pack_start (GTK_BOX (queue_now_row), np->queue_now_art, FALSE, FALSE, 0);

	queue_now_meta = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
	gtk_widget_set_valign (queue_now_meta, GTK_ALIGN_CENTER);
	np->queue_now_title = gtk_label_new (_("Not Playing"));
	gtk_label_set_xalign (GTK_LABEL (np->queue_now_title), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->queue_now_title), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->queue_now_title), "neon-upnext-title");
	np->queue_now_artist = gtk_label_new ("");
	gtk_label_set_xalign (GTK_LABEL (np->queue_now_artist), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->queue_now_artist), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->queue_now_artist), "neon-upnext-artist");
	gtk_box_pack_start (GTK_BOX (queue_now_meta), np->queue_now_title, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (queue_now_meta), np->queue_now_artist, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (queue_now_row), queue_now_meta, TRUE, TRUE, 0);
	gtk_box_pack_start (GTK_BOX (queue_page), queue_now_row, FALSE, FALSE, 0);

	queue_next_lbl = gtk_label_new (_("Playing next"));
	gtk_label_set_xalign (GTK_LABEL (queue_next_lbl), 0.0f);
	gtk_widget_set_margin_top (queue_next_lbl, 8);
	gtk_style_context_add_class (gtk_widget_get_style_context (queue_next_lbl), "neon-queue-sec");
	gtk_box_pack_start (GTK_BOX (queue_page), queue_next_lbl, FALSE, FALSE, 0);

	queue_scroll = gtk_scrolled_window_new (NULL, NULL);
	gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (queue_scroll),
					GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_vexpand (queue_scroll, TRUE);
	np->queue_list_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
	gtk_container_add (GTK_CONTAINER (queue_scroll), np->queue_list_box);
	gtk_box_pack_start (GTK_BOX (queue_page), queue_scroll, TRUE, TRUE, 0);

	gtk_stack_add_named (GTK_STACK (np->mode_stack), queue_page, "queue");

	/* ---------- Persistent Bottom Apple Music Playback Deck ---------- */
	deck_vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_style_context_add_class (gtk_widget_get_style_context (deck_vbox), "neon-np-deck");

	/* Live 1-line active lyric preview / source caption right above seek bar */
	np->preview_btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (np->preview_btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (np->preview_btn), FALSE);
	gtk_widget_set_halign (np->preview_btn, GTK_ALIGN_START);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->preview_btn), "neon-np-preview-btn");
	np->preview_lbl = gtk_label_new ("");
	gtk_label_set_xalign (GTK_LABEL (np->preview_lbl), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->preview_lbl), PANGO_ELLIPSIZE_END);
	gtk_container_add (GTK_CONTAINER (np->preview_btn), np->preview_lbl);
	g_signal_connect (np->preview_btn, "clicked", G_CALLBACK (on_preview_clicked), np);
	gtk_box_pack_start (GTK_BOX (deck_vbox), np->preview_btn, FALSE, FALSE, 0);

	/* Full-width sleek seek bar */
	np->seek_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 1.0);
	gtk_scale_set_draw_value (GTK_SCALE (np->seek_scale), FALSE);
	gtk_widget_set_can_focus (np->seek_scale, FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->seek_scale), "neon-np-seek");
	g_signal_connect (np->seek_scale, "button-press-event", G_CALLBACK (on_seek_press), np);
	g_signal_connect (np->seek_scale, "button-release-event", G_CALLBACK (on_seek_release), np);
	g_signal_connect (np->seek_scale, "value-changed", G_CALLBACK (on_seek_value_changed), np);
	gtk_box_pack_start (GTK_BOX (deck_vbox), np->seek_scale, FALSE, FALSE, 0);

	/* Time + Quality Badge Row: 2:54   Lossless   -0:22 */
	time_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_margin_top (time_row, 2);
	np->elapsed_label = gtk_label_new ("0:00");
	np->quality_label = gtk_label_new ("");
	np->remaining_label = gtk_label_new ("-0:00");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->elapsed_label), "neon-np-time");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->quality_label), "neon-np-quality");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->remaining_label), "neon-np-time");
	gtk_box_pack_start (GTK_BOX (time_row), np->elapsed_label, FALSE, FALSE, 0);
	gtk_box_set_center_widget (GTK_BOX (time_row), np->quality_label);
	gtk_box_pack_end (GTK_BOX (time_row), np->remaining_label, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (deck_vbox), time_row, FALSE, FALSE, 0);

	/* Big Bold Apple Music Transport Row: Prev  Play/Pause  Next */
	transport_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 42);
	gtk_widget_set_halign (transport_row, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_top (transport_row, 14);
	gtk_widget_set_margin_bottom (transport_row, 10);

	np->prev_btn = make_np_icon_btn ("media-skip-backward-symbolic", 28,
					 _("Previous Track"), "app.play-previous", FALSE, "neon-np-big-skip");

	np->play_btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (np->play_btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (np->play_btn), FALSE);
	gtk_widget_set_valign (np->play_btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->play_btn), "neon-np-btn");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->play_btn), "neon-np-big-play");
	gtk_widget_set_tooltip_text (np->play_btn, _("Play / Pause"));
	gtk_actionable_set_action_name (GTK_ACTIONABLE (np->play_btn), "app.play");
	np->play_icon_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (np->play_icon_area, 52, 52);
	g_signal_connect (np->play_icon_area, "draw", G_CALLBACK (on_play_icon_draw), np);
	gtk_container_add (GTK_CONTAINER (np->play_btn), np->play_icon_area);
	g_signal_connect (np->play_btn, "button-press-event", G_CALLBACK (on_play_btn_press), np);
	g_signal_connect (np->play_btn, "button-release-event", G_CALLBACK (on_play_btn_release), np);
	g_signal_connect (np->play_btn, "clicked", G_CALLBACK (on_play_btn_clicked), np);

	np->next_btn = make_np_icon_btn ("media-skip-forward-symbolic", 28,
					 _("Next Track"), "app.play-next", FALSE, "neon-np-big-skip");

	gtk_box_pack_start (GTK_BOX (transport_row), np->prev_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), np->play_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), np->next_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (deck_vbox), transport_row, FALSE, FALSE, 0);

	/* Full-width sleek Volume Slider */
	vol_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_margin_top (vol_row, 4);
	vol_lo = gtk_image_new_from_icon_name ("audio-volume-low-symbolic", GTK_ICON_SIZE_MENU);
	vol_hi = gtk_image_new_from_icon_name ("audio-volume-high-symbolic", GTK_ICON_SIZE_MENU);
	gtk_style_context_add_class (gtk_widget_get_style_context (vol_lo), "neon-np-vol-icon");
	gtk_style_context_add_class (gtk_widget_get_style_context (vol_hi), "neon-np-vol-icon");

	np->vol_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 0.02);
	gtk_scale_set_draw_value (GTK_SCALE (np->vol_scale), FALSE);
	gtk_widget_set_can_focus (np->vol_scale, FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->vol_scale), "neon-np-vol");
	if (rb_shell_player_get_volume (player, &vol, NULL)) {
		np->syncing_volume = TRUE;
		gtk_range_set_value (GTK_RANGE (np->vol_scale), CLAMP (vol, 0.0, 1.0));
		np->syncing_volume = FALSE;
	}
	g_signal_connect (np->vol_scale, "value-changed", G_CALLBACK (on_vol_scale_changed), np);

	gtk_box_pack_start (GTK_BOX (vol_row), vol_lo, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (vol_row), np->vol_scale, TRUE, TRUE, 0);
	gtk_box_pack_start (GTK_BOX (vol_row), vol_hi, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (deck_vbox), vol_row, FALSE, FALSE, 0);

	/* Bottom Mode Dock: Lyrics Icon | Shuffle & Repeat Pill | Queue Icon */
	dock_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_margin_top (dock_row, 12);
	gtk_widget_set_margin_start (dock_row, 28);
	gtk_widget_set_margin_end (dock_row, 28);

	np->dock_lyrics_btn = gtk_toggle_button_new ();
	gtk_button_set_relief (GTK_BUTTON (np->dock_lyrics_btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (np->dock_lyrics_btn), FALSE);
	gtk_widget_set_valign (np->dock_lyrics_btn, GTK_ALIGN_CENTER);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->dock_lyrics_btn), "neon-np-btn");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->dock_lyrics_btn), "neon-np-dock-btn");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->dock_lyrics_btn), "neon-np-lyrics-dock-btn");
	gtk_widget_set_tooltip_text (np->dock_lyrics_btn, _("Synced Lyrics — toggle live time-synced lyrics (Ctrl+L)"));
	np->dock_lyrics_icon = gtk_drawing_area_new ();
	gtk_widget_set_size_request (np->dock_lyrics_icon, 26, 26);
	g_signal_connect (np->dock_lyrics_icon, "draw", G_CALLBACK (on_dock_lyrics_icon_draw), np);
	gtk_container_add (GTK_CONTAINER (np->dock_lyrics_btn), np->dock_lyrics_icon);
	g_signal_connect (np->dock_lyrics_btn, "toggled", G_CALLBACK (on_dock_lyrics_toggled), np);

	order_pill = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
	gtk_style_context_add_class (gtk_widget_get_style_context (order_pill), "neon-np-order-pill");

	np->dock_shuffle_btn = make_np_icon_btn ("media-playlist-shuffle-symbolic", 15,
						 _("Shuffle — play upcoming songs in random order"),
						 "app.play-shuffle", TRUE, "neon-np-order-btn");
	gtk_actionable_set_action_target_value (GTK_ACTIONABLE (np->dock_shuffle_btn), g_variant_new_boolean (TRUE));

	np->dock_repeat_btn = make_np_icon_btn ("media-playlist-repeat-symbolic", 15,
						_("Repeat — loop the current queue or playlist"),
						"app.play-repeat", TRUE, "neon-np-order-btn");
	gtk_actionable_set_action_target_value (GTK_ACTIONABLE (np->dock_repeat_btn), g_variant_new_boolean (TRUE));

	gtk_box_pack_start (GTK_BOX (order_pill), np->dock_shuffle_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (order_pill), np->dock_repeat_btn, FALSE, FALSE, 0);

	np->dock_queue_btn = make_np_icon_btn ("view-list-symbolic", 17,
					       _("Playing Next — view and jump to upcoming songs in queue"),
					       NULL, TRUE, "neon-np-dock-btn");
	g_signal_connect (np->dock_queue_btn, "toggled", G_CALLBACK (on_dock_queue_toggled), np);

	gtk_box_pack_start (GTK_BOX (dock_row), np->dock_lyrics_btn, FALSE, FALSE, 0);
	gtk_box_set_center_widget (GTK_BOX (dock_row), order_pill);
	gtk_box_pack_end (GTK_BOX (dock_row), np->dock_queue_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (deck_vbox), dock_row, FALSE, FALSE, 0);

	/* Subtle output/desktop caption at bottom */
	host_str = g_strdup_printf ("%s", g_get_real_name () != NULL && g_strcmp0 (g_get_real_name (), "Unknown") != 0
					  ? g_get_real_name () : g_get_host_name ());
	np->device_label = gtk_label_new (host_str);
	gtk_widget_set_margin_top (np->device_label, 8);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->device_label), "neon-np-device");
	gtk_box_pack_start (GTK_BOX (deck_vbox), np->device_label, FALSE, FALSE, 0);

	gtk_box_pack_end (GTK_BOX (np->center_col), deck_vbox, FALSE, FALSE, 0);

	/* Connect RBShellPlayer signals */
	np->sig_song_changed = g_signal_connect (player, "playing-song-changed",
						 G_CALLBACK (on_playing_song_changed), np);
	np->sig_playing_changed = g_signal_connect (player, "playing-changed",
						    G_CALLBACK (on_playing_changed), np);
	np->sig_elapsed_nano = g_signal_connect (player, "elapsed-nano-changed",
						 G_CALLBACK (on_elapsed_nano_changed), np);
	np->sig_volume = g_signal_connect (player, "notify::volume",
					   G_CALLBACK (on_player_volume_notify), np);

	if (rb_shell_player_get_playing (player, &playing, NULL))
		np->is_playing = playing;
	np->art_scale_anim = np->is_playing ? 1.0 : 0.91;
	np->play_morph_t = np->is_playing ? 1.0 : 0.0;
	sync_play_button (np);

	cur_entry = rb_shell_player_get_playing_entry (player);
	if (cur_entry != NULL) {
		sync_entry (np, cur_entry);
		rhythmdb_entry_unref (cur_entry);
	}

	gtk_widget_show_all (np->root);
	neon_nowplaying_refresh_chrome (np);
	set_np_mode (np, NP_MODE_LYRICS);

	return np;
}

GtkWidget *
neon_nowplaying_get_widget (NeonNowPlaying *np)
{
	return (np != NULL) ? np->root : NULL;
}

void
neon_nowplaying_set_active (NeonNowPlaying *np, gboolean active, gboolean show_lyrics)
{
	if (np == NULL)
		return;

	np->is_active = active;
	if (active) {
		np->queue_dirty = TRUE;
		np->play_morph_t = np->is_playing ? 1.0 : 0.0;
		set_np_mode (np, show_lyrics ? NP_MODE_LYRICS : NP_MODE_ART);
		schedule_queue_prewarm (np);
	} else {
		finish_grab_drag (np, FALSE);
		if (np->queue_prewarm_id != 0) {
			g_source_remove (np->queue_prewarm_id);
			np->queue_prewarm_id = 0;
		}
		stop_vsync_tick (np);
	}
}

void
neon_nowplaying_set_sheet_drag_callback (NeonNowPlaying              *np,
					 NeonNowPlayingSheetDragFunc  on_drag,
					 gpointer                     user_data)
{
	if (np == NULL)
		return;
	np->on_sheet_drag = on_drag;
	np->sheet_drag_data = user_data;
}

void
neon_nowplaying_set_sheet_rounded (NeonNowPlaying *np,
				   gboolean        rounded)
{
	if (np == NULL || np->sheet_rounded == rounded)
		return;
	np->sheet_rounded = rounded;
	if (np->root != NULL)
		gtk_widget_queue_draw (np->root);
}

void
neon_nowplaying_toggle_lyrics (NeonNowPlaying *np)
{
	if (np == NULL)
		return;
	set_np_mode (np, np->mode == NP_MODE_LYRICS ? NP_MODE_ART : NP_MODE_LYRICS);
}

void
neon_nowplaying_toggle_queue (NeonNowPlaying *np)
{
	if (np == NULL)
		return;
	set_np_mode (np, np->mode == NP_MODE_QUEUE ? NP_MODE_ART : NP_MODE_QUEUE);
}

gboolean
neon_nowplaying_is_lyrics_visible (NeonNowPlaying *np)
{
	return (np != NULL) ? (np->mode == NP_MODE_LYRICS) : FALSE;
}

void
neon_nowplaying_destroy (NeonNowPlaying *np)
{
	if (np == NULL)
		return;

	finish_grab_drag (np, FALSE);
	stop_vsync_tick (np);
	if (np->queue_prewarm_id != 0) {
		g_source_remove (np->queue_prewarm_id);
		np->queue_prewarm_id = 0;
	}
	clear_queue_row_ctxs (np);
	g_clear_pointer (&np->queue_row_ctxs, g_ptr_array_unref);
	g_clear_pointer (&np->shared_queue_fallback, cairo_surface_destroy);

	if (np->lyrics_cancel != NULL) {
		g_cancellable_cancel (np->lyrics_cancel);
		g_clear_object (&np->lyrics_cancel);
	}
	if (np->player != NULL) {
		if (np->sig_song_changed) g_signal_handler_disconnect (np->player, np->sig_song_changed);
		if (np->sig_playing_changed) g_signal_handler_disconnect (np->player, np->sig_playing_changed);
		if (np->sig_elapsed_nano) g_signal_handler_disconnect (np->player, np->sig_elapsed_nano);
		if (np->sig_volume) g_signal_handler_disconnect (np->player, np->sig_volume);
		g_clear_object (&np->player);
	}
	if (np->art_store != NULL) {
		if (np->sig_art_added) g_signal_handler_disconnect (np->art_store, np->sig_art_added);
		rb_ext_db_cancel_requests (np->art_store, (RBExtDBRequestCallback) on_art_received, np);
		g_clear_object (&np->art_store);
	}
	if (np->art_key != NULL) {
		rb_ext_db_key_free (np->art_key);
		np->art_key = NULL;
	}
	if (np->entry != NULL) {
		rhythmdb_entry_unref (np->entry);
		np->entry = NULL;
	}
	g_clear_object (&np->db);
	g_clear_object (&np->art_pixbuf);
	g_clear_pointer (&np->blur_small, cairo_surface_destroy);
	invalidate_backdrop_cache (np);
	invalidate_art_caches (np);
	g_clear_pointer (&np->lyrics, neon_lyrics_result_free);
	if (np->layouts != NULL) {
		clear_lyrics_layouts (np);
		g_array_unref (np->layouts);
		np->layouts = NULL;
	}
	g_free (np);
}
