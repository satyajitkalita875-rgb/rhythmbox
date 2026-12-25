/*
 * neon-theme.c - Live NEON DE macOS Tahoe & Android Material 3 Expressive theme engine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <config.h>

#include "neon-theme.h"

#include <ctype.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum
{
	NEON_THEME_MODE_DARK,
	NEON_THEME_MODE_LIGHT,
	NEON_THEME_MODE_AUTO,
} NeonThemeMode;

typedef enum
{
	NEON_DENSITY_COMPACT,
	NEON_DENSITY_COMFORTABLE,
	NEON_DENSITY_SPACIOUS,
} NeonUiDensity;

typedef enum
{
	NEON_UI_STYLE_MACOS,
	NEON_UI_STYLE_ANDROID,
} NeonUiStyle;

typedef struct
{
	NeonThemeMode theme_mode;
	NeonUiStyle   ui_style;
	char         *accent_color;
	char         *font_family;
	int           font_size;
	NeonUiDensity ui_density;
	gboolean      buttons_right;
	double        corner_radius;
} NeonConfig;

typedef struct
{
	NeonThemeChangedFunc callback;
	gpointer             user_data;
} NeonThemeListener;

typedef struct
{
	GtkCssProvider   *provider;
	GFileMonitor     *dir_monitor;
	GSettings        *desktop_settings;
	gulong            color_scheme_sig;
	guint             reload_timeout_id;
	NeonConfig        config;
	gboolean          effective_light;
	gboolean          initialized;
	GArray           *listeners;
	NeonSidebarColors sidebar_colors;
} NeonThemeState;

static NeonThemeState theme_state = { 0 };

static void
neon_config_clear (NeonConfig *cfg)
{
	g_clear_pointer (&cfg->accent_color, g_free);
	g_clear_pointer (&cfg->font_family, g_free);
}

static void
neon_config_set_defaults (NeonConfig *cfg)
{
	neon_config_clear (cfg);
	cfg->theme_mode = NEON_THEME_MODE_DARK;
	cfg->ui_style = NEON_UI_STYLE_MACOS;
	cfg->accent_color = g_strdup ("#0A84FF");
	cfg->font_family = g_strdup ("Inter");
	cfg->font_size = 11;
	cfg->ui_density = NEON_DENSITY_COMFORTABLE;
	cfg->buttons_right = FALSE;
	cfg->corner_radius = 12.0;
}

static gboolean
is_valid_hex_color (const char *s)
{
	int i;

	if (s == NULL || strlen (s) != 7 || s[0] != '#')
		return FALSE;

	for (i = 1; i < 7; i++) {
		if (!isxdigit ((unsigned char) s[i]))
			return FALSE;
	}
	return TRUE;
}

static char *
parse_toml_string_value (const char *val)
{
	const char *p = val;
	const char *end;
	gsize len;

	while (*p == ' ' || *p == '\t')
		p++;

	if (*p == '"' || *p == '\'') {
		char quote = *p++;
		end = strchr (p, quote);
		if (end == NULL)
			return NULL;
		len = (gsize) (end - p);
		return g_strndup (p, len);
	}

	end = p;
	while (*end != '\0' && *end != '#' && *end != '\r' && *end != '\n')
		end++;
	while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
		end--;

	return g_strndup (p, (gsize) (end - p));
}

static void
sanitize_font_family (char *font)
{
	char *p;

	if (font == NULL)
		return;

	for (p = font; *p != '\0'; p++) {
		if (*p == '"' || *p == '\'' || *p == ';' || *p == '{' || *p == '}' || *p == '\n' || *p == '\r')
			*p = ' ';
	}
	g_strstrip (font);
}

static void
load_neon_config (NeonConfig *cfg)
{
	g_autofree char *config_path = NULL;
	g_autofree char *contents = NULL;
	g_auto (GStrv) lines = NULL;
	g_autofree char *section = g_strdup ("");
	int i;

	neon_config_set_defaults (cfg);

	config_path = g_build_filename (g_get_user_config_dir (), "neon-de", "config.toml", NULL);
	if (!g_file_get_contents (config_path, &contents, NULL, NULL) || contents == NULL)
		return;

	lines = g_strsplit (contents, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_autofree char *line = g_strdup (lines[i]);
		char *eq;
		char *key;
		char *raw_val;

		g_strstrip (line);
		if (line[0] == '\0' || line[0] == '#')
			continue;

		if (line[0] == '[') {
			char *close_bracket = strchr (line, ']');
			if (close_bracket != NULL && line[1] != '[') {
				*close_bracket = '\0';
				g_free (section);
				section = g_strdup (line + 1);
				g_strstrip (section);
			} else if (line[1] == '[') {
				g_free (section);
				section = g_strdup ("array_table");
			}
			continue;
		}

		eq = strchr (line, '=');
		if (eq == NULL)
			continue;

		*eq = '\0';
		key = line;
		raw_val = eq + 1;
		g_strstrip (key);

		if (g_strcmp0 (section, "appearance") == 0) {
			if (g_strcmp0 (key, "theme") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL) {
					if (g_ascii_strcasecmp (val, "neon_light") == 0 ||
					    g_ascii_strcasecmp (val, "light") == 0) {
						cfg->theme_mode = NEON_THEME_MODE_LIGHT;
					} else if (g_ascii_strcasecmp (val, "auto") == 0) {
						cfg->theme_mode = NEON_THEME_MODE_AUTO;
					} else {
						cfg->theme_mode = NEON_THEME_MODE_DARK;
					}
				}
			} else if (g_strcmp0 (key, "ui_style") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL) {
					if (g_ascii_strcasecmp (val, "android") == 0 ||
					    g_ascii_strcasecmp (val, "material_you") == 0 ||
					    g_ascii_strcasecmp (val, "material-you") == 0 ||
					    g_ascii_strcasecmp (val, "material3") == 0) {
						cfg->ui_style = NEON_UI_STYLE_ANDROID;
					} else {
						cfg->ui_style = NEON_UI_STYLE_MACOS;
					}
				}
			} else if (g_strcmp0 (key, "accent_color") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL && is_valid_hex_color (val)) {
					g_free (cfg->accent_color);
					cfg->accent_color = g_steal_pointer (&val);
				}
			} else if (g_strcmp0 (key, "font_family") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL) {
					sanitize_font_family (val);
					if (val[0] != '\0') {
						g_free (cfg->font_family);
						cfg->font_family = g_steal_pointer (&val);
					}
				}
			} else if (g_strcmp0 (key, "font_size") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL) {
					int parsed = (int) g_ascii_strtoll (val, NULL, 10);
					if (parsed >= 9 && parsed <= 18)
						cfg->font_size = parsed;
				}
			} else if (g_strcmp0 (key, "ui_density") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL) {
					if (g_ascii_strcasecmp (val, "compact") == 0)
						cfg->ui_density = NEON_DENSITY_COMPACT;
					else if (g_ascii_strcasecmp (val, "spacious") == 0)
						cfg->ui_density = NEON_DENSITY_SPACIOUS;
					else
						cfg->ui_density = NEON_DENSITY_COMFORTABLE;
				}
			}
		} else if (g_strcmp0 (section, "windows") == 0) {
			if (g_strcmp0 (key, "button_layout") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL) {
					cfg->buttons_right =
						(g_ascii_strcasecmp (val, "right_standard") == 0 ||
						 g_ascii_strcasecmp (val, "right") == 0);
				}
			}
		} else if (g_strcmp0 (section, "effects") == 0) {
			if (g_strcmp0 (key, "corner_radius") == 0) {
				g_autofree char *val = parse_toml_string_value (raw_val);
				if (val != NULL) {
					double parsed = g_ascii_strtod (val, NULL);
					if (parsed >= 0.0 && parsed <= 24.0)
						cfg->corner_radius = parsed;
				}
			}
		}
	}
}

typedef struct
{
	char surface[8];
	char surface_container[8];
	char surface_container_high[8];
	char surface_container_highest[8];
	char card_bg[8];
	char primary[8];
	char on_primary[8];
	char primary_container[8];
	char on_primary_container[8];
	char secondary_container[8];
	char on_secondary_container[8];
	char on_surface[8];
	char on_surface_variant[8];
	char outline_variant[8];
} M3Palette;

static double
m3_clamp01 (double v)
{
	return CLAMP (v, 0.0, 1.0);
}

static void
m3_hsl_to_hex (double h, double s, double l, char out[8])
{
	double c = (1.0 - fabs (2.0 * l - 1.0)) * s;
	double h_mod = fmod (h, 360.0);
	if (h_mod < 0.0)
		h_mod += 360.0;
	double hp = h_mod / 60.0;
	double x = c * (1.0 - fabs (fmod (hp, 2.0) - 1.0));
	double r1 = 0.0, g1 = 0.0, b1 = 0.0;

	switch ((int) hp) {
	case 0: r1 = c; g1 = x; b1 = 0.0; break;
	case 1: r1 = x; g1 = c; b1 = 0.0; break;
	case 2: r1 = 0.0; g1 = c; b1 = x; break;
	case 3: r1 = 0.0; g1 = x; b1 = c; break;
	case 4: r1 = x; g1 = 0.0; b1 = c; break;
	default: r1 = c; g1 = 0.0; b1 = x; break;
	}

	double m = l - c * 0.5;
	int r = (int) lround (m3_clamp01 (r1 + m) * 255.0);
	int g = (int) lround (m3_clamp01 (g1 + m) * 255.0);
	int b = (int) lround (m3_clamp01 (b1 + m) * 255.0);
	g_snprintf (out, 8, "#%02X%02X%02X", r, g, b);
}

static void
m3_palette_from_accent (const char *accent_hex, gboolean light, M3Palette *p)
{
	double r = 10.0 / 255.0;
	double g = 132.0 / 255.0;
	double b = 1.0;
	double max_c, min_c, l, d;
	double h = 210.0;
	double s = 0.0;
	double accent_sat, neutral_sat;

	if (is_valid_hex_color (accent_hex)) {
		unsigned int rv = 10, gv = 132, bv = 255;
		if (sscanf (accent_hex + 1, "%02x%02x%02x", &rv, &gv, &bv) == 3) {
			r = rv / 255.0;
			g = gv / 255.0;
			b = bv / 255.0;
		}
	}

	max_c = MAX (r, MAX (g, b));
	min_c = MIN (r, MIN (g, b));
	l = (max_c + min_c) * 0.5;
	d = max_c - min_c;

	if (fabs (d) >= 1e-6) {
		s = (l > 0.5) ? (d / (2.0 - max_c - min_c)) : (d / (max_c + min_c));
		if (fabs (max_c - r) < 1e-6)
			h = (g - b) / d + (g < b ? 6.0 : 0.0);
		else if (fabs (max_c - g) < 1e-6)
			h = (b - r) / d + 2.0;
		else
			h = (r - g) / d + 4.0;
		h = fmod (h * 60.0 + 360.0, 360.0);
		s = m3_clamp01 (s);
	}

	accent_sat = CLAMP (s, 0.45, 0.92);
	neutral_sat = CLAMP (accent_sat * 0.22, 0.10, 0.22);

	if (light) {
		m3_hsl_to_hex (h, MIN (neutral_sat * 1.15, 0.28), 0.955, p->surface);
		m3_hsl_to_hex (h, MIN (neutral_sat * 1.25, 0.30), 0.915, p->surface_container);
		m3_hsl_to_hex (h, MIN (neutral_sat * 1.20, 0.28), 0.885, p->surface_container_high);
		m3_hsl_to_hex (h, MIN (neutral_sat * 1.15, 0.26), 0.855, p->surface_container_highest);
		m3_hsl_to_hex (h, MIN (neutral_sat * 0.90, 0.22), 0.992, p->card_bg);
		m3_hsl_to_hex (h, CLAMP (accent_sat, 0.62, 0.86), 0.39, p->primary);
		g_strlcpy (p->on_primary, "#FFFFFF", 8);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.88, 0.55, 0.84), 0.87, p->primary_container);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.80, 0.45, 0.78), 0.16, p->on_primary_container);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.38, 0.22, 0.36), 0.875, p->secondary_container);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.42, 0.24, 0.40), 0.18, p->on_secondary_container);
		m3_hsl_to_hex (h, MIN (neutral_sat * 0.85, 0.18), 0.12, p->on_surface);
		m3_hsl_to_hex (h, MIN (neutral_sat * 0.70, 0.16), 0.34, p->on_surface_variant);
		m3_hsl_to_hex (h, MIN (neutral_sat * 0.95, 0.22), 0.82, p->outline_variant);
	} else {
		m3_hsl_to_hex (h, neutral_sat, 0.088, p->surface);
		m3_hsl_to_hex (h, MIN (neutral_sat * 1.12, 0.24), 0.130, p->surface_container);
		m3_hsl_to_hex (h, MIN (neutral_sat * 1.08, 0.22), 0.175, p->surface_container_high);
		m3_hsl_to_hex (h, neutral_sat, 0.230, p->surface_container_highest);
		m3_hsl_to_hex (h, MIN (neutral_sat * 1.08, 0.22), 0.172, p->card_bg);
		m3_hsl_to_hex (h, CLAMP (accent_sat, 0.68, 0.90), 0.74, p->primary);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.82, 0.50, 0.78), 0.15, p->on_primary);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.68, 0.42, 0.68), 0.28, p->primary_container);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.90, 0.60, 0.92), 0.92, p->on_primary_container);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.34, 0.20, 0.34), 0.24, p->secondary_container);
		m3_hsl_to_hex (h, CLAMP (accent_sat * 0.36, 0.20, 0.38), 0.90, p->on_secondary_container);
		m3_hsl_to_hex (h, MIN (neutral_sat * 0.80, 0.16), 0.925, p->on_surface);
		m3_hsl_to_hex (h, MIN (neutral_sat * 0.65, 0.14), 0.73, p->on_surface_variant);
		m3_hsl_to_hex (h, MIN (neutral_sat * 0.90, 0.20), 0.27, p->outline_variant);
	}
}

static char *
build_neon_music_css (const NeonConfig *cfg, gboolean light)
{
	const char *accent = is_valid_hex_color (cfg->accent_color) ? cfg->accent_color : "#0A84FF";
	const char *font = (cfg->font_family != NULL && cfg->font_family[0] != '\0') ? cfg->font_family : "Inter";
	int base_px = CLAMP (cfg->font_size + 2, 11, 17);
	int radius = (int) lround (CLAMP (cfg->corner_radius, 6.0, 20.0));
	int header_min_h = 52;
	int toolbar_pad_v = 7;
	int play_btn_sz = 32;
	const char *win_bg;
	const char *view_bg;
	const char *sidebar_bg;
	const char *sidebar_back;
	const char *sidebar_sel_bg;
	const char *header_bg;
	const char *header_back;
	const char *hud_bg;
	const char *hud_hover_bg;
	const char *card_bg;
	const char *popover_bg;
	const char *fg;
	const char *muted;
	const char *hairline;
	const char *sep_subtle;
	const char *row_hover;
	const char *row_active;
	const char *btn_bg;
	const char *btn_hover;
	const char *btn_border;
	const char *entry_bg;
	const char *floating_bg;
	const char *trough_bg;
	const char *switch_off;
	const char *scroll_thumb;
	const char *scroll_hover;
	const char *backdrop_sel;
	const char *browser_hdr_bg;
	GString *css;

	if (cfg->ui_density == NEON_DENSITY_COMPACT) {
		header_min_h = 46;
		toolbar_pad_v = 5;
		play_btn_sz = 28;
	} else if (cfg->ui_density == NEON_DENSITY_SPACIOUS) {
		header_min_h = 56;
		toolbar_pad_v = 9;
		play_btn_sz = 34;
	}

	/* Authentic NEON DE / macOS Tahoe Music Surface Tokens */
	win_bg         = light ? "#F5F5F7"                   : "#1E1F24";
	view_bg        = light ? "#FFFFFF"                   : "#1F2026";
	sidebar_bg     = light ? "#F1F3F8"                   : "#15161B";
	sidebar_back   = light ? "#ECEEF3"                   : "#181920";
	sidebar_sel_bg = light ? "alpha(@neon_accent, 0.16)" : "alpha(@neon_accent, 0.26)";
	header_bg      = light ? "#F6F7FA"                   : "#25262C";
	header_back    = light ? "#EEEEF2"                   : "#202127";
	hud_bg         = light ? "rgba(0, 0, 0, 0.04)"       : "rgba(255, 255, 255, 0.055)";
	hud_hover_bg   = light ? "rgba(0, 0, 0, 0.055)"      : "rgba(255, 255, 255, 0.075)";
	card_bg        = light ? "#FFFFFF"                   : "#292A30";
	popover_bg     = light ? "#F8F8FA"                   : "#27282E";
	fg             = light ? "#1D1D1F"                   : "#F5F5F7";
	muted          = light ? "#6E6E73"                   : "#98989F";
	hairline       = light ? "rgba(0, 0, 0, 0.09)"       : "rgba(255, 255, 255, 0.095)";
	sep_subtle     = light ? "rgba(0, 0, 0, 0.06)"       : "rgba(255, 255, 255, 0.065)";
	row_hover      = light ? "rgba(0, 0, 0, 0.048)"      : "rgba(255, 255, 255, 0.065)";
	row_active     = light ? "rgba(0, 0, 0, 0.085)"      : "rgba(255, 255, 255, 0.11)";
	btn_bg         = light ? "#FFFFFF"                   : "#34353C";
	btn_hover      = light ? "#EFEFF4"                   : "#40414A";
	btn_border     = light ? "rgba(0, 0, 0, 0.12)"       : "rgba(255, 255, 255, 0.10)";
	entry_bg       = light ? "rgba(0, 0, 0, 0.055)"      : "rgba(255, 255, 255, 0.075)";
	floating_bg    = light ? "rgba(248, 248, 250, 0.94)" : "rgba(38, 39, 45, 0.94)";
	trough_bg      = light ? "rgba(0, 0, 0, 0.14)"       : "rgba(255, 255, 255, 0.17)";
	switch_off     = light ? "rgba(0, 0, 0, 0.16)"       : "rgba(255, 255, 255, 0.18)";
	scroll_thumb   = light ? "rgba(0, 0, 0, 0.24)"       : "rgba(255, 255, 255, 0.24)";
	scroll_hover   = light ? "rgba(0, 0, 0, 0.42)"       : "rgba(255, 255, 255, 0.42)";
	backdrop_sel   = light ? "rgba(0, 0, 0, 0.075)"      : "rgba(255, 255, 255, 0.10)";
	browser_hdr_bg = light ? "#F9FAFC"                   : "#202126";

	(void) card_bg;
	(void) browser_hdr_bg;
	(void) toolbar_pad_v;
	css = g_string_sized_new (20480);

	/* 1. GTK3 Global Color Variables */
	g_string_append_printf (css,
		"/* === NEON Music (Rhythmbox Fork): Live NEON DE GTK3 Theme === */\n"
		"@define-color neon_accent %s;\n"
		"@define-color theme_bg_color %s;\n"
		"@define-color theme_fg_color %s;\n"
		"@define-color theme_base_color %s;\n"
		"@define-color theme_text_color %s;\n"
		"@define-color theme_selected_bg_color %s;\n"
		"@define-color theme_selected_fg_color #FFFFFF;\n"
		"@define-color theme_unfocused_bg_color %s;\n"
		"@define-color theme_unfocused_fg_color %s;\n"
		"@define-color theme_unfocused_base_color %s;\n"
		"@define-color borders %s;\n"
		"@define-color unfocused_borders %s;\n\n",
		accent,
		win_bg, fg,
		view_bg, fg,
		accent,
		header_back, muted,
		view_bg,
		hairline, hairline);

	/* 2. Window Frame, Clean CSD Corners & Global Font Reset */
	g_string_append_printf (css,
		"decoration,\n"
		"decoration:backdrop {\n"
		"  border-radius: %dpx;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"  margin: 0;\n"
		"  padding: 0;\n"
		"}\n"
		"window.background,\n"
		"window.neon-music-window,\n"
		"dialog.background,\n"
		"messagedialog.background {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  color: %s;\n"
		"  font-family: \"%s\", \"Inter\", \"SF Pro Text\", \"Adwaita Sans\", \"Noto Sans\", sans-serif;\n"
		"  font-size: %dpx;\n"
		"  border-radius: %dpx;\n"
		"}\n"
		"window.neon-music-window button:focus,\n"
		"window.neon-music-window treeview:focus,\n"
		"window.neon-music-window scale:focus {\n"
		"  outline: none;\n"
		"  outline-width: 0;\n"
		"  outline-style: none;\n"
		"}\n\n",
		radius,
		win_bg, fg, font, base_px, radius);

	/* 3. Frameless Zero-Height CSD Stub + Authentic macOS Traffic Lights */
	g_string_append_printf (css,
		".neon-zero-titlebar,\n"
		"window.csd > box.titlebar.neon-zero-titlebar,\n"
		"window.neon-music-window box.titlebar.neon-zero-titlebar:not(headerbar),\n"
		"window.neon-about-window box.titlebar.neon-zero-titlebar:not(headerbar) {\n"
		"  min-height: 0;\n"
		"  min-width: 0;\n"
		"  padding: 0;\n"
		"  margin: 0;\n"
		"  border: none;\n"
		"  border-width: 0;\n"
		"  border-bottom: none;\n"
		"  border-color: transparent;\n"
		"  box-shadow: none;\n"
		"  background-color: transparent;\n"
		"  background-image: none;\n"
		"}\n"
		".neon-sidebar-top {\n"
		"  min-height: 38px;\n"
		"  padding: 2px 14px 0 14px;\n"
		"  background-color: transparent;\n"
		"}\n"
		".neon-sidebar-brand {\n"
		"  font-size: 15px;\n"
		"  font-weight: 700;\n"
		"  letter-spacing: -0.3px;\n"
		"  color: %s;\n"
		"}\n"
		".neon-content-top {\n"
		"  min-height: 38px;\n"
		"  padding: 2px 14px 0 14px;\n"
		"  background-color: %s;\n"
		"  border: none;\n"
		"}\n"
		"button.neon-chrome-icon-btn,\n"
		"button.toggle.neon-chrome-icon-btn {\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"  border-radius: 7px;\n"
		"  box-shadow: none;\n"
		"  text-shadow: none;\n"
		"  -gtk-icon-shadow: none;\n"
		"  color: %s;\n"
		"  min-width: 28px;\n"
		"  min-height: 28px;\n"
		"  padding: 2px 4px;\n"
		"  transition: background-color 110ms ease, color 110ms ease;\n"
		"}\n"
		"button.neon-chrome-icon-btn:hover,\n"
		"button.toggle.neon-chrome-icon-btn:hover {\n"
		"  background-color: %s;\n"
		"  color: %s;\n"
		"}\n"
		"button.neon-chrome-icon-btn:checked,\n"
		"button.toggle.neon-chrome-icon-btn:checked {\n"
		"  background-color: alpha(%s, 0.12);\n"
		"  color: %s;\n"
		"}\n"
		"headerbar.titlebar,\n"
		"headerbar.neon-music-headerbar {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"  border-bottom: 1px solid %s;\n"
		"  border-radius: %dpx %dpx 0 0;\n"
		"  box-shadow: none;\n"
		"  min-height: %dpx;\n"
		"  padding: 0 12px;\n"
		"  color: %s;\n"
		"}\n"
		"window.maximized headerbar.titlebar,\n"
		"window.maximized headerbar.neon-music-headerbar,\n"
		"window.fullscreen headerbar.titlebar,\n"
		"window.fullscreen headerbar.neon-music-headerbar {\n"
		"  border-radius: 0;\n"
		"}\n"
		"window:backdrop headerbar.titlebar,\n"
		"window:backdrop headerbar.neon-music-headerbar {\n"
		"  background-color: %s;\n"
		"}\n"
		"/* macOS Traffic-Light Window Controls */\n"
		"headerbar button.titlebutton,\n"
		"button.titlebutton.neon-wc-btn {\n"
		"  min-width: 13px;\n"
		"  min-height: 13px;\n"
		"  padding: 0;\n"
		"  margin: 0 1px;\n"
		"  border-radius: 9999px;\n"
		"  border: none;\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  box-shadow: none;\n"
		"  text-shadow: none;\n"
		"  -gtk-icon-shadow: none;\n"
		"}\n"
		"headerbar button.titlebutton.close,\n"
		"headerbar button.titlebutton.minimize,\n"
		"headerbar button.titlebutton.maximize,\n"
		"button.titlebutton.neon-wc-btn.close,\n"
		"button.titlebutton.neon-wc-btn.minimize,\n"
		"button.titlebutton.neon-wc-btn.maximize {\n"
		"  min-width: 13px;\n"
		"  min-height: 13px;\n"
		"  padding: 0;\n"
		"  border-radius: 9999px;\n"
		"  color: transparent;\n"
		"  transition: background-color 120ms ease, color 120ms ease;\n"
		"}\n"
		"headerbar button.titlebutton.close,\n"
		"button.titlebutton.neon-wc-btn.close    { background-color: #FF5F57; }\n"
		"headerbar button.titlebutton.minimize,\n"
		"button.titlebutton.neon-wc-btn.minimize { background-color: #FEBC2E; }\n"
		"headerbar button.titlebutton.maximize,\n"
		"button.titlebutton.neon-wc-btn.maximize { background-color: #28C840; }\n"
		"headerbar button.titlebutton.close > image,\n"
		"headerbar button.titlebutton.minimize > image,\n"
		"headerbar button.titlebutton.maximize > image,\n"
		"button.titlebutton.neon-wc-btn.close > image,\n"
		"button.titlebutton.neon-wc-btn.minimize > image,\n"
		"button.titlebutton.neon-wc-btn.maximize > image {\n"
		"  -gtk-icon-transform: scale(0.62);\n"
		"  color: transparent;\n"
		"  -gtk-icon-shadow: none;\n"
		"}\n"
		"window:backdrop headerbar button.titlebutton.close,\n"
		"window:backdrop headerbar button.titlebutton.minimize,\n"
		"window:backdrop headerbar button.titlebutton.maximize,\n"
		"window:backdrop button.titlebutton.neon-wc-btn.close,\n"
		"window:backdrop button.titlebutton.neon-wc-btn.minimize,\n"
		"window:backdrop button.titlebutton.neon-wc-btn.maximize {\n"
		"  background-color: rgba(135, 137, 145, 0.42);\n"
		"}\n"
		"headerbar:hover button.titlebutton.close > image,\n"
		"button.titlebutton.neon-wc-btn.close:hover > image    { color: rgba(77, 0, 0, 0.88); }\n"
		"headerbar:hover button.titlebutton.minimize > image,\n"
		"button.titlebutton.neon-wc-btn.minimize:hover > image { color: rgba(110, 62, 0, 0.88); }\n"
		"headerbar:hover button.titlebutton.maximize > image,\n"
		"button.titlebutton.neon-wc-btn.maximize:hover > image { color: rgba(0, 72, 12, 0.88); }\n"
		"headerbar button.titlebutton.close:active,\n"
		"button.titlebutton.neon-wc-btn.close:active    { background-color: #DF4B44; }\n"
		"headerbar button.titlebutton.minimize:active,\n"
		"button.titlebutton.neon-wc-btn.minimize:active { background-color: #DFA120; }\n"
		"headerbar button.titlebutton.maximize:active,\n"
		"button.titlebutton.neon-wc-btn.maximize:active { background-color: #1FA834; }\n\n",
		fg,
		view_bg,
		muted,
		row_hover, fg,
		accent, accent,
		header_bg, hairline, radius, radius, header_min_h, fg,
		header_back);

	/* 4. HeaderBar Transport Controls, Volume & Menu Buttons */
	g_string_append_printf (css,
		"headerbar button:not(.titlebutton),\n"
		"headerbar togglebutton:not(.titlebutton),\n"
		"headerbar scalebutton:not(.titlebutton) {\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  border: 1px solid transparent;\n"
		"  border-radius: 8px;\n"
		"  box-shadow: none;\n"
		"  text-shadow: none;\n"
		"  -gtk-icon-shadow: none;\n"
		"  color: %s;\n"
		"  min-height: 30px;\n"
		"  min-width: 30px;\n"
		"  padding: 2px 6px;\n"
		"  transition: background-color 120ms ease, color 120ms ease, border-color 120ms ease;\n"
		"}\n"
		"headerbar button:not(.titlebutton):hover,\n"
		"headerbar togglebutton:not(.titlebutton):hover,\n"
		"headerbar scalebutton:not(.titlebutton):hover {\n"
		"  background-color: %s;\n"
		"}\n"
		"headerbar button:not(.titlebutton):active,\n"
		"headerbar togglebutton:not(.titlebutton):active {\n"
		"  background-color: %s;\n"
		"}\n"
		"headerbar togglebutton:not(.titlebutton):checked {\n"
		"  background-color: alpha(%s, 0.18);\n"
		"  color: %s;\n"
		"  border-color: alpha(%s, 0.28);\n"
		"}\n"
		".neon-transport-cluster {\n"
		"  margin: 0 2px;\n"
		"}\n"
		".neon-playorder-cluster {\n"
		"  margin-left: 2px;\n"
		"}\n"
		"headerbar button.neon-play-btn {\n"
		"  background-color: %s;\n"
		"  color: #FFFFFF;\n"
		"  border-radius: 9999px;\n"
		"  min-width: %dpx;\n"
		"  min-height: %dpx;\n"
		"  padding: 0;\n"
		"  margin: 0 3px;\n"
		"  border: none;\n"
		"  box-shadow: 0 2px 6px rgba(0, 0, 0, 0.24);\n"
		"}\n"
		"headerbar button.neon-play-btn:hover {\n"
		"  background-color: lighter(%s);\n"
		"}\n"
		"headerbar button.neon-play-btn:active {\n"
		"  background-color: darker(%s);\n"
		"}\n"
		"headerbar button.neon-play-btn image {\n"
		"  color: #FFFFFF;\n"
		"}\n\n",
		fg,
		row_hover,
		row_active,
		accent, accent, accent,
		accent, play_btn_sz, play_btn_sz,
		accent,
		accent);

	/* 5. Centered Apple Music Now Playing HUD Pill & Slim Scrub Bar */
	g_string_append_printf (css,
		".neon-nowplaying-hud {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  border: 1px solid %s;\n"
		"  border-radius: 10px;\n"
		"  padding: 2px 10px 2px 3px;\n"
		"  margin: 3px 6px;\n"
		"  min-height: 40px;\n"
		"  transition: background-color 140ms ease, border-color 140ms ease;\n"
		"}\n"
		".neon-nowplaying-hud:hover {\n"
		"  background-color: %s;\n"
		"  border-color: %s;\n"
		"}\n"
		".neon-nowplaying-title {\n"
		"  font-size: 12.5px;\n"
		"  font-weight: 700;\n"
		"  color: %s;\n"
		"}\n"
		".neon-nowplaying-subtitle {\n"
		"  font-size: 11px;\n"
		"  font-weight: 500;\n"
		"  color: %s;\n"
		"}\n"
		"button.neon-nowplaying-time-btn {\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"  padding: 0 2px;\n"
		"  margin: 0;\n"
		"  min-height: 14px;\n"
		"  min-width: 10px;\n"
		"  color: %s;\n"
		"}\n"
		"button.neon-nowplaying-time-btn:hover {\n"
		"  background-color: %s;\n"
		"  border-radius: 4px;\n"
		"  color: %s;\n"
		"}\n"
		".neon-nowplaying-time {\n"
		"  font-size: 10.5px;\n"
		"  font-weight: 600;\n"
		"  color: inherit;\n"
		"}\n"
		"scale.neon-seek-scale {\n"
		"  padding: 1px 0;\n"
		"  margin: 0;\n"
		"  min-height: 10px;\n"
		"}\n"
		"scale.neon-seek-scale contents trough {\n"
		"  min-height: 3.5px;\n"
		"  border-radius: 999px;\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"}\n"
		"scale.neon-seek-scale contents trough highlight {\n"
		"  min-height: 3.5px;\n"
		"  border-radius: 999px;\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"}\n"
		"scale.neon-seek-scale contents trough slider {\n"
		"  min-width: 8px;\n"
		"  min-height: 8px;\n"
		"  margin: -2.25px 0;\n"
		"  border-radius: 999px;\n"
		"  background-color: #FFFFFF;\n"
		"  background-image: none;\n"
		"  border: 1px solid rgba(0, 0, 0, 0.22);\n"
		"  box-shadow: 0 1px 3px rgba(0, 0, 0, 0.30);\n"
		"  opacity: 0.0;\n"
		"  transition: opacity 120ms ease;\n"
		"}\n"
		".neon-nowplaying-hud:hover scale.neon-seek-scale contents trough slider,\n"
		"scale.neon-seek-scale:hover contents trough slider,\n"
		"scale.neon-seek-scale:active contents trough slider {\n"
		"  opacity: 1.0;\n"
		"  min-width: 10px;\n"
		"  min-height: 10px;\n"
		"  margin: -3.25px 0;\n"
		"}\n\n",
		hud_bg, hairline,
		hud_hover_bg, btn_border,
		fg,
		muted,
		muted,
		row_hover, fg,
		trough_bg,
		accent);

	/* 6. Seamless Cairo-Painted Sidebar, Paned Dividers & Inline Footer */
	(void) sidebar_bg;
	(void) sidebar_back;
	(void) sidebar_sel_bg;
	(void) backdrop_sel;
	g_string_append_printf (css,
		"paned.sidebar-paned > separator {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  min-width: 1px;\n"
		"  min-height: 1px;\n"
		"}\n"
		"paned:not(.sidebar-paned) > separator {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  min-width: 1px;\n"
		"  min-height: 1px;\n"
		"}\n"
		".neon-sidebar,\n"
		".neon-sidebar scrolledwindow,\n"
		".neon-sidebar viewport,\n"
		"window:backdrop .neon-sidebar,\n"
		"window:backdrop .neon-sidebar scrolledwindow,\n"
		"window:backdrop .neon-sidebar viewport {\n"
		"  background-color: transparent;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"}\n"
		"treeview.neon-sidebar-tree,\n"
		"treeview.neon-sidebar-tree.view,\n"
		"treeview.neon-sidebar-tree.sidebar,\n"
		"treeview.neon-sidebar-tree.view:backdrop,\n"
		"treeview.neon-sidebar-tree.sidebar:backdrop {\n"
		"  background-color: transparent;\n"
		"  background-image: none;\n"
		"  color: %s;\n"
		"  border: none;\n"
		"  font-size: 13px;\n"
		"  font-weight: 500;\n"
		"}\n"
		"treeview.neon-sidebar-tree.view:hover:not(:selected),\n"
		"treeview.neon-sidebar-tree.sidebar:hover:not(:selected) {\n"
		"  background-color: transparent;\n"
		"}\n"
		"treeview.neon-sidebar-tree.view:selected,\n"
		"treeview.neon-sidebar-tree.view:selected:focus,\n"
		"treeview.neon-sidebar-tree.sidebar:selected,\n"
		"treeview.neon-sidebar-tree.sidebar:selected:focus,\n"
		"window:backdrop treeview.neon-sidebar-tree.view:selected,\n"
		"window:backdrop treeview.neon-sidebar-tree.sidebar:selected,\n"
		"treeview.neon-sidebar-tree.view:backdrop:selected,\n"
		"treeview.neon-sidebar-tree.sidebar:backdrop:selected {\n"
		"  background-color: transparent;\n"
		"  background-image: none;\n"
		"  color: %s;\n"
		"  font-weight: 600;\n"
		"}\n"
		"toolbar.sidebar-toolbar {\n"
		"  background-color: transparent;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"  border-top: 1px solid %s;\n"
		"  box-shadow: none;\n"
		"  padding: 4px 8px;\n"
		"}\n"
		"toolbar.sidebar-toolbar button {\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"  border-radius: 7px;\n"
		"  box-shadow: none;\n"
		"  color: %s;\n"
		"  min-width: 26px;\n"
		"  min-height: 26px;\n"
		"  padding: 2px 6px;\n"
		"}\n"
		"toolbar.sidebar-toolbar button:hover {\n"
		"  background-color: %s;\n"
		"  color: %s;\n"
		"}\n"
		"toolbar.sidebar-toolbar button:active {\n"
		"  background-color: %s;\n"
		"}\n\n",
		view_bg,
		hairline,
		fg,
		fg,
		sep_subtle,
		muted,
		row_hover, fg,
		row_active);

	/* 7. Main Content Canvas, Source Toolbar, Search Entry, Browser & Track List */
	g_string_append_printf (css,
		"notebook,\n"
		"notebook > stack,\n"
		".neon-entry-view,\n"
		".neon-entry-view scrolledwindow,\n"
		".neon-library-browser {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"}\n"
		".neon-source-toolbar {\n"
		"  background-color: %s;\n"
		"  border-bottom: none;\n"
		"  padding: 0 20px 10px 20px;\n"
		"}\n"
		".neon-source-title {\n"
		"  font-size: 26px;\n"
		"  font-weight: 700;\n"
		"  letter-spacing: -0.5px;\n"
		"  color: @theme_fg_color;\n"
		"}\n"
		".neon-button-bar button,\n"
		".neon-button-bar togglebutton,\n"
		".neon-button-bar menubutton {\n"
		"  background-image: none;\n"
		"  background-color: %s;\n"
		"  color: %s;\n"
		"  border: 1px solid %s;\n"
		"  border-radius: 7px;\n"
		"  box-shadow: none;\n"
		"  text-shadow: none;\n"
		"  padding: 4px 10px;\n"
		"  min-height: 26px;\n"
		"  font-size: 12.5px;\n"
		"  font-weight: 500;\n"
		"  transition: background-color 110ms ease, color 110ms ease;\n"
		"}\n"
		".neon-button-bar button:hover,\n"
		".neon-button-bar togglebutton:hover {\n"
		"  background-color: %s;\n"
		"}\n"
		".neon-button-bar togglebutton:checked {\n"
		"  background-color: alpha(%s, 0.18);\n"
		"  border-color: alpha(%s, 0.42);\n"
		"  color: %s;\n"
		"}\n"
		"entry,\n"
		".neon-search-entry entry {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  color: %s;\n"
		"  border: 1px solid %s;\n"
		"  border-radius: 8px;\n"
		"  min-height: 28px;\n"
		"  padding: 2px 9px;\n"
		"  box-shadow: none;\n"
		"}\n"
		"entry:focus,\n"
		".neon-search-entry entry:focus {\n"
		"  border-color: alpha(%s, 0.85);\n"
		"  box-shadow: 0 0 0 2px alpha(%s, 0.22);\n"
		"}\n"
		"treeview.neon-track-tree.view,\n"
		"treeview.neon-property-tree.view {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  color: %s;\n"
		"  border: none;\n"
		"  font-size: 13px;\n"
		"}\n"
		"treeview.neon-track-tree.view:hover:not(:selected),\n"
		"treeview.neon-property-tree.view:hover:not(:selected) {\n"
		"  background-color: %s;\n"
		"}\n"
		"treeview.neon-track-tree.view:selected:focus {\n"
		"  background-color: %s;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		"treeview.neon-track-tree.view:selected,\n"
		"treeview.neon-property-tree.view:selected,\n"
		"treeview.neon-property-tree.view:selected:focus {\n"
		"  background-color: alpha(%s, 0.14);\n"
		"  color: %s;\n"
		"}\n"
		"window:backdrop treeview.neon-track-tree.view:selected,\n"
		"window:backdrop treeview.neon-property-tree.view:selected,\n"
		"treeview.neon-track-tree.view:backdrop:selected,\n"
		"treeview.neon-property-tree.view:backdrop:selected {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  color: %s;\n"
		"}\n"
		"treeview.neon-track-tree header button,\n"
		"treeview.neon-property-tree header button {\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"  border-bottom: 1px solid %s;\n"
		"  border-right: none;\n"
		"  box-shadow: none;\n"
		"  color: %s;\n"
		"  font-size: 11.5px;\n"
		"  font-weight: 600;\n"
		"  padding: 7px 12px;\n"
		"}\n"
		"treeview.neon-track-tree header button:hover,\n"
		"treeview.neon-property-tree header button:hover {\n"
		"  background-color: %s;\n"
		"  color: %s;\n"
		"}\n"
		".neon-library-browser .neon-property-view {\n"
		"  border-right: 1px solid %s;\n"
		"}\n"
		".neon-library-browser {\n"
		"  border-bottom: 1px solid %s;\n"
		"}\n"
		".floating-bar {\n"
		"  padding: 2px 10px;\n"
		"  margin: 6px 14px;\n"
		"  background-color: %s;\n"
		"  background-image: none;\n"
		"  color: %s;\n"
		"  border: 1px solid %s;\n"
		"  border-radius: 999px;\n"
		"  font-size: 11px;\n"
		"  font-weight: 500;\n"
		"  opacity: 0.85;\n"
		"  box-shadow: 0 2px 10px rgba(0, 0, 0, 0.10);\n"
		"}\n\n",
		view_bg,
		view_bg,
		hud_bg, fg, hairline,
		row_hover,
		accent, accent, accent,
		entry_bg, fg, hairline,
		accent, accent,
		view_bg, fg,
		row_hover,
		accent,
		accent, fg,
		backdrop_sel, fg,
		view_bg, sep_subtle, muted,
		row_hover, fg,
		hairline,
		hairline,
		floating_bg, fg, hairline);

	/* 8. Popovers, Menus, Switches, Dialogs, & Slim Overlay Scrollbars */
	{
		const char *menu_shadow = light
			? "0 3px 10px rgba(0, 0, 0, 0.08), 0 1px 2px rgba(0, 0, 0, 0.04)"
			: "0 4px 14px rgba(0, 0, 0, 0.28), 0 1px 2px rgba(0, 0, 0, 0.16)";
		const char *popup_dec_shadow = light
			? "0 2px 8px rgba(0, 0, 0, 0.07)"
			: "0 3px 12px rgba(0, 0, 0, 0.24)";

		g_string_append_printf (css,
			".csd.popup decoration,\n"
			"window.popup decoration,\n"
			"menu decoration {\n"
			"  box-shadow: %s;\n"
			"  border-radius: 10px;\n"
			"}\n"
			"popover.background,\n"
			"menu {\n"
			"  background-color: %s;\n"
			"  background-image: none;\n"
			"  color: %s;\n"
			"  border-radius: 10px;\n"
			"  border: 1px solid %s;\n"
			"  padding: 5px;\n"
			"  box-shadow: %s;\n"
			"}\n"
		"popover.background modelbutton,\n"
		"menu > menuitem {\n"
		"  border-radius: 6px;\n"
		"  min-height: 26px;\n"
		"  padding: 3px 10px;\n"
		"  color: %s;\n"
		"  background-color: transparent;\n"
		"}\n"
		"popover.background modelbutton:hover,\n"
		"menu > menuitem:hover {\n"
		"  background-color: %s;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		"switch {\n"
		"  background-image: none;\n"
		"  background-color: %s;\n"
		"  border: 1px solid %s;\n"
		"  border-radius: 999px;\n"
		"}\n"
		"switch:checked {\n"
		"  background-color: %s;\n"
		"  border-color: %s;\n"
		"}\n"
		"switch slider {\n"
		"  background-color: #FFFFFF;\n"
		"  border-radius: 999px;\n"
		"}\n"
		"dialog button,\n"
		"messagedialog button {\n"
		"  background-image: none;\n"
		"  background-color: %s;\n"
		"  color: %s;\n"
		"  border: 1px solid %s;\n"
		"  border-radius: 7px;\n"
		"  box-shadow: none;\n"
		"}\n"
		"dialog button:hover,\n"
		"messagedialog button:hover {\n"
		"  background-color: %s;\n"
		"}\n"
		"button.suggested-action {\n"
		"  background-image: none;\n"
		"  background-color: %s;\n"
		"  color: #FFFFFF;\n"
		"  border: none;\n"
		"}\n"
		"scrollbar {\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"}\n"
		"scrollbar trough {\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"  padding: 2px;\n"
		"}\n"
		"scrollbar slider {\n"
		"  background-color: %s;\n"
		"  border-radius: 999px;\n"
		"  min-width: 6px;\n"
		"  min-height: 6px;\n"
		"  border: none;\n"
		"}\n"
		"scrollbar slider:hover {\n"
		"  background-color: %s;\n"
		"}\n",
		popup_dec_shadow,
		popover_bg, fg, btn_border, menu_shadow,
		fg,
		accent,
		switch_off, hairline,
		accent, accent,
		btn_bg, fg, btn_border,
		btn_hover,
		accent,
		scroll_thumb,
		scroll_hover);
	}

	/* 8b. Floating Apple Music Bottom Mini-Player Bar */
	{
		const char *bar_bg = light ? "rgba(255, 255, 255, 0.96)" : "rgba(38, 40, 48, 0.96)";
		const char *bar_shadow = light ? "0 6px 24px rgba(0, 0, 0, 0.08), 0 1px 3px rgba(0, 0, 0, 0.05)"
					       : "0 10px 28px rgba(0, 0, 0, 0.44), 0 1px 3px rgba(0, 0, 0, 0.30)";

		g_string_append_printf (css,
			"\n/* === Floating Apple Music Bottom Mini-Player === */\n"
			".neon-playerbar-wrap {\n"
			"  background-color: %s;\n"
			"  padding: 6px 14px 12px 14px;\n"
			"}\n"
			".neon-playerbar-card {\n"
			"  background-color: %s;\n"
			"  background-image: none;\n"
			"  border: 1px solid %s;\n"
			"  border-radius: 16px;\n"
			"  padding: 10px 16px;\n"
			"  min-height: 62px;\n"
			"  box-shadow: %s;\n"
			"}\n"
			"button.neon-bar-track-btn {\n"
			"  background-image: none;\n"
			"  background-color: transparent;\n"
			"  border: none;\n"
			"  border-radius: 10px;\n"
			"  padding: 3px 8px 3px 3px;\n"
			"  box-shadow: none;\n"
			"  transition: background-color 120ms ease;\n"
			"}\n"
			"button.neon-bar-track-btn:hover {\n"
			"  background-color: %s;\n"
			"}\n"
			".neon-bar-title {\n"
			"  font-size: 13px;\n"
			"  font-weight: 700;\n"
			"  color: %s;\n"
			"}\n"
			".neon-bar-artist {\n"
			"  font-size: 11.5px;\n"
			"  font-weight: 500;\n"
			"  color: %s;\n"
			"}\n"
			"button.neon-bar-btn,\n"
			"button.toggle.neon-bar-btn {\n"
			"  background-image: none;\n"
			"  background-color: transparent;\n"
			"  border: none;\n"
			"  border-radius: 999px;\n"
			"  box-shadow: none;\n"
			"  text-shadow: none;\n"
			"  -gtk-icon-shadow: none;\n"
			"  color: %s;\n"
			"  min-width: 28px;\n"
			"  min-height: 28px;\n"
			"  padding: 2px;\n"
			"  transition: background-color 110ms ease, color 110ms ease;\n"
			"}\n"
			"button.neon-bar-btn:hover,\n"
			"button.toggle.neon-bar-btn:hover {\n"
			"  background-color: %s;\n"
			"}\n"
			"button.neon-bar-btn:checked,\n"
			"button.toggle.neon-bar-btn:checked {\n"
			"  background-color: alpha(%s, 0.16);\n"
			"  color: %s;\n"
			"}\n"
			"button.neon-bar-btn.neon-play-btn {\n"
			"  background-color: %s;\n"
			"  color: #FFFFFF;\n"
			"  min-width: 38px;\n"
			"  min-height: 38px;\n"
			"  margin: 0 5px;\n"
			"  box-shadow: 0 2px 8px rgba(0, 0, 0, 0.20);\n"
			"}\n"
			"button.neon-bar-btn.neon-play-btn:hover {\n"
			"  background-color: lighter(%s);\n"
			"}\n"
			"button.neon-bar-btn.neon-play-btn:active {\n"
			"  background-color: darker(%s);\n"
			"}\n"
			"button.neon-bar-btn.neon-play-btn image {\n"
			"  color: #FFFFFF;\n"
			"}\n"
			"button.neon-bar-expand-btn {\n"
			"  background-image: none;\n"
			"  background-color: %s;\n"
			"  border: 1px solid %s;\n"
			"  border-radius: 999px;\n"
			"  box-shadow: none;\n"
			"  min-width: 32px;\n"
			"  min-height: 32px;\n"
			"  padding: 0;\n"
			"  margin-left: 4px;\n"
			"  transition: background-color 140ms ease, border-color 140ms ease;\n"
			"}\n"
			"button.neon-bar-expand-btn:hover {\n"
			"  background-color: alpha(%s, 0.15);\n"
			"  border-color: alpha(%s, 0.36);\n"
			"}\n"
			"button.neon-bar-expand-btn:active {\n"
			"  background-color: alpha(%s, 0.24);\n"
			"}\n"
			".neon-bar-time {\n"
			"  font-size: 10.5px;\n"
			"  font-weight: 600;\n"
			"  color: %s;\n"
			"}\n"
			".neon-bar-vol-icon {\n"
			"  color: %s;\n"
			"  margin-left: 4px;\n"
			"}\n"
			"scale.neon-bar-vol-scale {\n"
			"  padding: 2px 0;\n"
			"  margin: 0 2px;\n"
			"  min-height: 16px;\n"
			"}\n"
			"scale.neon-bar-vol-scale contents trough {\n"
			"  min-height: 3.5px;\n"
			"  border-radius: 999px;\n"
			"  background-color: %s;\n"
			"  background-image: none;\n"
			"  border: none;\n"
			"  box-shadow: none;\n"
			"}\n"
			"scale.neon-bar-vol-scale contents trough highlight {\n"
			"  min-height: 3.5px;\n"
			"  border-radius: 999px;\n"
			"  background-color: %s;\n"
			"  background-image: none;\n"
			"  border: none;\n"
			"}\n"
			"scale.neon-bar-vol-scale contents trough slider {\n"
			"  min-width: 10px;\n"
			"  min-height: 10px;\n"
			"  margin: -3.25px 0;\n"
			"  border-radius: 999px;\n"
			"  background-color: #FFFFFF;\n"
			"  background-image: none;\n"
			"  border: 1px solid rgba(0, 0, 0, 0.22);\n"
			"  box-shadow: 0 1px 3px rgba(0, 0, 0, 0.28);\n"
			"}\n",
			view_bg,
			bar_bg, hairline, bar_shadow,
			row_hover,
			fg,
			muted,
			fg,
			row_hover,
			accent, accent,
			accent, accent, accent,
			hud_bg, btn_border,
			accent, accent,
			accent,
			muted,
			muted,
			trough_bg,
			accent);
	}

	/* 8c. Full-Window Apple Music Now Playing, Queue & Blurred-Depth Synced Lyrics */
	g_string_append (css,
		"\n/* === Apple Music Unified Vertical Now Playing, Queue & Synced Lyrics === */\n"
		".neon-nowplaying-view {\n"
		"  color: #FFFFFF;\n"
		"  background-color: transparent;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"}\n"
		".neon-np-topbar {\n"
		"  min-height: 44px;\n"
		"  padding: 6px 16px 2px 16px;\n"
		"  background-color: transparent;\n"
		"}\n"
		".neon-np-grab-zone {\n"
		"  background-color: transparent;\n"
		"  background-image: none;\n"
		"}\n"
		".neon-nowplaying-view button.neon-np-top-icon-btn,\n"
		".neon-nowplaying-view button.toggle.neon-np-top-icon-btn {\n"
		"  background-image: none;\n"
		"  background-color: rgba(255, 255, 255, 0.13);\n"
		"  color: rgba(255, 255, 255, 0.90);\n"
		"  border: 1px solid rgba(255, 255, 255, 0.16);\n"
		"  border-radius: 999px;\n"
		"  box-shadow: none;\n"
		"  text-shadow: none;\n"
		"  -gtk-icon-shadow: none;\n"
		"  min-width: 32px;\n"
		"  min-height: 32px;\n"
		"  padding: 0;\n"
		"  transition: background-color 140ms ease, border-color 140ms ease, color 140ms ease;\n"
		"}\n"
		".neon-nowplaying-view button.neon-np-top-icon-btn:hover,\n"
		".neon-nowplaying-view button.toggle.neon-np-top-icon-btn:hover {\n"
		"  background-color: rgba(255, 255, 255, 0.24);\n"
		"  border-color: rgba(255, 255, 255, 0.30);\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-np-column {\n"
		"  padding: 2px 24px 16px 24px;\n"
		"}\n"
		".neon-np-compact-hdr {\n"
		"  padding: 4px 4px 10px 4px;\n"
		"}\n"
		".neon-np-compact-title {\n"
		"  font-size: 14.5px;\n"
		"  font-weight: 700;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-np-compact-artist {\n"
		"  font-size: 13px;\n"
		"  font-weight: 500;\n"
		"  color: rgba(255, 255, 255, 0.66);\n"
		"}\n"
		".neon-np-title {\n"
		"  font-size: 21px;\n"
		"  font-weight: 700;\n"
		"  letter-spacing: -0.4px;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-np-subtitle {\n"
		"  font-size: 15px;\n"
		"  font-weight: 500;\n"
		"  color: rgba(255, 255, 255, 0.68);\n"
		"}\n"
		"button.neon-np-lyrics-tool-btn {\n"
		"  background-image: none;\n"
		"  background-color: rgba(255, 255, 255, 0.13);\n"
		"  color: rgba(255, 255, 255, 0.80);\n"
		"  border: none;\n"
		"  border-radius: 999px;\n"
		"  box-shadow: none;\n"
		"  min-width: 30px;\n"
		"  min-height: 30px;\n"
		"  padding: 0;\n"
		"  transition: background-color 120ms ease, color 120ms ease;\n"
		"}\n"
		"button.neon-np-lyrics-tool-btn:hover {\n"
		"  background-color: rgba(255, 255, 255, 0.25);\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-queue-page {\n"
		"  padding: 2px 4px 6px 4px;\n"
		"}\n"
		".neon-queue-page scrolledwindow,\n"
		".neon-queue-page viewport {\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"}\n"
		".neon-queue-title {\n"
		"  font-size: 18px;\n"
		"  font-weight: 700;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-queue-sub {\n"
		"  font-size: 12.5px;\n"
		"  color: rgba(255, 255, 255, 0.56);\n"
		"}\n"
		".neon-queue-sec {\n"
		"  font-size: 12px;\n"
		"  font-weight: 600;\n"
		"  color: rgba(255, 255, 255, 0.56);\n"
		"  margin-bottom: 4px;\n"
		"}\n"
		".neon-queue-now-row {\n"
		"  padding: 5px 8px;\n"
		"  border-radius: 10px;\n"
		"  background-color: rgba(255, 255, 255, 0.08);\n"
		"}\n"
		"button.neon-queue-row {\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"  border-radius: 10px;\n"
		"  box-shadow: none;\n"
		"  padding: 5px 8px;\n"
		"  transition: background-color 100ms ease;\n"
		"}\n"
		"button.neon-queue-row:hover {\n"
		"  background-color: rgba(255, 255, 255, 0.11);\n"
		"}\n"
		".neon-queue-grip {\n"
		"  color: rgba(255, 255, 255, 0.36);\n"
		"}\n"
		".neon-upnext-title {\n"
		"  font-size: 13.5px;\n"
		"  font-weight: 600;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-upnext-artist {\n"
		"  font-size: 12px;\n"
		"  color: rgba(255, 255, 255, 0.58);\n"
		"}\n"
		".neon-upnext-dur,\n"
		".neon-upnext-empty {\n"
		"  font-size: 11.5px;\n"
		"  color: rgba(255, 255, 255, 0.45);\n"
		"}\n"
		".neon-np-deck {\n"
		"  padding: 6px 4px 0 4px;\n"
		"}\n"
		"button.neon-np-preview-btn {\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"  padding: 2px 0 4px 0;\n"
		"  min-height: 20px;\n"
		"  color: rgba(255, 255, 255, 0.72);\n"
		"  font-size: 12.5px;\n"
		"  font-weight: 600;\n"
		"}\n"
		"button.neon-np-preview-btn:hover {\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-np-time {\n"
		"  font-size: 11px;\n"
		"  font-weight: 600;\n"
		"  color: rgba(255, 255, 255, 0.52);\n"
		"}\n"
		".neon-np-quality {\n"
		"  font-size: 11px;\n"
		"  font-weight: 600;\n"
		"  color: rgba(255, 255, 255, 0.52);\n"
		"}\n"
		"scale.neon-np-seek,\n"
		"scale.neon-np-vol {\n"
		"  padding: 3px 0;\n"
		"  margin: 0;\n"
		"  min-height: 14px;\n"
		"}\n"
		"scale.neon-np-seek contents trough,\n"
		"scale.neon-np-vol contents trough {\n"
		"  min-height: 4px;\n"
		"  border-radius: 999px;\n"
		"  background-color: rgba(255, 255, 255, 0.22);\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"}\n"
		"scale.neon-np-seek contents trough highlight,\n"
		"scale.neon-np-vol contents trough highlight {\n"
		"  min-height: 4px;\n"
		"  border-radius: 999px;\n"
		"  background-color: rgba(255, 255, 255, 0.86);\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"}\n"
		"scale.neon-np-seek contents trough slider,\n"
		"scale.neon-np-vol contents trough slider {\n"
		"  min-width: 8px;\n"
		"  min-height: 8px;\n"
		"  margin: -2px 0;\n"
		"  border-radius: 999px;\n"
		"  background-color: #FFFFFF;\n"
		"  background-image: none;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"  opacity: 0.0;\n"
		"  transition: opacity 110ms ease;\n"
		"}\n"
		"scale.neon-np-seek:hover contents trough slider,\n"
		"scale.neon-np-seek:active contents trough slider,\n"
		"scale.neon-np-vol:hover contents trough slider,\n"
		"scale.neon-np-vol:active contents trough slider {\n"
		"  opacity: 1.0;\n"
		"  min-width: 11px;\n"
		"  min-height: 11px;\n"
		"  margin: -3.5px 0;\n"
		"}\n"
		"button.neon-np-btn,\n"
		"button.toggle.neon-np-btn {\n"
		"  background-image: none;\n"
		"  background-color: transparent;\n"
		"  border: none;\n"
		"  border-radius: 999px;\n"
		"  box-shadow: none;\n"
		"  text-shadow: none;\n"
		"  -gtk-icon-shadow: none;\n"
		"  color: rgba(255, 255, 255, 0.90);\n"
		"  padding: 0;\n"
		"  transition: background-color 120ms ease, color 120ms ease;\n"
		"}\n"
		"button.neon-np-big-skip {\n"
		"  min-width: 48px;\n"
		"  min-height: 48px;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		"button.neon-np-big-play {\n"
		"  min-width: 56px;\n"
		"  min-height: 56px;\n"
		"  color: #FFFFFF;\n"
		"}\n"
		"button.neon-np-big-skip:hover,\n"
		"button.neon-np-big-play:hover {\n"
		"  background-color: rgba(255, 255, 255, 0.14);\n"
		"}\n"
		"button.neon-np-big-skip:active,\n"
		"button.neon-np-big-play:active {\n"
		"  background-color: rgba(255, 255, 255, 0.24);\n"
		"}\n"
		".neon-np-vol-icon {\n"
		"  color: rgba(255, 255, 255, 0.56);\n"
		"}\n"
		".neon-np-order-pill {\n"
		"  background-color: rgba(255, 255, 255, 0.12);\n"
		"  border-radius: 999px;\n"
		"  padding: 3px 6px;\n"
		"}\n"
		"button.neon-np-order-btn {\n"
		"  min-width: 34px;\n"
		"  min-height: 28px;\n"
		"  border-radius: 999px;\n"
		"  color: rgba(255, 255, 255, 0.72);\n"
		"}\n"
		"button.neon-np-order-btn:hover {\n"
		"  background-color: rgba(255, 255, 255, 0.14);\n"
		"  color: #FFFFFF;\n"
		"}\n"
		"button.neon-np-order-btn:checked {\n"
		"  background-color: rgba(255, 255, 255, 0.90);\n"
		"  color: #16171C;\n"
		"}\n"
		"button.neon-np-order-btn:checked image {\n"
		"  color: #16171C;\n"
		"}\n"
		"button.neon-np-dock-btn {\n"
		"  min-width: 36px;\n"
		"  min-height: 36px;\n"
		"  border-radius: 10px;\n"
		"  color: rgba(255, 255, 255, 0.56);\n"
		"}\n"
		"button.neon-np-dock-btn:hover {\n"
		"  background-color: rgba(255, 255, 255, 0.14);\n"
		"  color: #FFFFFF;\n"
		"}\n"
		"button.neon-np-dock-btn:checked {\n"
		"  background-color: rgba(255, 255, 255, 0.90);\n"
		"  color: #16171C;\n"
		"}\n"
		"button.neon-np-dock-btn:checked image {\n"
		"  color: #16171C;\n"
		"}\n"
		"button.neon-np-dock-btn.neon-np-lyrics-dock-btn:checked {\n"
		"  background-color: transparent;\n"
		"}\n"
		"button.neon-np-dock-btn.neon-np-lyrics-dock-btn:checked:hover {\n"
		"  background-color: rgba(255, 255, 255, 0.14);\n"
		"}\n"
		".neon-np-device {\n"
		"  font-size: 11px;\n"
		"  font-weight: 600;\n"
		"  color: rgba(255, 255, 255, 0.42);\n"
		"}\n");

	/* 8d. Native NEON DE About Window */
	g_string_append_printf (css,
		"\n/* === Native NEON DE About Window === */\n"
		"window.neon-about-window {\n"
		"  background-color: %s;\n"
		"  color: %s;\n"
		"  border-radius: %dpx;\n"
		"}\n"
		".neon-about-top {\n"
		"  min-height: 36px;\n"
		"  padding: 6px 12px 0 12px;\n"
		"}\n"
		".neon-about-body {\n"
		"  padding: 4px 26px 26px 26px;\n"
		"}\n"
		".neon-about-badge {\n"
		"  background-image: linear-gradient(135deg, lighter(%s), %s);\n"
		"  border-radius: 17px;\n"
		"  color: #FFFFFF;\n"
		"  box-shadow: 0 6px 16px alpha(%s, 0.30);\n"
		"}\n"
		".neon-about-badge image {\n"
		"  color: #FFFFFF;\n"
		"}\n"
		".neon-about-title {\n"
		"  font-size: 21px;\n"
		"  font-weight: 700;\n"
		"  letter-spacing: -0.4px;\n"
		"  color: %s;\n"
		"}\n"
		".neon-about-version {\n"
		"  font-size: 11.5px;\n"
		"  font-weight: 600;\n"
		"  color: %s;\n"
		"  background-color: alpha(%s, 0.12);\n"
		"  border-radius: 999px;\n"
		"  padding: 3px 12px;\n"
		"}\n"
		".neon-about-desc {\n"
		"  font-size: 12.5px;\n"
		"  color: %s;\n"
		"}\n"
		".neon-about-group {\n"
		"  background-color: %s;\n"
		"  border: 1px solid %s;\n"
		"  border-radius: 12px;\n"
		"  padding: 4px 0;\n"
		"}\n"
		".neon-about-row {\n"
		"  padding: 8px 14px;\n"
		"}\n"
		".neon-about-sep {\n"
		"  background-color: %s;\n"
		"  min-height: 1px;\n"
		"  margin: 0 14px;\n"
		"}\n"
		".neon-about-key {\n"
		"  font-size: 12.5px;\n"
		"  font-weight: 600;\n"
		"  color: %s;\n"
		"}\n"
		".neon-about-val {\n"
		"  font-size: 12.5px;\n"
		"  color: %s;\n"
		"}\n"
		"button.neon-about-link-btn {\n"
		"  background-image: none;\n"
		"  background-color: alpha(%s, 0.12);\n"
		"  color: %s;\n"
		"  border: none;\n"
		"  border-radius: 999px;\n"
		"  box-shadow: none;\n"
		"  padding: 6px 18px;\n"
		"  font-size: 12.5px;\n"
		"  font-weight: 600;\n"
		"  transition: background-color 120ms ease;\n"
		"}\n"
		"button.neon-about-link-btn:hover {\n"
		"  background-color: alpha(%s, 0.20);\n"
		"}\n",
		win_bg, fg, radius,
		accent, accent, accent,
		fg,
		accent, accent,
		muted,
		card_bg, hairline,
		sep_subtle,
		fg,
		muted,
		accent, accent,
		accent);

	/* 9. Android 16 Material 3 Expressive Overrides (when ui_style = "android") */
	if (cfg->ui_style == NEON_UI_STYLE_ANDROID) {
		M3Palette m3;
		m3_palette_from_accent (accent, light, &m3);
		const char *m3_wc_bg = light ? "rgba(0, 0, 0, 0.08)" : "rgba(255, 255, 255, 0.10)";
		const char *m3_wc_hover = light ? "rgba(0, 0, 0, 0.14)" : "rgba(255, 255, 255, 0.18)";

		g_string_append_printf (css,
			"\n/* === Android Material 3 Expressive Overrides === */\n"
			"@define-color neon_accent %s;\n"
			"@define-color theme_bg_color %s;\n"
			"@define-color theme_fg_color %s;\n"
			"@define-color theme_base_color %s;\n"
			"@define-color theme_text_color %s;\n"
			"@define-color theme_selected_bg_color %s;\n"
			"@define-color theme_selected_fg_color %s;\n"
			"@define-color borders %s;\n"
			"window.background,\n"
			"window.neon-music-window,\n"
			"window.neon-about-window,\n"
			"dialog.background {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  font-family: \"Google Sans\", \"Roboto\", \"%s\", \"Inter\", sans-serif;\n"
			"}\n"
			"headerbar.titlebar,\n"
			"headerbar.neon-music-headerbar {\n"
			"  background-color: %s;\n"
			"  border-bottom: 1px solid %s;\n"
			"}\n"
			"window:backdrop headerbar.titlebar,\n"
			"window:backdrop headerbar.neon-music-headerbar {\n"
			"  background-color: %s;\n"
			"}\n"
			"headerbar button.titlebutton.close,\n"
			"headerbar button.titlebutton.minimize,\n"
			"headerbar button.titlebutton.maximize,\n"
			"button.titlebutton.neon-wc-btn.close,\n"
			"button.titlebutton.neon-wc-btn.minimize,\n"
			"button.titlebutton.neon-wc-btn.maximize {\n"
			"  min-width: 24px;\n"
			"  min-height: 24px;\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"}\n"
			"headerbar button.titlebutton.close > image,\n"
			"headerbar button.titlebutton.minimize > image,\n"
			"headerbar button.titlebutton.maximize > image,\n"
			"button.titlebutton.neon-wc-btn.close > image,\n"
			"button.titlebutton.neon-wc-btn.minimize > image,\n"
			"button.titlebutton.neon-wc-btn.maximize > image {\n"
			"  -gtk-icon-transform: scale(0.85);\n"
			"  color: %s;\n"
			"}\n"
			"headerbar button.titlebutton.minimize:hover,\n"
			"headerbar button.titlebutton.maximize:hover,\n"
			"button.titlebutton.neon-wc-btn.minimize:hover,\n"
			"button.titlebutton.neon-wc-btn.maximize:hover {\n"
			"  background-color: %s;\n"
			"}\n"
			"headerbar button.titlebutton.close:hover,\n"
			"button.titlebutton.neon-wc-btn.close:hover {\n"
			"  background-color: #E53935;\n"
			"}\n"
			"headerbar button.titlebutton.close:hover > image,\n"
			"button.titlebutton.neon-wc-btn.close:hover > image {\n"
			"  color: #FFFFFF;\n"
			"}\n"
			".neon-nowplaying-view button.titlebutton.neon-wc-btn.close,\n"
			".neon-nowplaying-view button.titlebutton.neon-wc-btn.minimize,\n"
			".neon-nowplaying-view button.titlebutton.neon-wc-btn.maximize {\n"
			"  background-color: rgba(255, 255, 255, 0.14);\n"
			"  color: #FFFFFF;\n"
			"}\n"
			".neon-nowplaying-view button.titlebutton.neon-wc-btn.close > image,\n"
			".neon-nowplaying-view button.titlebutton.neon-wc-btn.minimize > image,\n"
			".neon-nowplaying-view button.titlebutton.neon-wc-btn.maximize > image {\n"
			"  color: #FFFFFF;\n"
			"}\n"
			".neon-content-top,\n"
			".neon-playerbar-wrap {\n"
			"  background-color: %s;\n"
			"}\n"
			".neon-playerbar-card {\n"
			"  background-color: %s;\n"
			"  border-color: %s;\n"
			"  border-radius: 20px;\n"
			"}\n"
			"button.neon-bar-btn.neon-play-btn {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  border-radius: 12px;\n"
			"  box-shadow: none;\n"
			"}\n"
			"button.neon-bar-btn.neon-play-btn image {\n"
			"  color: %s;\n"
			"}\n"
			"headerbar button:not(.titlebutton),\n"
			"headerbar togglebutton:not(.titlebutton),\n"
			"headerbar scalebutton:not(.titlebutton) {\n"
			"  border-radius: 999px;\n"
			"  color: %s;\n"
			"}\n"
			"headerbar togglebutton:not(.titlebutton):checked {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  border-color: transparent;\n"
			"}\n"
			"headerbar button.neon-play-btn {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  border-radius: 14px;\n"
			"  box-shadow: none;\n"
			"}\n"
			"headerbar button.neon-play-btn image {\n"
			"  color: %s;\n"
			"}\n"
			".neon-nowplaying-hud {\n"
			"  background-color: %s;\n"
			"  border: 1px solid %s;\n"
			"  border-radius: 14px;\n"
			"}\n"
			".neon-nowplaying-hud:hover {\n"
			"  background-color: %s;\n"
			"}\n"
			".neon-nowplaying-title {\n"
			"  color: %s;\n"
			"}\n"
			".neon-nowplaying-subtitle,\n"
			"button.neon-nowplaying-time-btn {\n"
			"  color: %s;\n"
			"}\n"
			"scale.neon-seek-scale contents trough highlight {\n"
			"  background-color: %s;\n"
			"}\n"
			"paned.sidebar-paned > separator {\n"
			"  background-color: %s;\n"
			"}\n"
			"paned:not(.sidebar-paned) > separator {\n"
			"  background-color: %s;\n"
			"}\n"
			".neon-sidebar,\n"
			".neon-sidebar scrolledwindow,\n"
			".neon-sidebar viewport,\n"
			"window:backdrop .neon-sidebar,\n"
			"toolbar.sidebar-toolbar {\n"
			"  background-color: transparent;\n"
			"}\n"
			"treeview.neon-sidebar-tree.view,\n"
			"treeview.neon-sidebar-tree.sidebar {\n"
			"  color: %s;\n"
			"}\n"
			"treeview.neon-sidebar-tree.view:selected,\n"
			"treeview.neon-sidebar-tree.view:selected:focus,\n"
			"treeview.neon-sidebar-tree.sidebar:selected,\n"
			"treeview.neon-sidebar-tree.sidebar:selected:focus,\n"
			"treeview.neon-sidebar-tree.view:backdrop:selected,\n"
			"treeview.neon-sidebar-tree.sidebar:backdrop:selected {\n"
			"  background-color: transparent;\n"
			"  background-image: none;\n"
			"  color: %s;\n"
			"}\n"
			"notebook,\n"
			"notebook > stack,\n"
			".neon-entry-view,\n"
			".neon-entry-view scrolledwindow,\n"
			".neon-library-browser,\n"
			".neon-source-toolbar,\n"
			"treeview.neon-track-tree,\n"
			"treeview.neon-property-tree {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"}\n"
			"treeview.neon-track-tree header button,\n"
			"treeview.neon-property-tree header button {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  border-bottom-color: %s;\n"
			"}\n"
			"treeview.neon-track-tree.view:selected,\n"
			"treeview.neon-track-tree.view:selected:focus,\n"
			"treeview.neon-property-tree.view:selected,\n"
			"treeview.neon-property-tree.view:selected:focus {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"}\n"
			".neon-button-bar button,\n"
			".neon-button-bar togglebutton,\n"
			".neon-button-bar menubutton {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  border-color: %s;\n"
			"  border-radius: 999px;\n"
			"}\n"
			".neon-button-bar togglebutton:checked {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"}\n"
			"entry,\n"
			".neon-search-entry entry {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  border-radius: 999px;\n"
			"  border-color: transparent;\n"
			"}\n"
			"entry:focus,\n"
			".neon-search-entry entry:focus {\n"
			"  border-color: %s;\n"
			"}\n"
			".neon-about-group {\n"
			"  background-color: %s;\n"
			"  border-color: %s;\n"
			"}\n"
			"popover.background,\n"
			"menu {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"  border-radius: 16px;\n"
			"  border-color: %s;\n"
			"}\n"
			"popover.background modelbutton,\n"
			"menu > menuitem {\n"
			"  border-radius: 10px;\n"
			"  color: %s;\n"
			"}\n"
			"popover.background modelbutton:hover,\n"
			"menu > menuitem:hover {\n"
			"  background-color: %s;\n"
			"  color: %s;\n"
			"}\n",
			m3.primary, m3.surface, m3.on_surface, m3.surface, m3.on_surface,
			m3.primary_container, m3.on_primary_container, m3.outline_variant,
			m3.surface, m3.on_surface, font,
			m3.surface, m3.outline_variant,
			m3.surface,
			m3_wc_bg, m3.on_surface,
			m3.on_surface,
			m3_wc_hover,
			m3.surface,
			m3.surface_container_high, m3.outline_variant,
			m3.primary, m3.on_primary, m3.on_primary,
			m3.on_surface,
			m3.secondary_container, m3.on_secondary_container,
			m3.primary, m3.on_primary, m3.on_primary,
			m3.surface_container, m3.outline_variant,
			m3.surface_container_high,
			m3.on_surface,
			m3.on_surface_variant,
			m3.primary,
			m3.surface,
			m3.outline_variant,
			m3.on_surface,
			m3.on_surface,
			m3.surface, m3.on_surface,
			m3.surface, m3.on_surface_variant, m3.outline_variant,
			m3.primary_container, m3.on_primary_container,
			m3.surface_container_high, m3.on_surface, m3.outline_variant,
			m3.secondary_container, m3.on_secondary_container,
			m3.surface_container_highest, m3.on_surface,
			m3.primary,
			m3.surface_container, m3.outline_variant,
			m3.surface_container_high, m3.on_surface, m3.outline_variant,
			m3.on_surface,
			m3.primary_container, m3.on_primary_container);
	}

	return g_string_free (css, FALSE);
}

