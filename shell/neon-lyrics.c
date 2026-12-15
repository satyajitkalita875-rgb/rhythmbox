/*
 * neon-lyrics.c - Apple Music style synced lyrics engine for NEON Music
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"
#include "neon-lyrics.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <glib/gstdio.h>
#include <gst/gst.h>
#include <gst/pbutils/pbutils.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#define NEON_LYRICS_USER_AGENT "NEON-Music/1.0 (https://github.com/satyajitkalita875-rgb/rhythmbox)"

typedef struct {
	char *uri;
	char *title;
	char *artist;
	char *album;
	char *clean_title;
	char *clean_artist;
	char *clean_album;
	gint64 duration_sec;
	gboolean bypass_cache;
	GCancellable *cancellable;
	NeonLyricsCallback callback;
	gpointer user_data;
	SoupSession *session;
	gboolean tried_search;
} LyricsFetchCtx;

static void
lyric_line_free (gpointer data)
{
	NeonLyricLine *line = (NeonLyricLine *) data;
	if (line == NULL)
		return;
	g_free (line->text);
	g_free (line);
}

void
neon_lyrics_result_free (NeonLyricsResult *result)
{
	if (result == NULL)
		return;
	if (result->lines != NULL)
		g_ptr_array_unref (result->lines);
	g_free (result->source);
	g_free (result);
}

static NeonLyricsResult *
lyrics_result_new (NeonLyricsStatus status, const char *source)
{
	NeonLyricsResult *res;

	res = g_new0 (NeonLyricsResult, 1);
	res->status = status;
	res->lines = g_ptr_array_new_with_free_func (lyric_line_free);
	res->source = g_strdup (source != NULL ? source : "");
	return res;
}

static int
compare_lyric_lines (gconstpointer a, gconstpointer b)
{
	const NeonLyricLine *la = *(const NeonLyricLine *const *) a;
	const NeonLyricLine *lb = *(const NeonLyricLine *const *) b;

	if (la->time_ms < lb->time_ms)
		return -1;
	if (la->time_ms > lb->time_ms)
		return 1;
	return 0;
}

/* Strip enhanced word-level LRC timestamps like <00:12.34> and Apple Music
 * vocalist prefixes (v1:, v2:, bg:, [bg:...]) from display text. */
static char *
clean_lyric_line_text (const char *text, gboolean *is_duet_out, gboolean *is_bg_out)
{
	GString *out;
	const char *p;
	char *res;
	gboolean is_duet = FALSE;
	gboolean is_bg = FALSE;

	if (is_duet_out != NULL) *is_duet_out = FALSE;
	if (is_bg_out != NULL) *is_bg_out = FALSE;

	if (text == NULL)
		return g_strdup ("");

	out = g_string_sized_new (strlen (text));
	p = text;
	while (*p != '\0') {
		if (*p == '<' && isdigit ((unsigned char) p[1])) {
			const char *close = strchr (p + 1, '>');
			if (close != NULL && (close - p) <= 14) {
				p = close + 1;
				continue;
			}
		}
		g_string_append_c (out, *p);
		p++;
	}

	res = g_string_free (out, FALSE);
	g_strstrip (res);

	/* Strip Apple Music TTML/Enhanced-LRC speaker tags: v1:, v2:, bg:, [bg:...] */
	if (g_str_has_prefix (res, "[bg:") || g_str_has_prefix (res, "[BG:")) {
		size_t slen = strlen (res);
		char *inner;
		is_bg = TRUE;
		if (slen > 5 && res[slen - 1] == ']')
			inner = g_strndup (res + 4, slen - 5);
		else
			inner = g_strdup (res + 4);
		g_free (res);
		res = g_strstrip (inner);
	}

	if ((res[0] == 'v' || res[0] == 'V') && isdigit ((unsigned char) res[1]) && res[2] == ':') {
		char *rest;
		if (res[1] >= '2')
			is_duet = TRUE;
		rest = g_strdup (res + 3);
		g_free (res);
		res = g_strstrip (rest);
	} else if (g_ascii_strncasecmp (res, "bg:", 3) == 0) {
		char *rest = g_strdup (res + 3);
		is_bg = TRUE;
		g_free (res);
		res = g_strstrip (rest);
	}

	/* Strip any nested word-level timestamps that followed [bg:... */
	if (strchr (res, '<') != NULL) {
		GString *out2 = g_string_sized_new (strlen (res));
		const char *q = res;
		while (*q != '\0') {
			if (*q == '<' && isdigit ((unsigned char) q[1])) {
				const char *close = strchr (q + 1, '>');
				if (close != NULL && (close - q) <= 14) {
					q = close + 1;
					continue;
				}
			}
			g_string_append_c (out2, *q);
			q++;
		}
		g_free (res);
		res = g_string_free (out2, FALSE);
		g_strstrip (res);
	}

	if (is_duet_out != NULL) *is_duet_out = is_duet;
	if (is_bg_out != NULL) *is_bg_out = is_bg;

	return res;
}

