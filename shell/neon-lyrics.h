/*
 * neon-lyrics.h - Apple Music style synced lyrics engine for NEON Music
 *
 * Resolves time-synced (.lrc) and plain lyrics from:
 *  1. Sidecar .lrc / .txt files next to the audio file
 *  2. Local disk cache (~/.cache/neon-music/lyrics/)
 *  3. Embedded audio tags (GStreamer LYRICS / UNSYNCEDLYRICS)
 *  4. Online LRCLIB API (https://lrclib.net) via libsoup-3.0 + json-glib
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>
#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum {
	NEON_LYRICS_STATUS_IDLE = 0,
	NEON_LYRICS_STATUS_LOADING,
	NEON_LYRICS_STATUS_SYNCED,
	NEON_LYRICS_STATUS_PLAIN,
	NEON_LYRICS_STATUS_NOT_FOUND
} NeonLyricsStatus;

typedef struct {
	gint64   time_ms;      /* >= 0 for synced lines, -1 for plain lines */
	char    *text;         /* UTF-8 lyric text (empty string = instrumental break) */
	gboolean is_duet;      /* TRUE for Apple Music v2:/secondary vocalist lines */
	gboolean is_bg;        /* TRUE for Apple Music bg:/background vocal lines */
} NeonLyricLine;

typedef struct {
	NeonLyricsStatus  status;
	GPtrArray        *lines;   /* element-type: NeonLyricLine* */
	char             *source;  /* human-readable source label */
} NeonLyricsResult;

typedef void (*NeonLyricsCallback) (NeonLyricsResult *result, gpointer user_data);

/**
 * neon_lyrics_result_free: (skip)
 */
void              neon_lyrics_result_free        (NeonLyricsResult   *result);

/**
 * neon_lyrics_parse_text: (skip)
 */
NeonLyricsResult *neon_lyrics_parse_text         (const char         *raw_text,
						  const char         *source_label);

/**
 * neon_lyrics_fetch_async: (skip)
 */
void              neon_lyrics_fetch_async        (const char         *uri,
						  const char         *title,
						  const char         *artist,
						  const char         *album,
						  gint64              duration_sec,
						  gboolean            bypass_cache,
						  GCancellable       *cancellable,
						  NeonLyricsCallback  callback,
						  gpointer            user_data);

/**
 * neon_lyrics_save_cache: (skip)
 */
gboolean          neon_lyrics_save_cache         (const char         *title,
						  const char         *artist,
						  const char         *raw_text,
						  gboolean            is_synced);

/**
 * neon_lyrics_find_active_index: (skip)
 */
int               neon_lyrics_find_active_index  (const NeonLyricsResult *result,
						  gint64                  position_ms);

G_END_DECLS