static gboolean
resolve_auto_light_from_desktop (void)
{
	if (theme_state.desktop_settings != NULL) {
		g_autofree char *scheme = g_settings_get_string (theme_state.desktop_settings, "color-scheme");
		if (scheme != NULL) {
			if (g_str_equal (scheme, "prefer-light"))
				return TRUE;
			if (g_str_equal (scheme, "prefer-dark"))
				return FALSE;
		}
	}
	return FALSE;
}

static void
notify_listeners (void)
{
	guint i;

	if (theme_state.listeners == NULL)
		return;

	for (i = 0; i < theme_state.listeners->len; i++) {
		NeonThemeListener *l = &g_array_index (theme_state.listeners, NeonThemeListener, i);
		if (l->callback != NULL)
			l->callback (l->user_data);
	}
}

static void
update_cached_sidebar_colors (const NeonConfig *cfg, gboolean light)
{
	const char *accent = is_valid_hex_color (cfg->accent_color) ? cfg->accent_color : "#0A84FF";
	NeonSidebarColors *sc = &theme_state.sidebar_colors;

	gdk_rgba_parse (&sc->accent, accent);
	if (cfg->ui_style == NEON_UI_STYLE_ANDROID) {
		M3Palette m3;
		m3_palette_from_accent (accent, light, &m3);
		gdk_rgba_parse (&sc->sidebar_bg, m3.surface_container);
		gdk_rgba_parse (&sc->sidebar_backdrop_bg, m3.surface_container);
		gdk_rgba_parse (&sc->view_bg, m3.surface);
		gdk_rgba_parse (&sc->hairline, m3.outline_variant);
	} else {
		gdk_rgba_parse (&sc->sidebar_bg, light ? "#F1F3F8" : "#15161B");
		gdk_rgba_parse (&sc->sidebar_backdrop_bg, light ? "#ECEEF3" : "#181920");
		gdk_rgba_parse (&sc->view_bg, light ? "#FFFFFF" : "#1F2026");
		gdk_rgba_parse (&sc->hairline, light ? "rgba(0, 0, 0, 0.09)" : "rgba(255, 255, 255, 0.095)");
	}
	gdk_rgba_parse (&sc->hover_bg, light ? "rgba(0, 0, 0, 0.048)" : "rgba(255, 255, 255, 0.065)");
}