/* Parse a single timestamp inside brackets: mm:ss, mm:ss.xx, mm:ss.xxx, mm:ss:xx */
static gboolean
parse_lrc_timestamp (const char *start, const char *end, gint64 *out_ms)
{
	const char *p = start;
	long mins = 0;
	long secs = 0;
	long frac_ms = 0;
	int digits = 0;

	if (p >= end || !isdigit ((unsigned char) *p))
		return FALSE;

	while (p < end && isdigit ((unsigned char) *p)) {
		mins = mins * 10 + (*p - '0');
		p++;
		digits++;
	}
	if (digits == 0 || p >= end || *p != ':')
		return FALSE;
	p++;

	digits = 0;
	while (p < end && isdigit ((unsigned char) *p)) {
		secs = secs * 10 + (*p - '0');
		p++;
		digits++;
	}
	if (digits == 0)
		return FALSE;

	if (p < end && (*p == '.' || *p == ':')) {
		int frac_digits = 0;
		long frac = 0;
		p++;
		while (p < end && isdigit ((unsigned char) *p)) {
			if (frac_digits < 3) {
				frac = frac * 10 + (*p - '0');
				frac_digits++;
			}
			p++;
		}
		if (frac_digits == 1)
			frac_ms = frac * 100;
		else if (frac_digits == 2)
			frac_ms = frac * 10;
		else if (frac_digits == 3)
			frac_ms = frac;
	}

	if (p != end)
		return FALSE;

	*out_ms = (gint64) mins * 60000 + (gint64) secs * 1000 + (gint64) frac_ms;
	return TRUE;
}

