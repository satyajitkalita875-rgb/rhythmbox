/*
 * neon-playerbar.h - Floating Apple Music style bottom mini-player bar
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gtk/gtk.h>
#include <shell/rb-shell-player.h>
#include <rhythmdb/rhythmdb.h>

G_BEGIN_DECLS

typedef struct _NeonPlayerBar NeonPlayerBar;

typedef void (*NeonPlayerBarOpenNPFunc) (gboolean show_lyrics, gpointer user_data);

/**
 * neon_playerbar_new: (skip)
 */
NeonPlayerBar *neon_playerbar_new        (RBShellPlayer           *player,
					  RhythmDB                *db,
					  NeonPlayerBarOpenNPFunc  on_open_np,
					  gpointer                 user_data);

/**
 * neon_playerbar_get_widget: (skip)
 */
GtkWidget     *neon_playerbar_get_widget (NeonPlayerBar *bar);

/**
 * neon_playerbar_destroy: (skip)
 */
void           neon_playerbar_destroy    (NeonPlayerBar *bar);

G_END_DECLS