static void
apply_neon_theme (void)
{
	GtkSettings *gtk_settings;
	gboolean light;
	g_autofree char *css = NULL;

	load_neon_config (&theme_state.config);

	if (theme_state.config.theme_mode == NEON_THEME_MODE_LIGHT)
		light = TRUE;
	else if (theme_state.config.theme_mode == NEON_THEME_MODE_DARK)
		light = FALSE;
	else
		light = resolve_auto_light_from_desktop ();

	theme_state.effective_light = light;
	update_cached_sidebar_colors (&theme_state.config, light);

	gtk_settings = gtk_settings_get_default ();
	if (gtk_settings != NULL) {
		const char *layout = theme_state.config.buttons_right
			? ":minimize,maximize,close"
			: "close,minimize,maximize:";

		g_object_set (gtk_settings,
			      "gtk-application-prefer-dark-theme", !light,
			      "gtk-decoration-layout", layout,
			      "gtk-xft-antialias", 1,
			      "gtk-xft-hinting", 1,
			      "gtk-xft-hintstyle", "hintslight",
			      "gtk-xft-rgba", "none",
			      NULL);
	}

	if (theme_state.provider != NULL) {
		g_autoptr (GError) err = NULL;
		css = build_neon_music_css (&theme_state.config, light);
		if (!gtk_css_provider_load_from_data (theme_state.provider, css, -1, &err) && err != NULL) {
			g_warning ("NEON Music CSS error: %s", err->message);
		}
	}

	notify_listeners ();
}