NeonLyricsResult *
neon_lyrics_parse_text (const char *raw_text, const char *source_label)
{
	NeonLyricsResult *res;
	g_auto (GStrv) raw_lines = NULL;
	gint64 offset_ms = 0;
	gboolean has_timestamps = FALSE;
	guint i;

	if (raw_text == NULL || *raw_text == '\0')
		return lyrics_result_new (NEON_LYRICS_STATUS_NOT_FOUND, source_label);

	/* Skip UTF-8 BOM if present */
	if ((unsigned char) raw_text[0] == 0xEF &&
	    (unsigned char) raw_text[1] == 0xBB &&
	    (unsigned char) raw_text[2] == 0xBF) {
		raw_text += 3;
	}

	raw_lines = g_strsplit (raw_text, "\n", -1);
	res = lyrics_result_new (NEON_LYRICS_STATUS_PLAIN, source_label);

	/* First pass: inspect for [offset:...] and timestamped lines */
	for (i = 0; raw_lines[i] != NULL; i++) {
		char *line = g_strstrip (raw_lines[i]);
		if (g_ascii_strncasecmp (line, "[offset:", 8) == 0) {
			const char *val = line + 8;
			offset_ms = g_ascii_strtoll (val, NULL, 10);
			continue;
		}
		if (line[0] == '[') {
			const char *close = strchr (line + 1, ']');
			gint64 dummy_ms = 0;
			if (close != NULL && parse_lrc_timestamp (line + 1, close, &dummy_ms)) {
				has_timestamps = TRUE;
			}
		}
	}

	if (has_timestamps) {
		res->status = NEON_LYRICS_STATUS_SYNCED;
		for (i = 0; raw_lines[i] != NULL; i++) {
			const char *p = raw_lines[i];
			GArray *stamps = NULL;

			if (*p == '\0')
				continue;

			/* Skip metadata tags like [ar:...], [ti:...], [al:...], [by:...], [length:...] */
			if (p[0] == '[' && !isdigit ((unsigned char) p[1]))
				continue;

			stamps = g_array_new (FALSE, FALSE, sizeof (gint64));
			while (*p == '[') {
				const char *close = strchr (p + 1, ']');
				gint64 ts_ms = 0;
				if (close != NULL && parse_lrc_timestamp (p + 1, close, &ts_ms)) {
					ts_ms -= offset_ms;
					if (ts_ms < 0)
						ts_ms = 0;
					g_array_append_val (stamps, ts_ms);
					p = close + 1;
				} else {
					break;
				}
			}

			if (stamps->len > 0) {
				gboolean is_duet = FALSE;
				gboolean is_bg = FALSE;
				g_autofree char *cleaned = clean_lyric_line_text (p, &is_duet, &is_bg);
				guint j;

				for (j = 0; j < stamps->len; j++) {
					NeonLyricLine *entry = g_new0 (NeonLyricLine, 1);
					entry->time_ms = g_array_index (stamps, gint64, j);
					entry->text = g_strdup (cleaned);
					entry->is_duet = is_duet;
					entry->is_bg = is_bg;
					g_ptr_array_add (res->lines, entry);
				}
			}

			g_array_unref (stamps);
		}

		if (res->lines->len > 1) {
			g_ptr_array_sort (res->lines, compare_lyric_lines);
		}

		/* Coalesce consecutive empty break markers and strip leading empty markers */
		if (res->lines->len > 0) {
			GPtrArray *filtered = g_ptr_array_new_with_free_func (lyric_line_free);
			gboolean prev_empty = TRUE;

			for (i = 0; i < res->lines->len; i++) {
				NeonLyricLine *src = (NeonLyricLine *) g_ptr_array_index (res->lines, i);
				gboolean is_empty = (src->text == NULL || src->text[0] == '\0');
				if (is_empty && prev_empty)
					continue;
				{
					NeonLyricLine *copy = g_new0 (NeonLyricLine, 1);
					copy->time_ms = src->time_ms;
					copy->text = g_strdup (src->text != NULL ? src->text : "");
					copy->is_duet = src->is_duet;
					copy->is_bg = src->is_bg;
					g_ptr_array_add (filtered, copy);
				}
				prev_empty = is_empty;
			}

			g_ptr_array_unref (res->lines);
			res->lines = filtered;
		}
	} else {
		gboolean prev_empty = TRUE;
		for (i = 0; raw_lines[i] != NULL; i++) {
			char *line = g_strstrip (raw_lines[i]);
			gboolean is_empty = (*line == '\0');
			if (is_empty && prev_empty)
				continue;
			{
				gboolean is_duet = FALSE;
				gboolean is_bg = FALSE;
				NeonLyricLine *entry = g_new0 (NeonLyricLine, 1);
				entry->time_ms = -1;
				entry->text = clean_lyric_line_text (line, &is_duet, &is_bg);
				entry->is_duet = is_duet;
				entry->is_bg = is_bg;
				g_ptr_array_add (res->lines, entry);
			}
			prev_empty = is_empty;
		}
	}

	if (res->lines->len == 0) {
		res->status = NEON_LYRICS_STATUS_NOT_FOUND;
	}

	return res;
}

