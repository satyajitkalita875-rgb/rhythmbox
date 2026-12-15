/*
 * neon-nowplaying.h - Apple Music style Now Playing & Synced Lyrics view
 *
 * Full-window immersive backdrop with dynamic blurred album art,
 * hero artwork showcase, playback controls, and 60fps Cairo/Pango
 * Apple Music style time-synced lyrics with click-to-seek.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gtk/gtk.h>
#include <shell/rb-shell-player.h>
#include <rhythmdb/rhythmdb.h>

G_BEGIN_DECLS

typedef struct _NeonNowPlaying NeonNowPlaying;

typedef void (*NeonNowPlayingCloseFunc)     (gpointer user_data);
typedef void (*NeonNowPlayingSheetDragFunc) (gboolean is_drag_start,
					     double   delta_y,
					     double   velocity_y,
					     gboolean is_drag_end,
					     gpointer user_data);

/**
 * neon_nowplaying_new: (skip)
 */
NeonNowPlaying *neon_nowplaying_new              (RBShellPlayer           *player,
						  RhythmDB                *db,
						  GtkWindow               *window,
						  NeonNowPlayingCloseFunc  on_close,
						  gpointer                 close_data);

/**
 * neon_nowplaying_get_widget: (skip)
 */
GtkWidget      *neon_nowplaying_get_widget       (NeonNowPlaying *np);

/**
 * neon_nowplaying_set_active: (skip)
 */
void            neon_nowplaying_set_active       (NeonNowPlaying *np,
						  gboolean        active,
						  gboolean        show_lyrics);

/**
 * neon_nowplaying_toggle_lyrics: (skip)
 */
void            neon_nowplaying_toggle_lyrics    (NeonNowPlaying *np);

/**
 * neon_nowplaying_toggle_queue: (skip)
 */
void            neon_nowplaying_toggle_queue     (NeonNowPlaying *np);

/**
 * neon_nowplaying_is_lyrics_visible: (skip)
 */
gboolean        neon_nowplaying_is_lyrics_visible (NeonNowPlaying *np);

/**
 * neon_nowplaying_refresh_chrome: (skip)
 */
void            neon_nowplaying_refresh_chrome   (NeonNowPlaying *np);

/**
 * neon_nowplaying_set_sheet_drag_callback: (skip)
 */
void            neon_nowplaying_set_sheet_drag_callback (NeonNowPlaying              *np,
							 NeonNowPlayingSheetDragFunc  on_drag,
							 gpointer                     user_data);

/**
 * neon_nowplaying_set_sheet_rounded: (skip)
 */
void            neon_nowplaying_set_sheet_rounded       (NeonNowPlaying *np,
							 gboolean        rounded);

/**
 * neon_nowplaying_destroy: (skip)
 */
void            neon_nowplaying_destroy          (NeonNowPlaying *np);

G_END_DECLS