static gboolean
on_reload_timeout (gpointer user_data)
{
	theme_state.reload_timeout_id = 0;
	apply_neon_theme ();
	return G_SOURCE_REMOVE;
}

static void
schedule_theme_reload (void)
{
	if (theme_state.reload_timeout_id != 0)
		g_source_remove (theme_state.reload_timeout_id);
	theme_state.reload_timeout_id = g_timeout_add (80, on_reload_timeout, NULL);
}

static void
on_config_dir_changed (GFileMonitor      *monitor,
                       GFile             *file,
                       GFile             *other_file,
                       GFileMonitorEvent  event_type,
                       gpointer           user_data)
{
	gboolean relevant = FALSE;

	if (file != NULL) {
		g_autofree char *base = g_file_get_basename (file);
		if (g_strcmp0 (base, "config.toml") == 0)
			relevant = TRUE;
	}
	if (!relevant && other_file != NULL) {
		g_autofree char *other_base = g_file_get_basename (other_file);
		if (g_strcmp0 (other_base, "config.toml") == 0)
			relevant = TRUE;
	}

	if (!relevant)
		return;

	if (event_type == G_FILE_MONITOR_EVENT_CHANGED ||
	    event_type == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT ||
	    event_type == G_FILE_MONITOR_EVENT_CREATED ||
	    event_type == G_FILE_MONITOR_EVENT_MOVED_IN ||
	    event_type == G_FILE_MONITOR_EVENT_RENAMED) {
		schedule_theme_reload ();
	}
}

