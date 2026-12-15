/*
 * neon-nowplaying.c - Fast 60fps Apple Music Now Playing & Synced Lyrics view
 *
 * Key performance architecture:
 *  - Pre-rendered blurred album-art ambient backdrop surface (cached per track/size)
 *  - Pre-scaled rounded hero artwork surface (cached per track/size)
 *  - Pre-shaped PangoLayout per lyric line (zero per-frame shaping/allocations)
 *  - Analytical Hermite edge-fade alpha (zero per-frame cairo_push_group offscreen masks)
 *  - On-demand VSync-locked GdkFrameClock tick callback (0% CPU when idle)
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

typedef struct {
	double r;
	double g;
	double b;
} NeonRGB;

typedef struct {
	double       y;
	double       height;
	double       anim_opacity;
	double       anim_lift;
	PangoLayout *layout;
} LyricLineLayout;

typedef struct {
	NeonNowPlaying *np;
	RhythmDBEntry  *entry;
	RBSource       *source;
} UpNextRowData;

struct _NeonNowPlaying {
	RBShellPlayer *player;
	RhythmDB *db;
	GtkWindow *window;
	RBExtDB *art_store;
	RBExtDBKey *art_key;

	NeonNowPlayingCloseFunc on_close;
	gpointer close_data;

	GtkWidget *root;              /* GtkOverlay with painted ambient backdrop */
	GtkWidget *bg_box;            /* GtkEventBox drawing cached backdrop */
	GtkWidget *top_bar;           /* Transparent floating draggable strip */
	GtkWidget *wc_left_box;
	GtkWidget *wc_right_box;
	GtkWidget *back_btn;          /* Icon-only collapse to Library */
	GtkWidget *library_icon_btn;  /* Icon-only toggle for Up Next drawer right beneath it */
	GtkWidget *lyrics_icon_btn;   /* Icon-only toggle with smooth transition to Lyrics */

	/* Up Next floating drawer directly under the Library icon */
	GtkWidget *upnext_revealer;
	GtkWidget *upnext_list_box;

	/* Main stage */
	GtkWidget *stage_box;
	GtkWidget *left_pane;
	GtkWidget *art_area;
	GtkWidget *title_label;
	GtkWidget *subtitle_label;
	GtkWidget *seek_scale;
	GtkWidget *elapsed_label;
	GtkWidget *remaining_label;
	GtkWidget *shuffle_btn;
	GtkWidget *prev_btn;
	GtkWidget *play_btn;
	GtkWidget *next_btn;
	GtkWidget *repeat_btn;
	GtkWidget *vol_scale;

	/* Right lyrics pane with smooth reveal transition from Lyrics icon */
	GtkWidget *lyrics_revealer;
	GtkWidget *lyrics_container;
	GtkWidget *lyrics_area;
	GtkWidget *lyrics_footer;
	GtkWidget *lyrics_source_lbl;
	GtkWidget *lyrics_refresh_btn;
	GtkWidget *lyrics_load_btn;

	/* Playback state */
	RhythmDBEntry *entry;
	gboolean is_playing;
	gboolean is_active;
	gboolean show_lyrics;
	gboolean show_upnext;
	gboolean scrubbing;
	gboolean syncing_volume;
	gint64 position_ms;
	gint64 duration_ms;

	/* Cached Artwork & Backdrop Surfaces (zero per-frame blur/scale work!) */
	GdkPixbuf *art_pixbuf;
	cairo_surface_t *blur_small;
	cairo_surface_t *cached_backdrop;
	int cached_bg_w;
	int cached_bg_h;
	cairo_surface_t *cached_art_surf;
	int cached_art_side;
	NeonRGB palette[4];
	double art_scale_anim;

	/* Lyrics state & VSync kinetic scroll */
	GCancellable *lyrics_cancel;
	NeonLyricsResult *lyrics;
	NeonLyricsStatus lyrics_status;
	GArray *layouts;              /* LyricLineLayout per line with cached PangoLayout */
	int cached_layout_width;
	double total_lyrics_height;
	int active_line;
	int hovered_line;
	double scroll_y;
	double target_scroll_y;
	double lyrics_reveal_t;       /* 0.0 -> 1.0 smooth icon-to-lyrics emergence */
	double pulse_phase;
	gint64 manual_scroll_until_us;

	/* VSync frame-clock animation state */
	guint tick_id;
	gint64 last_frame_us;

	/* Signal IDs */
	gulong sig_song_changed;
	gulong sig_playing_changed;
	gulong sig_elapsed_nano;
	gulong sig_volume;
	gulong sig_art_added;
};

static void ensure_vsync_tick (NeonNowPlaying *np);
static void rebuild_upnext_list (NeonNowPlaying *np);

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
	np->palette[0].r = 0.14; np->palette[0].g = 0.24; np->palette[0].b = 0.48;
	np->palette[1].r = 0.28; np->palette[1].g = 0.14; np->palette[1].b = 0.42;
	np->palette[2].r = 0.09; np->palette[2].g = 0.30; np->palette[2].b = 0.44;
	np->palette[3].r = 0.12; np->palette[3].g = 0.14; np->palette[3].b = 0.26;
}

static void
invalidate_backdrop_cache (NeonNowPlaying *np)
{
	g_clear_pointer (&np->cached_backdrop, cairo_surface_destroy);
	np->cached_bg_w = 0;
	np->cached_bg_h = 0;
}

static void
invalidate_art_cache (NeonNowPlaying *np)
{
	g_clear_pointer (&np->cached_art_surf, cairo_surface_destroy);
	np->cached_art_side = 0;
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
	invalidate_art_cache (np);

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
		ss = CLAMP (ss * 1.45 + 0.12, 0.25, 0.82);
		ll = CLAMP (ll * 0.72 + 0.08, 0.14, 0.42);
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
	gint64 total_sec;
	gint64 mins;
	gint64 secs;

	if (ms < 0)
		ms = 0;
	total_sec = ms / 1000;
	mins = total_sec / 60;
	secs = total_sec % 60;
	return g_strdup_printf ("%s%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT,
				negative ? "-" : "", mins, secs);
}