int
neon_lyrics_find_active_index (const NeonLyricsResult *result, gint64 position_ms)
{
	int lo;
	int hi;
	int ans = -1;

	if (result == NULL || result->status != NEON_LYRICS_STATUS_SYNCED || result->lines == NULL || result->lines->len == 0)
		return -1;

	/* Small lead-in (120ms) so the highlight feels snappy right on the beat like Apple Music */
	position_ms += 120;

	lo = 0;
	hi = (int) result->lines->len - 1;
	while (lo <= hi) {
		int mid = lo + (hi - lo) / 2;
		NeonLyricLine *line = (NeonLyricLine *) g_ptr_array_index (result->lines, mid);
		if (line->time_ms <= position_ms) {
			ans = mid;
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}

	return ans;
}

static char *
clean_metadata_string (const char *input)
{
	GString *out;
	char *trimmed;
	GRegex *re;
	char *tmp;

	if (input == NULL || *input == '\0')
		return g_strdup ("");

	trimmed = g_strdup (input);
	g_strstrip (trimmed);

	/* Strip noisy download suffixes like "(2)", "(Official Video)", "[FLAC]", "(Lyric Video)" */
	re = g_regex_new ("\\s*[\\(\\[](?:[0-9]+|official\\s*[^\\)\\]]*|audio|lyrics?\\s*video|hd|hq|flac|mp3|explicit|remastered[^\\)\\]]*)[\\)\\]]\\s*$",
			  G_REGEX_CASELESS, 0, NULL);
	if (re != NULL) {
		tmp = g_regex_replace (re, trimmed, -1, 0, "", 0, NULL);
		g_free (trimmed);
		trimmed = tmp;
		g_regex_unref (re);
	}

	/* Strip trailing file extensions if title came from filename */
	re = g_regex_new ("\\.(?:flac|mp3|m4a|ogg|opus|wav|aac)$", G_REGEX_CASELESS, 0, NULL);
	if (re != NULL) {
		tmp = g_regex_replace (re, trimmed, -1, 0, "", 0, NULL);
		g_free (trimmed);
		trimmed = tmp;
		g_regex_unref (re);
	}

	out = g_string_new (trimmed);
	g_free (trimmed);
	g_strstrip (out->str);
	return g_string_free (out, FALSE);
}

static char *
get_cache_dir (void)
{
	return g_build_filename (g_get_user_cache_dir (), "neon-music", "lyrics", NULL);
}

static char *
compute_cache_key (const char *title, const char *artist)
{
	g_autofree char *t = clean_metadata_string (title);
	g_autofree char *a = clean_metadata_string (artist);
	g_autofree char *tl = g_utf8_strdown (t, -1);
	g_autofree char *al = g_utf8_strdown (a, -1);
	g_autofree char *combined = g_strdup_printf ("%s|%s", al, tl);

	return g_compute_checksum_for_string (G_CHECKSUM_SHA256, combined, -1);
}

gboolean
neon_lyrics_save_cache (const char *title,
			const char *artist,
			const char *raw_text,
			gboolean    is_synced)
{
	g_autofree char *dir = NULL;
	g_autofree char *key = NULL;
	g_autofree char *path = NULL;
	g_autofree char *other_path = NULL;

	if (raw_text == NULL || *raw_text == '\0')
		return FALSE;

	dir = get_cache_dir ();
	g_mkdir_with_parents (dir, 0755);

	key = compute_cache_key (title, artist);
	{
		g_autofree char *fname = g_strdup_printf ("%s.%s", key, is_synced ? "lrc" : "txt");
		g_autofree char *other = g_strdup_printf ("%s.%s", key, is_synced ? "txt" : "lrc");
		path = g_build_filename (dir, fname, NULL);
		other_path = g_build_filename (dir, other, NULL);
		if (is_synced)
			g_unlink (other_path);
	}

	return g_file_set_contents (path, raw_text, -1, NULL);
}

static char *
read_sidecar_file (const char *uri, gboolean *is_lrc_out)
{
	g_autofree char *filepath = NULL;
	const char *dot;
	g_autofree char *stem = NULL;
	const char *exts[] = { ".lrc", ".LRC", ".txt" };
	guint i;

	if (uri == NULL || !g_str_has_prefix (uri, "file://"))
		return NULL;

	filepath = g_filename_from_uri (uri, NULL, NULL);
	if (filepath == NULL)
		return NULL;

	dot = strrchr (filepath, '.');
	if (dot != NULL)
		stem = g_strndup (filepath, (gsize) (dot - filepath));
	else
		stem = g_strdup (filepath);

	for (i = 0; i < G_N_ELEMENTS (exts); i++) {
		g_autofree char *cand = g_strconcat (stem, exts[i], NULL);
		char *contents = NULL;
		gsize len = 0;
		if (g_file_get_contents (cand, &contents, &len, NULL) && len > 0) {
			if (g_utf8_validate (contents, (gssize) len, NULL)) {
				if (is_lrc_out != NULL)
					*is_lrc_out = (i < 2);
				return contents;
			}
			g_free (contents);
		}
	}

	return NULL;
}

static char *
read_cached_lyrics (const char *title, const char *artist, gboolean *is_lrc_out)
{
	g_autofree char *dir = get_cache_dir ();
	g_autofree char *key = compute_cache_key (title, artist);
	g_autofree char *lrc_name = g_strdup_printf ("%s.lrc", key);
	g_autofree char *txt_name = g_strdup_printf ("%s.txt", key);
	g_autofree char *lrc_path = g_build_filename (dir, lrc_name, NULL);
	g_autofree char *txt_path = g_build_filename (dir, txt_name, NULL);
	char *contents = NULL;
	gsize len = 0;

	if (g_file_get_contents (lrc_path, &contents, &len, NULL) && len > 0) {
		if (is_lrc_out != NULL)
			*is_lrc_out = TRUE;
		return contents;
	}
	g_clear_pointer (&contents, g_free);

	if (g_file_get_contents (txt_path, &contents, &len, NULL) && len > 0) {
		if (is_lrc_out != NULL)
			*is_lrc_out = FALSE;
		return contents;
	}
	g_clear_pointer (&contents, g_free);

	return NULL;
}

static char *
extract_embedded_lyrics_sync (const char *uri)
{
	GstDiscoverer *disc = NULL;
	GstDiscovererInfo *info = NULL;
	const GstTagList *tags = NULL;
	char *lyrics = NULL;
	guint n_ext;
	guint i;

	if (uri == NULL || !g_str_has_prefix (uri, "file://"))
		return NULL;

	disc = gst_discoverer_new (2 * GST_SECOND, NULL);
	if (disc == NULL)
		return NULL;

	info = gst_discoverer_discover_uri (disc, uri, NULL);
	if (info != NULL) {
		tags = gst_discoverer_info_get_tags (info);
		if (tags != NULL) {
			if (gst_tag_list_get_string (tags, GST_TAG_LYRICS, &lyrics) &&
			    lyrics != NULL && *lyrics != '\0') {
				g_object_unref (info);
				g_object_unref (disc);
				return lyrics;
			}
			g_clear_pointer (&lyrics, g_free);

			n_ext = gst_tag_list_get_tag_size (tags, GST_TAG_EXTENDED_COMMENT);
			for (i = 0; i < n_ext; i++) {
				const GValue *val = gst_tag_list_get_value_index (tags, GST_TAG_EXTENDED_COMMENT, i);
				const char *s = (val != NULL && G_VALUE_HOLDS_STRING (val)) ? g_value_get_string (val) : NULL;
				if (s == NULL)
					continue;
				if (g_ascii_strncasecmp (s, "LYRICS=", 7) == 0) {
					lyrics = g_strdup (s + 7);
					break;
				}
				if (g_ascii_strncasecmp (s, "UNSYNCEDLYRICS=", 15) == 0) {
					lyrics = g_strdup (s + 15);
					break;
				}
				if (g_ascii_strncasecmp (s, "SYNCEDLYRICS=", 13) == 0) {
					lyrics = g_strdup (s + 13);
					break;
				}
			}
		}
		g_object_unref (info);
	}
	g_object_unref (disc);

	return lyrics;
}

static void
fetch_ctx_free (LyricsFetchCtx *ctx)
{
	if (ctx == NULL)
		return;
	g_free (ctx->uri);
	g_free (ctx->title);
	g_free (ctx->artist);
	g_free (ctx->album);
	g_free (ctx->clean_title);
	g_free (ctx->clean_artist);
	g_free (ctx->clean_album);
	g_clear_object (&ctx->cancellable);
	g_clear_object (&ctx->session);
	g_free (ctx);
}

static void
deliver_result (LyricsFetchCtx *ctx, NeonLyricsResult *result)
{
	if (ctx->cancellable != NULL && g_cancellable_is_cancelled (ctx->cancellable)) {
		neon_lyrics_result_free (result);
		fetch_ctx_free (ctx);
		return;
	}

	if (ctx->callback != NULL) {
		ctx->callback (result, ctx->user_data);
	} else {
		neon_lyrics_result_free (result);
	}
	fetch_ctx_free (ctx);
}

static NeonLyricsResult *
parse_lrclib_object (JsonObject *obj, const char *title, const char *artist)
{
	const char *synced = NULL;
	const char *plain = NULL;

	if (obj == NULL)
		return NULL;

	if (json_object_has_member (obj, "syncedLyrics") &&
	    !json_object_get_null_member (obj, "syncedLyrics")) {
		synced = json_object_get_string_member (obj, "syncedLyrics");
	}
	if (synced != NULL && *synced != '\0') {
		NeonLyricsResult *res = neon_lyrics_parse_text (synced, "Synced Lyrics · LRCLIB");
		if (res->status == NEON_LYRICS_STATUS_SYNCED) {
			neon_lyrics_save_cache (title, artist, synced, TRUE);
			return res;
		}
		neon_lyrics_result_free (res);
	}

	if (json_object_has_member (obj, "plainLyrics") &&
	    !json_object_get_null_member (obj, "plainLyrics")) {
		plain = json_object_get_string_member (obj, "plainLyrics");
	}
	if (plain != NULL && *plain != '\0') {
		NeonLyricsResult *res = neon_lyrics_parse_text (plain, "Lyrics · LRCLIB");
		if (res->status != NEON_LYRICS_STATUS_NOT_FOUND) {
			neon_lyrics_save_cache (title, artist, plain, FALSE);
			return res;
		}
		neon_lyrics_result_free (res);
	}

	return NULL;
}

static void start_lrclib_search (LyricsFetchCtx *ctx);

static void
on_lrclib_response (GObject *source, GAsyncResult *async_res, gpointer user_data)
{
	LyricsFetchCtx *ctx = (LyricsFetchCtx *) user_data;
	g_autoptr (GBytes) body = NULL;
	g_autoptr (GError) error = NULL;
	g_autoptr (JsonParser) parser = NULL;
	const char *data;
	gsize len = 0;
	JsonNode *root;
	NeonLyricsResult *result = NULL;

	body = soup_session_send_and_read_finish (SOUP_SESSION (source), async_res, &error);

	if (ctx->cancellable != NULL && g_cancellable_is_cancelled (ctx->cancellable)) {
		fetch_ctx_free (ctx);
		return;
	}

	if (body != NULL && error == NULL) {
		data = (const char *) g_bytes_get_data (body, &len);
		if (data != NULL && len > 0) {
			parser = json_parser_new ();
			if (json_parser_load_from_data (parser, data, (gssize) len, NULL)) {
				root = json_parser_get_root (parser);
				if (root != NULL && JSON_NODE_HOLDS_OBJECT (root)) {
					result = parse_lrclib_object (json_node_get_object (root),
								      ctx->title, ctx->artist);
				} else if (root != NULL && JSON_NODE_HOLDS_ARRAY (root)) {
					JsonArray *arr = json_node_get_array (root);
					guint n = json_array_get_length (arr);
					guint i;
					JsonObject *best_synced = NULL;
					gdouble best_synced_diff = 1e9;
					JsonObject *best_plain = NULL;
					gdouble best_plain_diff = 1e9;

					for (i = 0; i < n; i++) {
						JsonObject *item = json_array_get_object_element (arr, i);
						gboolean has_sync = FALSE;
						gboolean has_plain = FALSE;
						gdouble dur = 0.0;
						gdouble diff = 0.0;

						if (item == NULL)
							continue;
						if (json_object_has_member (item, "syncedLyrics") &&
						    !json_object_get_null_member (item, "syncedLyrics")) {
							const char *s = json_object_get_string_member (item, "syncedLyrics");
							has_sync = (s != NULL && *s != '\0');
						}
						if (json_object_has_member (item, "plainLyrics") &&
						    !json_object_get_null_member (item, "plainLyrics")) {
							const char *p = json_object_get_string_member (item, "plainLyrics");
							has_plain = (p != NULL && *p != '\0');
						}
						if (json_object_has_member (item, "duration") &&
						    !json_object_get_null_member (item, "duration")) {
							dur = json_object_get_double_member (item, "duration");
						}

						if (ctx->duration_sec > 0 && dur > 0.0)
							diff = fabs (dur - (gdouble) ctx->duration_sec);
						else
							diff = 50.0 + (gdouble) i;

						if (has_sync && diff < best_synced_diff) {
							best_synced = item;
							best_synced_diff = diff;
						}
						if (has_plain && diff < best_plain_diff) {
							best_plain = item;
							best_plain_diff = diff;
						}
					}

					if (best_synced != NULL) {
						result = parse_lrclib_object (best_synced, ctx->title, ctx->artist);
					}
					if (result == NULL && best_plain != NULL) {
						result = parse_lrclib_object (best_plain, ctx->title, ctx->artist);
					}
				}
			}
		}
	}

	if (result != NULL) {
		deliver_result (ctx, result);
		return;
	}

	if (!ctx->tried_search) {
		ctx->tried_search = TRUE;
		start_lrclib_search (ctx);
		return;
	}

	deliver_result (ctx, lyrics_result_new (NEON_LYRICS_STATUS_NOT_FOUND, ""));
}

static void
start_lrclib_search (LyricsFetchCtx *ctx)
{
	g_autofree char *q_raw = NULL;
	g_autofree char *q_esc = NULL;
	g_autofree char *url = NULL;
	g_autoptr (SoupMessage) msg = NULL;

	if (ctx->clean_artist != NULL && *ctx->clean_artist != '\0')
		q_raw = g_strdup_printf ("%s %s", ctx->clean_artist, ctx->clean_title);
	else
		q_raw = g_strdup (ctx->clean_title);

	q_esc = g_uri_escape_string (q_raw, NULL, TRUE);
	url = g_strdup_printf ("https://lrclib.net/api/search?q=%s", q_esc);

	msg = soup_message_new ("GET", url);
	if (msg == NULL) {
		deliver_result (ctx, lyrics_result_new (NEON_LYRICS_STATUS_NOT_FOUND, ""));
		return;
	}

	soup_session_send_and_read_async (ctx->session,
					  msg,
					  G_PRIORITY_DEFAULT,
					  ctx->cancellable,
					  on_lrclib_response,
					  ctx);
}

static void
start_lrclib_get (LyricsFetchCtx *ctx)
{
	g_autofree char *t_esc = NULL;
	g_autofree char *a_esc = NULL;
	g_autofree char *al_esc = NULL;
	GString *url;
	g_autoptr (SoupMessage) msg = NULL;

	if (ctx->clean_title == NULL || *ctx->clean_title == '\0') {
		deliver_result (ctx, lyrics_result_new (NEON_LYRICS_STATUS_NOT_FOUND, ""));
		return;
	}

	ctx->session = soup_session_new ();
	soup_session_set_user_agent (ctx->session, NEON_LYRICS_USER_AGENT);
	soup_session_set_timeout (ctx->session, 8);

	if (ctx->clean_artist == NULL || *ctx->clean_artist == '\0') {
		ctx->tried_search = TRUE;
		start_lrclib_search (ctx);
		return;
	}

	t_esc = g_uri_escape_string (ctx->clean_title, NULL, TRUE);
	a_esc = g_uri_escape_string (ctx->clean_artist, NULL, TRUE);

	url = g_string_new ("https://lrclib.net/api/get?");
	g_string_append_printf (url, "track_name=%s&artist_name=%s", t_esc, a_esc);
	if (ctx->clean_album != NULL && *ctx->clean_album != '\0') {
		al_esc = g_uri_escape_string (ctx->clean_album, NULL, TRUE);
		g_string_append_printf (url, "&album_name=%s", al_esc);
	}
	if (ctx->duration_sec > 0) {
		g_string_append_printf (url, "&duration=%" G_GINT64_FORMAT, ctx->duration_sec);
	}

	msg = soup_message_new ("GET", url->str);
	g_string_free (url, TRUE);

	if (msg == NULL) {
		deliver_result (ctx, lyrics_result_new (NEON_LYRICS_STATUS_NOT_FOUND, ""));
		return;
	}

	soup_session_send_and_read_async (ctx->session,
					  msg,
					  G_PRIORITY_DEFAULT,
					  ctx->cancellable,
					  on_lrclib_response,
					  ctx);
}

static void
local_probe_thread (GTask        *task,
		    gpointer      source_object,
		    gpointer      task_data,
		    GCancellable *cancellable)
{
	LyricsFetchCtx *ctx = (LyricsFetchCtx *) task_data;
	g_autofree char *raw = NULL;
	gboolean is_lrc = FALSE;
	NeonLyricsResult *res = NULL;

	if (g_cancellable_is_cancelled (cancellable)) {
		g_task_return_pointer (task, NULL, NULL);
		return;
	}

	/* 1. Sidecar .lrc / .txt next to the audio file */
	raw = read_sidecar_file (ctx->uri, &is_lrc);
	if (raw != NULL) {
		res = neon_lyrics_parse_text (raw, is_lrc ? "Synced Lyrics · Local .lrc" : "Local Lyrics");
		if (res->status != NEON_LYRICS_STATUS_NOT_FOUND) {
			g_task_return_pointer (task, res, (GDestroyNotify) neon_lyrics_result_free);
			return;
		}
		neon_lyrics_result_free (res);
		g_clear_pointer (&raw, g_free);
	}

	/* 2. Local disk cache */
	if (!ctx->bypass_cache) {
		raw = read_cached_lyrics (ctx->title, ctx->artist, &is_lrc);
		if (raw != NULL) {
			res = neon_lyrics_parse_text (raw, is_lrc ? "Synced Lyrics" : "Lyrics");
			if (res->status != NEON_LYRICS_STATUS_NOT_FOUND) {
				g_task_return_pointer (task, res, (GDestroyNotify) neon_lyrics_result_free);
				return;
			}
			neon_lyrics_result_free (res);
			g_clear_pointer (&raw, g_free);
		}
	}

	/* 3. Embedded audio tags (FLAC/MP3/M4A) */
	if (!g_cancellable_is_cancelled (cancellable)) {
		raw = extract_embedded_lyrics_sync (ctx->uri);
		if (raw != NULL) {
			res = neon_lyrics_parse_text (raw, "Embedded Lyrics");
			if (res->status != NEON_LYRICS_STATUS_NOT_FOUND) {
				g_task_return_pointer (task, res, (GDestroyNotify) neon_lyrics_result_free);
				return;
			}
			neon_lyrics_result_free (res);
			g_clear_pointer (&raw, g_free);
		}
	}

	g_task_return_pointer (task, NULL, NULL);
}

static void
on_local_probe_done (GObject *source, GAsyncResult *async_res, gpointer user_data)
{
	LyricsFetchCtx *ctx = (LyricsFetchCtx *) user_data;
	NeonLyricsResult *res;

	res = (NeonLyricsResult *) g_task_propagate_pointer (G_TASK (async_res), NULL);
	if (ctx->cancellable != NULL && g_cancellable_is_cancelled (ctx->cancellable)) {
		neon_lyrics_result_free (res);
		fetch_ctx_free (ctx);
		return;
	}

	if (res != NULL) {
		deliver_result (ctx, res);
		return;
	}

	/* 4. Online LRCLIB query */
	start_lrclib_get (ctx);
}

void
neon_lyrics_fetch_async (const char         *uri,
			 const char         *title,
			 const char         *artist,
			 const char         *album,
			 gint64              duration_sec,
			 gboolean            bypass_cache,
			 GCancellable       *cancellable,
			 NeonLyricsCallback  callback,
			 gpointer            user_data)
{
	LyricsFetchCtx *ctx;
	g_autoptr (GTask) task = NULL;
	const char *eff_title = (title != NULL) ? title : "";
	const char *eff_artist = (artist != NULL) ? artist : "";
	const char *eff_album = (album != NULL) ? album : "";

	ctx = g_new0 (LyricsFetchCtx, 1);
	ctx->uri = g_strdup (uri);
	ctx->title = g_strdup (eff_title);
	ctx->artist = g_strdup (eff_artist);
	ctx->album = g_strdup (eff_album);
	ctx->clean_title = clean_metadata_string (eff_title);
	ctx->clean_artist = clean_metadata_string (eff_artist);
	ctx->clean_album = clean_metadata_string (eff_album);
	ctx->duration_sec = duration_sec;
	ctx->bypass_cache = bypass_cache;
	ctx->cancellable = cancellable != NULL ? g_object_ref (cancellable) : NULL;
	ctx->callback = callback;
	ctx->user_data = user_data;

	/* Ignore placeholder "Unknown" artist/album */
	if (g_ascii_strcasecmp (ctx->clean_artist, "Unknown") == 0) {
		g_free (ctx->clean_artist);
		ctx->clean_artist = g_strdup ("");
	}
	if (g_ascii_strcasecmp (ctx->clean_album, "Unknown") == 0) {
		g_free (ctx->clean_album);
		ctx->clean_album = g_strdup ("");
	}

	/* If artist is missing but title looks like "Artist - Song", split cleanly */
	if (*ctx->clean_artist == '\0' && strstr (ctx->clean_title, " - ") != NULL) {
		char *sep = strstr (ctx->clean_title, " - ");
		char *a = g_strndup (ctx->clean_title, (gsize) (sep - ctx->clean_title));
		char *t = g_strdup (sep + 3);
		g_free (ctx->clean_artist);
		g_free (ctx->clean_title);
		ctx->clean_artist = g_strstrip (a);
		ctx->clean_title = g_strstrip (t);
	}

	task = g_task_new (NULL, ctx->cancellable, on_local_probe_done, ctx);
	g_task_set_task_data (task, ctx, NULL);
	g_task_run_in_thread (task, local_probe_thread);
}