static void
on_desktop_color_scheme_changed (GSettings  *settings,
                                 const char *key,
                                 gpointer    user_data)
{
	if (theme_state.config.theme_mode == NEON_THEME_MODE_AUTO)
		schedule_theme_reload ();
}

void
neon_theme_init (void)
{
	GdkScreen *screen;
	GSettingsSchemaSource *schema_src;
	g_autofree char *config_dir_path = NULL;
	g_autoptr (GFile) config_dir = NULL;
	g_autoptr (GError) error = NULL;

	if (theme_state.initialized)
		return;

	theme_state.initialized = TRUE;
	theme_state.listeners = g_array_new (FALSE, FALSE, sizeof (NeonThemeListener));

	screen = gdk_screen_get_default ();
	if (screen == NULL)
		return;

	schema_src = g_settings_schema_source_get_default ();
	if (schema_src != NULL) {
		g_autoptr (GSettingsSchema) schema =
			g_settings_schema_source_lookup (schema_src, "org.gnome.desktop.interface", TRUE);
		if (schema != NULL && g_settings_schema_has_key (schema, "color-scheme")) {
			theme_state.desktop_settings = g_settings_new ("org.gnome.desktop.interface");
			theme_state.color_scheme_sig = g_signal_connect (theme_state.desktop_settings,
									 "changed::color-scheme",
									 G_CALLBACK (on_desktop_color_scheme_changed),
									 NULL);
		}
	}

	theme_state.provider = gtk_css_provider_new ();
	gtk_style_context_add_provider_for_screen (screen,
						    GTK_STYLE_PROVIDER (theme_state.provider),
						    GTK_STYLE_PROVIDER_PRIORITY_USER + 1);

	apply_neon_theme ();

	config_dir_path = g_build_filename (g_get_user_config_dir (), "neon-de", NULL);
	config_dir = g_file_new_for_path (config_dir_path);
	theme_state.dir_monitor = g_file_monitor_directory (config_dir,
							    G_FILE_MONITOR_WATCH_MOVES,
							    NULL,
							    &error);
	if (theme_state.dir_monitor != NULL) {
		g_signal_connect (theme_state.dir_monitor,
				  "changed",
				  G_CALLBACK (on_config_dir_changed),
				  NULL);
	} else if (error != NULL) {
		g_debug ("Could not watch NEON DE config dir %s: %s",
			 config_dir_path, error->message);
	}
}