/* Pre-render ambient blurred backdrop ONCE per track/resize for <0.2ms repaints */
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

	cairo_set_source_rgb (cr, 0.06, 0.065, 0.09);
	cairo_rectangle (cr, 0, 0, w, h);
	cairo_fill (cr);

	if (np->blur_small != NULL) {
		int sw = cairo_image_surface_get_width (np->blur_small);
		int sh = cairo_image_surface_get_height (np->blur_small);
		double scale = MAX ((double) w / (double) sw, (double) h / (double) sh) * 1.10;
		double ox = ((double) w - (double) sw * scale) * 0.5;
		double oy = ((double) h - (double) sh * scale) * 0.5;

		cairo_save (cr);
		cairo_translate (cr, ox, oy);
		cairo_scale (cr, scale, scale);
		cairo_set_source_surface (cr, np->blur_small, 0, 0);
		cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
		cairo_paint_with_alpha (cr, 0.76);
		cairo_restore (cr);
	}

	rad = MAX ((double) w, (double) h) * 0.65;
	bx[0] = w * 0.22; by[0] = h * 0.24;
	bx[1] = w * 0.78; by[1] = h * 0.26;
	bx[2] = w * 0.28; by[2] = h * 0.78;
	bx[3] = w * 0.76; by[3] = h * 0.76;

	for (i = 0; i < 4; i++) {
		cairo_pattern_t *pat = cairo_pattern_create_radial (bx[i], by[i], 0.0,
								    bx[i], by[i], rad);
		cairo_pattern_add_color_stop_rgba (pat, 0.0,
						   np->palette[i].r,
						   np->palette[i].g,
						   np->palette[i].b,
						   0.48);
		cairo_pattern_add_color_stop_rgba (pat, 1.0,
						   np->palette[i].r,
						   np->palette[i].g,
						   np->palette[i].b,
						   0.0);
		cairo_set_source (cr, pat);
		cairo_rectangle (cr, 0, 0, w, h);
		cairo_fill (cr);
		cairo_pattern_destroy (pat);
	}

	{
		cairo_pattern_t *scrim = cairo_pattern_create_linear (0, 0, 0, h);
		cairo_pattern_add_color_stop_rgba (scrim, 0.0, 0.03, 0.035, 0.055, 0.42);
		cairo_pattern_add_color_stop_rgba (scrim, 0.5, 0.04, 0.045, 0.065, 0.36);
		cairo_pattern_add_color_stop_rgba (scrim, 1.0, 0.02, 0.025, 0.04, 0.52);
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
	cairo_set_source_surface (cr, np->cached_backdrop, 0, 0);
	cairo_paint (cr);
	return FALSE;
}

static void
ensure_cached_art_surface (NeonNowPlaying *np, int target_side)
{
	cairo_t *cr;
	double radius;

	if (np->cached_art_surf != NULL && np->cached_art_side == target_side)
		return;

	g_clear_pointer (&np->cached_art_surf, cairo_surface_destroy);
	np->cached_art_surf = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, target_side, target_side);
	np->cached_art_side = target_side;
	radius = CLAMP (target_side * 0.052, 12.0, 18.0);

	cr = cairo_create (np->cached_art_surf);
	cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);

	cairo_save (cr);
	draw_rounded_rect_path (cr, 0.0, 0.0, (double) target_side, (double) target_side, radius);
	cairo_clip (cr);

	if (np->art_pixbuf != NULL) {
		int pw = gdk_pixbuf_get_width (np->art_pixbuf);
		int ph = gdk_pixbuf_get_height (np->art_pixbuf);
		double sc = MAX ((double) target_side / (double) pw, (double) target_side / (double) ph);
		double dx = ((double) target_side - (double) pw * sc) * 0.5;
		double dy = ((double) target_side - (double) ph * sc) * 0.5;
		cairo_translate (cr, dx, dy);
		cairo_scale (cr, sc, sc);
		gdk_cairo_set_source_pixbuf (cr, np->art_pixbuf, 0, 0);
		cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_GOOD);
		cairo_paint (cr);
	} else {
		cairo_pattern_t *bg = cairo_pattern_create_linear (0, 0, target_side, target_side);
		cairo_pattern_add_color_stop_rgba (bg, 0.0, 1.0, 1.0, 1.0, 0.14);
		cairo_pattern_add_color_stop_rgba (bg, 1.0, 1.0, 1.0, 1.0, 0.06);
		cairo_set_source (cr, bg);
		cairo_paint (cr);
		cairo_pattern_destroy (bg);

		{
			GtkIconTheme *theme = gtk_icon_theme_get_default ();
			int icon_px = (int) CLAMP (target_side * 0.32, 52.0, 100.0);
			g_autoptr (GdkPixbuf) icon = gtk_icon_theme_load_icon (theme,
									       "audio-x-generic-symbolic",
									       icon_px,
									       GTK_ICON_LOOKUP_FORCE_SYMBOLIC,
									       NULL);
			if (icon != NULL) {
				cairo_surface_t *isurf = gdk_cairo_surface_create_from_pixbuf (icon, 1, NULL);
				double ix = ((double) target_side - (double) gdk_pixbuf_get_width (icon)) * 0.5;
				double iy = ((double) target_side - (double) gdk_pixbuf_get_height (icon)) * 0.5;
				cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.42);
				cairo_mask_surface (cr, isurf, ix, iy);
				cairo_surface_destroy (isurf);
			}
		}
	}
	cairo_restore (cr);

	/* Crisp translucent rim highlight */
	draw_rounded_rect_path (cr, 0.5, 0.5, (double) target_side - 1.0, (double) target_side - 1.0, radius);
	cairo_set_line_width (cr, 1.0);
	cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.18);
	cairo_stroke (cr);

	cairo_destroy (cr);
}

static gboolean
on_hero_art_draw (GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	int w = gtk_widget_get_allocated_width (widget);
	int h = gtk_widget_get_allocated_height (widget);
	double pad = 20.0;
	double base_side = MIN ((double) w - pad * 2.0, (double) h - pad * 2.0);
	double side;
	double x, y;
	double radius;
	int cache_px;

	if (base_side <= 16.0)
		return FALSE;

	cache_px = (int) round (base_side);
	ensure_cached_art_surface (np, cache_px);

	side = base_side * np->art_scale_anim;
	x = ((double) w - side) * 0.5;
	y = ((double) h - side) * 0.5;
	radius = CLAMP (side * 0.052, 12.0, 18.0);

	/* Soft clean 2-layer shadow (lightweight!) */
	draw_rounded_rect_path (cr, x - 4.0, y + 10.0, side + 8.0, side + 4.0, radius + 3.0);
	cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, np->is_playing ? 0.22 : 0.15);
	cairo_fill (cr);

	draw_rounded_rect_path (cr, x - 1.0, y + 4.0, side + 2.0, side + 1.0, radius + 1.0);
	cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.16);
	cairo_fill (cr);

	/* Blit cached rounded artwork */
	cairo_save (cr);
	cairo_translate (cr, x, y);
	if (fabs (np->art_scale_anim - 1.0) > 0.001) {
		double sc = side / (double) cache_px;
		cairo_scale (cr, sc, sc);
	}
	cairo_set_source_surface (cr, np->cached_art_surf, 0, 0);
	cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
	cairo_paint (cr);
	cairo_restore (cr);

	return FALSE;
}

