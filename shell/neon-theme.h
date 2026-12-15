/*
 * neon-theme.h - Live NEON DE macOS Tahoe & Android Material 3 Expressive theme engine
 *
 * Reads ~/.config/neon-de/config.toml and watches it live via GFileMonitor
 * to keep NEON Music (Rhythmbox) synchronized with NEON DE's active theme,
 * UI style (macOS / Android), accent color, typography, density, and
 * window button layout.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>
#include <gdk/gdk.h>

G_BEGIN_DECLS

typedef void (*NeonThemeChangedFunc) (gpointer user_data);

typedef struct
{
	GdkRGBA sidebar_bg;
	GdkRGBA sidebar_backdrop_bg;
	GdkRGBA view_bg;
	GdkRGBA hairline;
	GdkRGBA hover_bg;
	GdkRGBA accent;
} NeonSidebarColors;

void     neon_theme_init                 (void);
void     neon_theme_shutdown             (void);
gboolean neon_theme_is_light             (void);
gboolean neon_theme_is_android           (void);
gboolean neon_theme_is_buttons_right     (void);
double   neon_theme_get_corner_radius    (void);
/**
 * neon_theme_get_sidebar_colors: (skip)
 */
void     neon_theme_get_sidebar_colors   (NeonSidebarColors *out);
/**
 * neon_theme_add_change_listener: (skip)
 */
void     neon_theme_add_change_listener  (NeonThemeChangedFunc callback, gpointer user_data);
/**
 * neon_theme_remove_change_listener: (skip)
 */
void     neon_theme_remove_change_listener (NeonThemeChangedFunc callback, gpointer user_data);

G_END_DECLS