void
neon_theme_shutdown (void)
{
	GdkScreen *screen;

	if (!theme_state.initialized)
		return;

	if (theme_state.reload_timeout_id != 0) {
		g_source_remove (theme_state.reload_timeout_id);
		theme_state.reload_timeout_id = 0;
	}

	if (theme_state.desktop_settings != NULL) {
		if (theme_state.color_scheme_sig != 0) {
			g_signal_handler_disconnect (theme_state.desktop_settings,
						     theme_state.color_scheme_sig);
			theme_state.color_scheme_sig = 0;
		}
		g_clear_object (&theme_state.desktop_settings);
	}

	g_clear_object (&theme_state.dir_monitor);

	if (theme_state.provider != NULL) {
		screen = gdk_screen_get_default ();
		if (screen != NULL) {
			gtk_style_context_remove_provider_for_screen (
				screen, GTK_STYLE_PROVIDER (theme_state.provider));
		}
		g_clear_object (&theme_state.provider);
	}

	g_clear_pointer (&theme_state.listeners, g_array_unref);
	neon_config_clear (&theme_state.config);
	theme_state.initialized = FALSE;
}

gboolean
neon_theme_is_light (void)
{
	return theme_state.effective_light;
}

gboolean
neon_theme_is_android (void)
{
	return theme_state.config.ui_style == NEON_UI_STYLE_ANDROID;
}