/* ---------- Fast Cached-Layout Apple Music Lyrics Engine ---------- */

static void
clear_lyrics_layouts (NeonNowPlaying *np)
{
	guint i;
	if (np->layouts == NULL)
		return;
	for (i = 0; i < np->layouts->len; i++) {
		LyricLineLayout *lay = &g_array_index (np->layouts, LyricLineLayout, i);
		g_clear_object (&lay->layout);
	}
	g_array_set_size (np->layouts, 0);
}

static void
rebuild_lyrics_layout (NeonNowPlaying *np, PangoContext *pctx, int area_width)
{
	guint i;
	double y_cursor = 72.0;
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
	content_w = MAX (180, area_width - 76);

	desc = pango_font_description_from_string (is_synced ? "Inter Bold 22" : "Inter SemiBold 18");
	if (desc == NULL)
		desc = pango_font_description_from_string ("Sans Bold 21");
	bg_desc = pango_font_description_from_string ("Inter SemiBold 16");
	if (bg_desc == NULL)
		bg_desc = pango_font_description_from_string ("Sans SemiBold 16");

	for (i = 0; i < np->lyrics->lines->len; i++) {
		NeonLyricLine *line = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, i);
		LyricLineLayout lay;
		double lh = 40.0;

		memset (&lay, 0, sizeof (lay));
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
			lh = MAX (line->is_bg ? 26.0 : 34.0, (double) ph + 12.0);
			lay.layout = pl;
		} else {
			lh = is_synced ? 44.0 : 22.0;
		}

		lay.y = y_cursor;
		lay.height = lh;
		lay.anim_opacity = is_synced ? ((int) i == np->active_line ? 1.0 : 0.34) : 0.86;
		lay.anim_lift = ((int) i == np->active_line) ? 1.0 : 0.0;
		g_array_append_val (np->layouts, lay);

		y_cursor += lh + (line->is_bg ? 10.0 : (is_synced ? 18.0 : 10.0));
	}

	pango_font_description_free (desc);
	pango_font_description_free (bg_desc);

	np->total_lyrics_height = y_cursor + 240.0;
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
		double desired = lay->y - (double) h * 0.34 + lay->height * 0.5;
		double max_scroll = MAX (0.0, np->total_lyrics_height - (double) h);
		np->target_scroll_y = CLAMP (desired, 0.0, max_scroll);
	} else {
		np->target_scroll_y = 0.0;
	}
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
	double rev_tx;
	double rev_ty;

	if (w <= 20 || h <= 20)
		return FALSE;

	/* Smooth ease-out cubic emergence originating from the top-right Lyrics icon */
	rev_e = 1.0 - pow (1.0 - CLAMP (np->lyrics_reveal_t, 0.0, 1.0), 3.0);
	if (rev_e <= 0.005)
		return FALSE;
	rev_tx = (1.0 - rev_e) * 56.0;
	rev_ty = -(1.0 - rev_e) * 32.0;

	pctx = gtk_widget_get_pango_context (widget);

	cairo_save (cr);
	cairo_translate (cr, rev_tx, rev_ty);

	/* Empty / loading states */
	if (np->entry == NULL ||
	    np->lyrics_status == NEON_LYRICS_STATUS_IDLE ||
	    np->lyrics_status == NEON_LYRICS_STATUS_LOADING ||
	    np->lyrics_status == NEON_LYRICS_STATUS_NOT_FOUND ||
	    np->lyrics == NULL || np->lyrics->lines == NULL || np->lyrics->lines->len == 0) {
		PangoLayout *pl = pango_layout_new (pctx);
		PangoFontDescription *desc = pango_font_description_from_string ("Inter SemiBold 19");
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
		pango_layout_set_width (pl, MAX (160, w - 72) * PANGO_SCALE);
		pango_layout_set_text (pl, msg, -1);
		pango_layout_get_pixel_size (pl, &pw, &ph);

		cairo_set_source_rgba (cr, 1.0, 1.0, 1.0,
				       (np->lyrics_status == NEON_LYRICS_STATUS_LOADING ? 0.72 : 0.48) * rev_e);
		cairo_move_to (cr, (w - MAX (160, w - 72)) * 0.5, (h - ph) * 0.45);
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
		int content_w = MAX (180, w - 76);
		double left_x = 30.0;
		guint i;

		/* Intro dots before first lyric line */
		if (is_synced && np->active_line < 0 && np->lyrics->lines->len > 0) {
			NeonLyricLine *first = (NeonLyricLine *) g_ptr_array_index (np->lyrics->lines, 0);
			if (first->time_ms > 1800) {
				double intro_y = 32.0 - np->scroll_y;
				if (intro_y > -20.0 && intro_y < h + 20.0) {
					draw_pulsing_dots (cr, left_x + 4.0, intro_y,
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

			edge_fade = smoothstep (-8.0, 74.0, center_y) *
				    smoothstep ((double) h + 8.0, (double) h - 84.0, center_y) *
				    rev_e;
			if (edge_fade <= 0.008)
				continue;

			if (lay->layout == NULL) {
				if (is_active) {
					draw_pulsing_dots (cr, left_x + 4.0, center_y,
							   np->pulse_phase, 0.90 * edge_fade);
				}
				continue;
			}

			if (is_hover) {
				draw_rounded_rect_path (cr, left_x - 12.0, draw_y - 4.0,
							content_w + 24.0, lay->height + 4.0, 12.0);
				cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.10 * edge_fade);
				cairo_fill (cr);
			}

			{
				double alpha = is_hover ? MAX (lay->anim_opacity, 0.88) : lay->anim_opacity;
				double x_nudge = line->is_duet ? (-lay->anim_lift * 4.0) : (lay->anim_lift * 4.0);
				if (line->is_bg)
					alpha *= 0.78;
				alpha = CLAMP (alpha * edge_fade, 0.0, 1.0);

				cairo_move_to (cr, left_x + x_nudge, draw_y + 3.0 - lay->anim_lift * 1.5);
				cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, alpha);
				pango_cairo_show_layout (cr, lay->layout);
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

/* ---------- On-Demand VSync GdkFrameClock Tick (0% Idle CPU!) ---------- */

static gboolean
on_frame_tick (GtkWidget *widget, GdkFrameClock *frame_clock, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	gint64 now_us = gdk_frame_clock_get_frame_time (frame_clock);
	double dt;
	double target_art_scale;
	double target_reveal;
	gboolean still_animating = FALSE;
	gboolean redraw_lyrics = FALSE;
	gboolean redraw_art = FALSE;
	guint i;

	if (!np->is_active || !gtk_widget_get_mapped (np->root)) {
		np->tick_id = 0;
		return G_SOURCE_REMOVE;
	}

	dt = (np->last_frame_us > 0) ? (double) (now_us - np->last_frame_us) / 1000000.0 : 0.0166;
	dt = CLAMP (dt, 0.004, 0.05);
	np->last_frame_us = now_us;

	/* 1. Hero Artwork Play/Pause Breathing Scale */
	target_art_scale = np->is_playing ? 1.0 : 0.91;
	if (fabs (np->art_scale_anim - target_art_scale) > 0.0008) {
		double k = 1.0 - exp (-dt * 12.0);
		np->art_scale_anim += (target_art_scale - np->art_scale_anim) * k;
		redraw_art = TRUE;
		still_animating = TRUE;
	} else {
		np->art_scale_anim = target_art_scale;
	}

	/* 2. Icon-to-Lyrics Smooth Emergence Animation */
	target_reveal = np->show_lyrics ? 1.0 : 0.0;
	if (fabs (np->lyrics_reveal_t - target_reveal) > 0.004) {
		double step = dt / 0.22; /* Snappy 220ms transition */
		if (np->lyrics_reveal_t < target_reveal)
			np->lyrics_reveal_t = MIN (target_reveal, np->lyrics_reveal_t + step);
		else
			np->lyrics_reveal_t = MAX (target_reveal, np->lyrics_reveal_t - step);
		redraw_lyrics = TRUE;
		still_animating = TRUE;
	} else {
		np->lyrics_reveal_t = target_reveal;
	}

	/* 3. Lyrics Scroll & Per-Line Opacity/Lift Transitions */
	if (np->show_lyrics || np->lyrics_reveal_t > 0.01) {
		double k_scroll = 1.0 - exp (-dt * 11.0); /* Snappy Apple Music spring scroll */
		double k_line = 1.0 - exp (-dt * 13.0);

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
				double want_lift;

				if ((int) i == np->active_line) {
					want_op = 1.0;
					want_lift = 1.0;
				} else if (np->active_line >= 0 && (int) i < np->active_line) {
					want_op = 0.22;
					want_lift = 0.0;
				} else {
					int dist = (np->active_line >= 0) ? ((int) i - np->active_line) : (int) i;
					want_op = (dist <= 2) ? 0.40 : 0.30;
					want_lift = 0.0;
				}

				if (fabs (lay->anim_opacity - want_op) > 0.006 ||
				    fabs (lay->anim_lift - want_lift) > 0.006) {
					lay->anim_opacity += (want_op - lay->anim_opacity) * k_line;
					lay->anim_lift += (want_lift - lay->anim_lift) * k_line;
					redraw_lyrics = TRUE;
					still_animating = TRUE;
				} else {
					lay->anim_opacity = want_op;
					lay->anim_lift = want_lift;
				}
			}

			/* Pulse dots only while actively in intro/interlude */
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

	if (redraw_art && np->art_area != NULL)
		gtk_widget_queue_draw (np->art_area);
	if (redraw_lyrics && np->lyrics_area != NULL)
		gtk_widget_queue_draw (np->lyrics_area);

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

/* ---------- Up Next Drawer Directly Under the Library Icon ---------- */

static void
upnext_row_data_free (gpointer data, GClosure *closure)
{
	UpNextRowData *rd = (UpNextRowData *) data;
	if (rd == NULL)
		return;
	if (rd->entry != NULL)
		rhythmdb_entry_unref (rd->entry);
	g_clear_object (&rd->source);
	g_free (rd);
}

static void
on_upnext_song_clicked (GtkButton *btn, gpointer user_data)
{
	UpNextRowData *rd = (UpNextRowData *) user_data;
	if (rd == NULL || rd->np == NULL || rd->entry == NULL)
		return;
	rb_shell_player_play_entry (rd->np->player, rd->entry, rd->source);
	/* Keep Up Next smoothly refreshed to show the new following tracks */
	rebuild_upnext_list (rd->np);
}

static void
append_upnext_entry_row (NeonNowPlaying *np, RhythmDBEntry *entry, RBSource *source, gboolean is_first_next)
{
	GtkWidget *btn;
	GtkWidget *hbox;
	GtkWidget *vbox;
	GtkWidget *title_lbl;
	GtkWidget *artist_lbl;
	GtkWidget *dur_lbl;
	const char *title;
	const char *artist;
	gint64 dur_sec;
	g_autofree char *dur_str = NULL;
	UpNextRowData *rd;

	title = rhythmdb_entry_get_string (entry, RHYTHMDB_PROP_TITLE);
	artist = rhythmdb_entry_get_string (entry, RHYTHMDB_PROP_ARTIST);
	dur_sec = (gint64) rhythmdb_entry_get_ulong (entry, RHYTHMDB_PROP_DURATION);
	dur_str = format_mm_ss (dur_sec * 1000, FALSE);

	btn = gtk_button_new ();
	gtk_button_set_relief (GTK_BUTTON (btn), GTK_RELIEF_NONE);
	gtk_button_set_focus_on_click (GTK_BUTTON (btn), FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (btn), "neon-upnext-row");
	if (is_first_next)
		gtk_style_context_add_class (gtk_widget_get_style_context (btn), "neon-upnext-first");

	hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
	vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
	gtk_widget_set_hexpand (vbox, TRUE);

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

	rd = g_new0 (UpNextRowData, 1);
	rd->np = np;
	rd->entry = rhythmdb_entry_ref (entry);
	rd->source = source != NULL ? g_object_ref (source) : NULL;
	g_signal_connect_data (btn, "clicked", G_CALLBACK (on_upnext_song_clicked),
			       rd, upnext_row_data_free, 0);

	gtk_box_pack_start (GTK_BOX (np->upnext_list_box), btn, FALSE, FALSE, 0);
}

static void
rebuild_upnext_list (NeonNowPlaying *np)
{
	GList *children;
	GList *l;
	RBSource *queue_src = NULL;
	RBSource *src = NULL;
	int added = 0;
	const int max_items = 14;

	if (np->upnext_list_box == NULL)
		return;

	children = gtk_container_get_children (GTK_CONTAINER (np->upnext_list_box));
	for (l = children; l != NULL; l = l->next)
		gtk_widget_destroy (GTK_WIDGET (l->data));
	g_list_free (children);

	/* 1. Play Queue entries first (if any) */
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
						append_upnext_entry_row (np, e, queue_src, added == 0);
						added++;
					}
					rhythmdb_entry_unref (e);
				}
			} while (added < max_items && gtk_tree_model_iter_next (GTK_TREE_MODEL (qmodel), &iter));
		}
		g_clear_object (&qmodel);
		g_object_unref (queue_src);
	}

	/* 2. Upcoming songs from the current playing or active source */
	src = rb_shell_player_get_playing_source (np->player);
	if (src == NULL)
		src = rb_shell_player_get_active_source (np->player);

	if (src != NULL && added < max_items) {
		RhythmDBQueryModel *model = NULL;
		GtkTreeIter iter;
		gboolean have_iter = FALSE;

		g_object_get (src, "query-model", &model, NULL);
		if (model != NULL) {
			if (np->entry != NULL && rhythmdb_query_model_entry_to_iter (model, np->entry, &iter)) {
				have_iter = gtk_tree_model_iter_next (GTK_TREE_MODEL (model), &iter);
			} else {
				have_iter = gtk_tree_model_get_iter_first (GTK_TREE_MODEL (model), &iter);
			}

			while (have_iter && added < max_items) {
				RhythmDBEntry *e = rhythmdb_query_model_iter_to_entry (model, &iter);
				if (e != NULL) {
					if (e != np->entry) {
						append_upnext_entry_row (np, e, src, added == 0);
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
		GtkWidget *empty = gtk_label_new (_("No upcoming songs"));
		gtk_style_context_add_class (gtk_widget_get_style_context (empty), "neon-upnext-empty");
		gtk_box_pack_start (GTK_BOX (np->upnext_list_box), empty, FALSE, FALSE, 8);
	}

	gtk_widget_show_all (np->upnext_list_box);
}

static void
set_upnext_open (NeonNowPlaying *np, gboolean open)
{
	np->show_upnext = open;
	if (open)
		rebuild_upnext_list (np);
	if (np->upnext_revealer != NULL)
		gtk_revealer_set_reveal_child (GTK_REVEALER (np->upnext_revealer), open);
	if (np->library_icon_btn != NULL &&
	    gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (np->library_icon_btn)) != open) {
		gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (np->library_icon_btn), open);
	}
}

static void
on_library_icon_toggled (GtkToggleButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	set_upnext_open (np, gtk_toggle_button_get_active (btn));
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

	if (np->lyrics_source_lbl != NULL) {
		if (res != NULL && res->source != NULL && res->source[0] != '\0' &&
		    res->status != NEON_LYRICS_STATUS_NOT_FOUND) {
			gtk_label_set_text (GTK_LABEL (np->lyrics_source_lbl), res->source);
			gtk_widget_show (np->lyrics_source_lbl);
		} else {
			gtk_label_set_text (GTK_LABEL (np->lyrics_source_lbl), "");
			gtk_widget_hide (np->lyrics_source_lbl);
		}
	}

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
		if (np->lyrics_source_lbl != NULL)
			gtk_widget_hide (np->lyrics_source_lbl);
		if (np->lyrics_area != NULL)
			gtk_widget_queue_draw (np->lyrics_area);
		return;
	}

	np->lyrics_status = NEON_LYRICS_STATUS_LOADING;
	if (np->lyrics_source_lbl != NULL) {
		gtk_label_set_text (GTK_LABEL (np->lyrics_source_lbl), _("Searching LRCLIB…"));
		gtk_widget_show (np->lyrics_source_lbl);
	}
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

/* ---------- Album Art Callbacks ---------- */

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

	if (np->art_area != NULL)
		gtk_widget_queue_draw (np->art_area);
	if (np->bg_box != NULL)
		gtk_widget_queue_draw (np->bg_box);
}

static void
on_art_added (RBExtDB *db, RBExtDBKey *key, const char *filename, GValue *data, gpointer user_data)
{
	on_art_received (key, key, filename, data, user_data);
}

/* ---------- Player State Sync ---------- */

static void
sync_play_button (NeonNowPlaying *np)
{
	GtkWidget *img;
	if (np->play_btn == NULL)
		return;
	img = gtk_button_get_image (GTK_BUTTON (np->play_btn));
	if (img != NULL) {
		g_object_set (img, "icon-name",
			      np->is_playing ? "media-playback-pause-symbolic"
					     : "media-playback-start-symbolic",
			      NULL);
	}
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
		const char *album = rhythmdb_entry_get_string (np->entry, RHYTHMDB_PROP_ALBUM);
		g_autofree char *sub = NULL;
		RBExtDBKey *key;

		np->duration_ms = (gint64) rhythmdb_entry_get_ulong (np->entry, RHYTHMDB_PROP_DURATION) * 1000;

		gtk_label_set_text (GTK_LABEL (np->title_label),
				    (title != NULL && *title != '\0') ? title : _("Unknown Track"));

		if (artist != NULL && *artist != '\0' && album != NULL && *album != '\0')
			sub = g_strdup_printf ("%s  —  %s", artist, album);
		else if (artist != NULL && *artist != '\0')
			sub = g_strdup (artist);
		else if (album != NULL && *album != '\0')
			sub = g_strdup (album);
		else
			sub = g_strdup ("");
		gtk_label_set_text (GTK_LABEL (np->subtitle_label), sub);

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
		gtk_label_set_text (GTK_LABEL (np->title_label), _("Not Playing"));
		gtk_label_set_text (GTK_LABEL (np->subtitle_label), _("Select a track from your library"));
		g_clear_object (&np->art_pixbuf);
		extract_palette_and_blur (np, NULL);
	}

	sync_time_ui (np);
	trigger_lyrics_fetch (np, FALSE);
	if (np->show_upnext)
		rebuild_upnext_list (np);

	if (np->art_area != NULL)
		gtk_widget_queue_draw (np->art_area);
	if (np->bg_box != NULL)
		gtk_widget_queue_draw (np->bg_box);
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
	np->is_playing = playing;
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

/* ---------- Chrome, Window Controls & Transitions ---------- */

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
	if (np->upnext_revealer != NULL)
		gtk_widget_set_margin_end (np->upnext_revealer, right ? 92 : 42);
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
	set_upnext_open (np, FALSE);
	if (np->on_close != NULL)
		np->on_close (np->close_data);
}

static void
on_lyrics_icon_toggled (GtkToggleButton *btn, gpointer user_data)
{
	NeonNowPlaying *np = (NeonNowPlaying *) user_data;
	gboolean active = gtk_toggle_button_get_active (btn);

	np->show_lyrics = active;
	gtk_revealer_set_reveal_child (GTK_REVEALER (np->lyrics_revealer), active);
	gtk_widget_set_hexpand (np->left_pane, !active);

	if (active) {
		np->lyrics_reveal_t = 0.0; /* Emerge smoothly from the Lyrics icon */
		np->manual_scroll_until_us = 0;
		update_target_lyrics_scroll (np);
		np->scroll_y = np->target_scroll_y;
	}
	ensure_vsync_tick (np);
}

static GtkWidget *
make_np_icon_btn (const char *icon_name,
		  GtkIconSize icon_size,
		  const char *tooltip,
		  const char *action_name,
		  gboolean    is_toggle,
		  const char *extra_class)
{
	GtkWidget *btn = is_toggle ? gtk_toggle_button_new () : gtk_button_new ();
	GtkWidget *img = gtk_image_new_from_icon_name (icon_name, icon_size);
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
	GtkWidget *left_inner;
	GtkWidget *time_row;
	GtkWidget *transport_row;
	GtkWidget *vol_row;
	GtkWidget *vol_lo;
	GtkWidget *vol_hi;
	GtkWidget *upnext_card;
	GtkWidget *upnext_hdr;
	GtkWidget *upnext_hdr_lbl;
	GtkWidget *upnext_all_btn;
	GtkWidget *upnext_scroll;
	RhythmDBEntry *cur_entry;
	gboolean playing = FALSE;
	double vol = 1.0;

	np = g_new0 (NeonNowPlaying, 1);
	np->player = g_object_ref (player);
	np->db = g_object_ref (db);
	np->window = window;
	np->on_close = on_close;
	np->close_data = close_data;
	np->show_lyrics = TRUE;
	np->lyrics_reveal_t = 1.0;
	np->active_line = -1;
	np->hovered_line = -1;
	np->art_scale_anim = 0.91;
	set_default_palette (np);

	np->art_store = rb_ext_db_new ("album-art");
	np->sig_art_added = g_signal_connect (np->art_store, "added",
					      G_CALLBACK (on_art_added), np);

	/* Root overlay allows the Up Next drawer to slide cleanly right beneath the Library icon */
	np->root = gtk_overlay_new ();
	gtk_style_context_add_class (gtk_widget_get_style_context (np->root), "neon-nowplaying-view");

	/* Backdrop canvas (single cached blit, zero per-frame blur!) */
	np->bg_box = gtk_event_box_new ();
	gtk_widget_set_app_paintable (np->bg_box, TRUE);
	g_signal_connect (np->bg_box, "draw", G_CALLBACK (on_backdrop_draw), np);
	gtk_container_add (GTK_CONTAINER (np->root), np->bg_box);

	main_vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_container_add (GTK_CONTAINER (np->bg_box), main_vbox);

	/* Minimal Icon-Only Floating Top Bar (zero bulky text pills!) */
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

	/* Subtle icon-only collapse chevron to return to full Library */
	np->back_btn = make_np_icon_btn ("go-down-symbolic", GTK_ICON_SIZE_MENU,
					 _("Back to Library (Esc)"), NULL, FALSE, "neon-np-top-icon-btn");
	g_signal_connect (np->back_btn, "clicked", G_CALLBACK (on_back_clicked), np);
	gtk_box_pack_start (GTK_BOX (top_hbox), np->back_btn, FALSE, FALSE, 0);

	/* Top-right cluster: Library/Up-Next icon + Lyrics icon + Window controls */
	np->wc_right_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 7);
	gtk_widget_set_valign (np->wc_right_box, GTK_ALIGN_CENTER);
	gtk_box_pack_end (GTK_BOX (top_hbox), np->wc_right_box, FALSE, FALSE, 0);

	np->lyrics_icon_btn = make_np_icon_btn ("format-justify-left-symbolic", GTK_ICON_SIZE_MENU,
						_("Synced Lyrics (Ctrl+L)"), NULL, TRUE, "neon-np-top-icon-btn");
	gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (np->lyrics_icon_btn), TRUE);
	g_signal_connect (np->lyrics_icon_btn, "toggled", G_CALLBACK (on_lyrics_icon_toggled), np);
	gtk_box_pack_end (GTK_BOX (top_hbox), np->lyrics_icon_btn, FALSE, FALSE, 0);

	np->library_icon_btn = make_np_icon_btn ("view-list-symbolic", GTK_ICON_SIZE_MENU,
						 _("Playing Next & Library"), NULL, TRUE, "neon-np-top-icon-btn");
	g_signal_connect (np->library_icon_btn, "toggled", G_CALLBACK (on_library_icon_toggled), np);
	gtk_box_pack_end (GTK_BOX (top_hbox), np->library_icon_btn, FALSE, FALSE, 0);

	gtk_box_pack_start (GTK_BOX (main_vbox), np->top_bar, FALSE, FALSE, 0);

	/* Main Split Stage (Bigger, roomier Now Playing showcase!) */
	np->stage_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 32);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->stage_box), "neon-np-stage");
	gtk_box_pack_start (GTK_BOX (main_vbox), np->stage_box, TRUE, TRUE, 0);

	/* Left Showcase Column (enlarged for substantial Apple Music feel) */
	np->left_pane = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_valign (np->left_pane, GTK_ALIGN_CENTER);
	gtk_widget_set_halign (np->left_pane, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request (np->left_pane, 412, -1);

	left_inner = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_size_request (left_inner, 384, -1);
	gtk_box_pack_start (GTK_BOX (np->left_pane), left_inner, FALSE, FALSE, 0);

	np->art_area = gtk_drawing_area_new ();
	gtk_widget_set_size_request (np->art_area, 384, 384);
	g_signal_connect (np->art_area, "draw", G_CALLBACK (on_hero_art_draw), np);
	gtk_box_pack_start (GTK_BOX (left_inner), np->art_area, FALSE, FALSE, 0);

	np->title_label = gtk_label_new (_("Not Playing"));
	gtk_label_set_xalign (GTK_LABEL (np->title_label), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->title_label), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->title_label), "neon-np-title");
	gtk_widget_set_margin_start (np->title_label, 20);
	gtk_widget_set_margin_end (np->title_label, 20);
	gtk_widget_set_margin_top (np->title_label, 4);
	gtk_box_pack_start (GTK_BOX (left_inner), np->title_label, FALSE, FALSE, 0);

	np->subtitle_label = gtk_label_new (_("Select a track from your library"));
	gtk_label_set_xalign (GTK_LABEL (np->subtitle_label), 0.0f);
	gtk_label_set_ellipsize (GTK_LABEL (np->subtitle_label), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->subtitle_label), "neon-np-subtitle");
	gtk_widget_set_margin_start (np->subtitle_label, 20);
	gtk_widget_set_margin_end (np->subtitle_label, 20);
	gtk_widget_set_margin_top (np->subtitle_label, 3);
	gtk_box_pack_start (GTK_BOX (left_inner), np->subtitle_label, FALSE, FALSE, 0);

	np->seek_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 1.0);
	gtk_scale_set_draw_value (GTK_SCALE (np->seek_scale), FALSE);
	gtk_widget_set_can_focus (np->seek_scale, FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->seek_scale), "neon-np-seek");
	gtk_widget_set_margin_start (np->seek_scale, 18);
	gtk_widget_set_margin_end (np->seek_scale, 18);
	gtk_widget_set_margin_top (np->seek_scale, 14);
	g_signal_connect (np->seek_scale, "button-press-event", G_CALLBACK (on_seek_press), np);
	g_signal_connect (np->seek_scale, "button-release-event", G_CALLBACK (on_seek_release), np);
	g_signal_connect (np->seek_scale, "value-changed", G_CALLBACK (on_seek_value_changed), np);
	gtk_box_pack_start (GTK_BOX (left_inner), np->seek_scale, FALSE, FALSE, 0);

	time_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_margin_start (time_row, 20);
	gtk_widget_set_margin_end (time_row, 20);
	gtk_widget_set_margin_top (time_row, 2);
	np->elapsed_label = gtk_label_new ("0:00");
	np->remaining_label = gtk_label_new ("-0:00");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->elapsed_label), "neon-np-time");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->remaining_label), "neon-np-time");
	gtk_box_pack_start (GTK_BOX (time_row), np->elapsed_label, FALSE, FALSE, 0);
	gtk_box_pack_end (GTK_BOX (time_row), np->remaining_label, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (left_inner), time_row, FALSE, FALSE, 0);

	transport_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 18);
	gtk_widget_set_halign (transport_row, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_top (transport_row, 16);

	np->shuffle_btn = make_np_icon_btn ("media-playlist-shuffle-symbolic", GTK_ICON_SIZE_MENU,
					    _("Shuffle"), "app.play-shuffle", TRUE, "neon-np-mode-btn");
	gtk_actionable_set_action_target_value (GTK_ACTIONABLE (np->shuffle_btn), g_variant_new_boolean (TRUE));

	np->prev_btn = make_np_icon_btn ("media-skip-backward-symbolic", GTK_ICON_SIZE_LARGE_TOOLBAR,
					 _("Previous"), "app.play-previous", FALSE, "neon-np-skip-btn");
	np->play_btn = make_np_icon_btn ("media-playback-start-symbolic", GTK_ICON_SIZE_LARGE_TOOLBAR,
					 _("Play / Pause"), "app.play", FALSE, "neon-np-play-btn");
	np->next_btn = make_np_icon_btn ("media-skip-forward-symbolic", GTK_ICON_SIZE_LARGE_TOOLBAR,
					 _("Next"), "app.play-next", FALSE, "neon-np-skip-btn");

	np->repeat_btn = make_np_icon_btn ("media-playlist-repeat-symbolic", GTK_ICON_SIZE_MENU,
					   _("Repeat"), "app.play-repeat", TRUE, "neon-np-mode-btn");
	gtk_actionable_set_action_target_value (GTK_ACTIONABLE (np->repeat_btn), g_variant_new_boolean (TRUE));

	gtk_box_pack_start (GTK_BOX (transport_row), np->shuffle_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), np->prev_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), np->play_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), np->next_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (transport_row), np->repeat_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (left_inner), transport_row, FALSE, FALSE, 0);

	vol_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_margin_start (vol_row, 20);
	gtk_widget_set_margin_end (vol_row, 20);
	gtk_widget_set_margin_top (vol_row, 18);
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
	gtk_box_pack_start (GTK_BOX (left_inner), vol_row, FALSE, FALSE, 0);

	gtk_box_pack_start (GTK_BOX (np->stage_box), np->left_pane, FALSE, FALSE, 0);

	/* Right Column: Animated GtkRevealer emerging smoothly from the Lyrics icon */
	np->lyrics_revealer = gtk_revealer_new ();
	gtk_revealer_set_transition_type (GTK_REVEALER (np->lyrics_revealer),
					  GTK_REVEALER_TRANSITION_TYPE_SLIDE_LEFT);
	gtk_revealer_set_transition_duration (GTK_REVEALER (np->lyrics_revealer), 220);
	gtk_revealer_set_reveal_child (GTK_REVEALER (np->lyrics_revealer), TRUE);
	gtk_widget_set_hexpand (np->lyrics_revealer, TRUE);
	gtk_widget_set_vexpand (np->lyrics_revealer, TRUE);

	np->lyrics_container = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_hexpand (np->lyrics_container, TRUE);
	gtk_widget_set_vexpand (np->lyrics_container, TRUE);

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
	gtk_box_pack_start (GTK_BOX (np->lyrics_container), np->lyrics_area, TRUE, TRUE, 0);

	np->lyrics_footer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->lyrics_footer), "neon-np-lyrics-footer");

	np->lyrics_source_lbl = gtk_label_new ("");
	gtk_style_context_add_class (gtk_widget_get_style_context (np->lyrics_source_lbl), "neon-np-lyrics-source");
	gtk_box_pack_start (GTK_BOX (np->lyrics_footer), np->lyrics_source_lbl, FALSE, FALSE, 0);

	np->lyrics_load_btn = gtk_button_new_with_label (_("Load .lrc"));
	gtk_button_set_focus_on_click (GTK_BUTTON (np->lyrics_load_btn), FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->lyrics_load_btn), "neon-np-mini-pill");
	g_signal_connect (np->lyrics_load_btn, "clicked", G_CALLBACK (on_load_lrc_clicked), np);
	gtk_box_pack_end (GTK_BOX (np->lyrics_footer), np->lyrics_load_btn, FALSE, FALSE, 0);

	np->lyrics_refresh_btn = gtk_button_new_with_label (_("Refresh"));
	gtk_button_set_focus_on_click (GTK_BUTTON (np->lyrics_refresh_btn), FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (np->lyrics_refresh_btn), "neon-np-mini-pill");
	g_signal_connect (np->lyrics_refresh_btn, "clicked", G_CALLBACK (on_refresh_lyrics_clicked), np);
	gtk_box_pack_end (GTK_BOX (np->lyrics_footer), np->lyrics_refresh_btn, FALSE, FALSE, 0);

	gtk_box_pack_start (GTK_BOX (np->lyrics_container), np->lyrics_footer, FALSE, FALSE, 0);
	gtk_container_add (GTK_CONTAINER (np->lyrics_revealer), np->lyrics_container);
	gtk_box_pack_start (GTK_BOX (np->stage_box), np->lyrics_revealer, TRUE, TRUE, 0);

	/* Floating Up Next Overlay Card directly underneath the Library icon */
	np->upnext_revealer = gtk_revealer_new ();
	gtk_revealer_set_transition_type (GTK_REVEALER (np->upnext_revealer),
					  GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
	gtk_revealer_set_transition_duration (GTK_REVEALER (np->upnext_revealer), 190);
	gtk_revealer_set_reveal_child (GTK_REVEALER (np->upnext_revealer), FALSE);
	gtk_widget_set_halign (np->upnext_revealer, GTK_ALIGN_END);
	gtk_widget_set_valign (np->upnext_revealer, GTK_ALIGN_START);
	gtk_widget_set_margin_top (np->upnext_revealer, 52);
	gtk_widget_set_margin_end (np->upnext_revealer, 76);

	upnext_card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_size_request (upnext_card, 316, -1);
	gtk_style_context_add_class (gtk_widget_get_style_context (upnext_card), "neon-upnext-card");

	upnext_hdr = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_style_context_add_class (gtk_widget_get_style_context (upnext_hdr), "neon-upnext-header");
	upnext_hdr_lbl = gtk_label_new (_("Playing Next"));
	gtk_label_set_xalign (GTK_LABEL (upnext_hdr_lbl), 0.0f);
	gtk_style_context_add_class (gtk_widget_get_style_context (upnext_hdr_lbl), "neon-upnext-heading");
	gtk_box_pack_start (GTK_BOX (upnext_hdr), upnext_hdr_lbl, TRUE, TRUE, 0);

	upnext_all_btn = gtk_button_new_with_label (_("Open Library"));
	gtk_button_set_focus_on_click (GTK_BUTTON (upnext_all_btn), FALSE);
	gtk_style_context_add_class (gtk_widget_get_style_context (upnext_all_btn), "neon-np-mini-pill");
	g_signal_connect (upnext_all_btn, "clicked", G_CALLBACK (on_back_clicked), np);
	gtk_box_pack_end (GTK_BOX (upnext_hdr), upnext_all_btn, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (upnext_card), upnext_hdr, FALSE, FALSE, 0);

	upnext_scroll = gtk_scrolled_window_new (NULL, NULL);
	gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (upnext_scroll),
					GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (upnext_scroll), 340);
	gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (upnext_scroll), TRUE);

	np->upnext_list_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
	gtk_container_add (GTK_CONTAINER (upnext_scroll), np->upnext_list_box);
	gtk_box_pack_start (GTK_BOX (upnext_card), upnext_scroll, TRUE, TRUE, 0);

	gtk_container_add (GTK_CONTAINER (np->upnext_revealer), upnext_card);
	gtk_overlay_add_overlay (GTK_OVERLAY (np->root), np->upnext_revealer);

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
	sync_play_button (np);

	cur_entry = rb_shell_player_get_playing_entry (player);
	if (cur_entry != NULL) {
		sync_entry (np, cur_entry);
		rhythmdb_entry_unref (cur_entry);
	}

	gtk_widget_show_all (np->root);
	neon_nowplaying_refresh_chrome (np);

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
		set_upnext_open (np, FALSE);
		np->show_lyrics = show_lyrics;
		gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (np->lyrics_icon_btn), show_lyrics);
		gtk_revealer_set_reveal_child (GTK_REVEALER (np->lyrics_revealer), show_lyrics);
		gtk_widget_set_hexpand (np->left_pane, !show_lyrics);
		np->lyrics_reveal_t = show_lyrics ? 0.0 : 0.0;
		np->manual_scroll_until_us = 0;
		update_target_lyrics_scroll (np);
		np->scroll_y = np->target_scroll_y;
		if (np->lyrics_area != NULL)
			gtk_widget_queue_draw (np->lyrics_area);
		ensure_vsync_tick (np);
	} else {
		set_upnext_open (np, FALSE);
		stop_vsync_tick (np);
	}
}

void
neon_nowplaying_toggle_lyrics (NeonNowPlaying *np)
{
	if (np == NULL || np->lyrics_icon_btn == NULL)
		return;
	gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (np->lyrics_icon_btn), !np->show_lyrics);
}

gboolean
neon_nowplaying_is_lyrics_visible (NeonNowPlaying *np)
{
	return (np != NULL) ? np->show_lyrics : FALSE;
}

void
neon_nowplaying_destroy (NeonNowPlaying *np)
{
	if (np == NULL)
		return;

	stop_vsync_tick (np);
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
	invalidate_art_cache (np);
	g_clear_pointer (&np->lyrics, neon_lyrics_result_free);
	if (np->layouts != NULL) {
		clear_lyrics_layouts (np);
		g_array_unref (np->layouts);
		np->layouts = NULL;
	}
	g_free (np);
}