gboolean
neon_theme_is_buttons_right (void)
{
	return theme_state.config.buttons_right;
}

double
neon_theme_get_corner_radius (void)
{
	return theme_state.config.corner_radius;
}

void
neon_theme_get_sidebar_colors (NeonSidebarColors *out)
{
	if (out == NULL)
		return;
	if (!theme_state.initialized) {
		neon_config_set_defaults (&theme_state.config);
		update_cached_sidebar_colors (&theme_state.config, FALSE);
	}
	*out = theme_state.sidebar_colors;
}

void
neon_theme_add_change_listener (NeonThemeChangedFunc callback, gpointer user_data)
{
	NeonThemeListener item = { callback, user_data };

	if (theme_state.listeners == NULL || callback == NULL)
		return;

	g_array_append_val (theme_state.listeners, item);
}

void
neon_theme_remove_change_listener (NeonThemeChangedFunc callback, gpointer user_data)
{
	guint i;

	if (theme_state.listeners == NULL || callback == NULL)
		return;

	for (i = 0; i < theme_state.listeners->len; i++) {
		NeonThemeListener *l = &g_array_index (theme_state.listeners, NeonThemeListener, i);
		if (l->callback == callback && l->user_data == user_data) {
			g_array_remove_index (theme_state.listeners, i);
			return;
		}
	}
}
