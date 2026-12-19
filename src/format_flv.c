/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* format_flv.c
 *
 * FLV source format (video/x-flv, audio/x-flv, video/flv).
 *
 *  - The 13 byte FLV file header, the last onMetaData script tag and the latest
 *    AVC (H.264) and AAC sequence header tags are kept and sent to every new
 *    listener first, so a player can decode from any point.
 *  - Tags are passed on whole. A block that starts with a video keyframe (or any
 *    audio tag on an audio only stream) is marked SOURCE_BLOCK_SYNC, so new
 *    listeners start on a picture they can decode.
 *
 * 2026-12-09  Initial version (RTMP ingest for DJ Pulse / The TV Decks).
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "refbuf.h"
#include "source.h"
#include "client.h"
#include "stats.h"
#include "format.h"
#include "format_flv.h"
#include "media_info.h"
#include "icy_inject.h"

#define CATMODULE "format-flv"
#include "logging.h"
#include "global.h"

#define FLV_READ_SLICE      16384
#define FLV_BLOCK_TARGET    16384
#define FLV_MAX_TAG         (8 * 1024 * 1024)
#define FLV_MAX_QBLOCK      60000       /* source.c aborts on queue blocks over 66000 bytes */

typedef struct
{
    unsigned char *buf;         /* bytes read from the source, not yet cut into tags */
    size_t len, cap;
    int got_file_header;
    unsigned char file_header[13];
    refbuf_t *meta;             /* whole tags incl. their PreviousTagSize */
    refbuf_t *avc;
    refbuf_t *aac;
    refbuf_t *header;           /* file header + meta + avc + aac, shared with listeners */
    int header_dirty;
    int has_video;
    int file_headers_written;
    refbuf_t *pending;          /* the rest of a block that was split into queue sized pieces */
    int mi_seen;                /* media_info: 1 = first video tag seen, 2 = first audio tag */
    media_rate_t rate;          /* measured video / audio bitrates */
    icy_src_t *icy;             /* ICY title blocks for listeners that ask (kept across resets) */
    unsigned title_version;     /* in-stream title tag: last icy version sent */
    time_t title_sent;          /* ... and when (repeated every 30 s for new listeners) */
} flv_source_t;

typedef struct
{
    refbuf_t *header;
    unsigned int pos;
    icy_cli_t icy;
} flv_client_t;

static refbuf_t *flv_get_buffer (source_t *source);
static int  flv_write_buf_to_client (client_t *client);
static void flv_write_buf_to_file (source_t *source, refbuf_t *refbuf);
static int  flv_create_client_data (format_plugin_t *format, mc_http_t *http, client_t *client);
static void flv_free_client_data (client_t *client);
static void flv_free_plugin (format_plugin_t *plugin, client_t *client);
static void flv_apply_client (format_plugin_t *plugin, client_t *client);


static void flv_state_reset (flv_source_t *st)
{
    icy_src_t *icy = st->icy;
    free (st->buf);
    refbuf_release (st->meta);
    refbuf_release (st->avc);
    refbuf_release (st->aac);
    refbuf_release (st->header);
    while (st->pending)
    {
        refbuf_t *n = st->pending->next;
        st->pending->next = NULL;
        refbuf_release (st->pending);
        st->pending = n;
    }
    memset (st, 0, sizeof (*st));
    st->icy = icy;
}

/* /admin/metadata: title / artist / url, NULL tag = commit (2026-12-10). */
static void flv_set_tag (format_plugin_t *plugin, const char *tag, const char *value, const char *charset)
{
    flv_source_t *st = plugin->_state;
    (void)charset;
    if (st && st->icy) icy_src_set_tag (st->icy, tag, value);
}


int format_flv_get_plugin (format_plugin_t *plugin)
{
    flv_source_t *st = calloc (1, sizeof (flv_source_t));
    if (st == NULL)
        return -1;

    plugin->get_buffer = flv_get_buffer;
    plugin->write_buf_to_client = flv_write_buf_to_client;
    plugin->create_client_data = flv_create_client_data;
    plugin->free_plugin = flv_free_plugin;
    plugin->write_buf_to_file = flv_write_buf_to_file;
    st->icy = calloc (1, sizeof (icy_src_t));
    if (st->icy) icy_src_init (st->icy);
    plugin->set_tag = flv_set_tag;
    plugin->apply_settings = NULL;
    plugin->apply_client = flv_apply_client;
    plugin->_state = st;
    if (plugin->contenttype == NULL || strncmp (plugin->contenttype, "audio/", 6) != 0)
        plugin->flags |= FORMAT_FL_VIDEO;
    return 0;
}


static void flv_free_plugin (format_plugin_t *plugin, client_t *client)
{
    flv_source_t *st = plugin->_state;
    (void)client;
    if (st == NULL)
        return;
    flv_state_reset (st);
    if (st->icy) { icy_src_free (st->icy); free (st->icy); }
    free (st);
    plugin->_state = NULL;
}


static void flv_apply_client (format_plugin_t *plugin, client_t *client)
{
    flv_source_t *st = plugin->_state;
    const char *s;

    flv_state_reset (st);
    free (plugin->contenttype);
    plugin->contenttype = NULL;
    if (client == NULL)
        return;
    s = plugin->parser ? httpp_getvar (plugin->parser, "content-type") : NULL;
    plugin->contenttype = strdup (s ? s : "video/x-flv");
}


/* Copy one whole tag (header + data + PreviousTagSize) into a new refbuf. */
static refbuf_t *flv_tag_copy (const unsigned char *p, size_t total)
{
    refbuf_t *r = refbuf_new ((unsigned)total);
    memcpy (r->data, p, total);
    r->len = (unsigned)total;
    return r;
}


static void flv_keep (refbuf_t **slot, const unsigned char *p, size_t total)
{
    refbuf_release (*slot);
    *slot = flv_tag_copy (p, total);
}


/* What new listeners get first. Built again only when a part changed. */
static void flv_rebuild_header (flv_source_t *st)
{
    unsigned total = 13, pos = 0;
    refbuf_t *parts[3] = { st->meta, st->avc, st->aac };
    refbuf_t *h;
    int i;

    for (i = 0; i < 3; i++)
        if (parts[i]) total += parts[i]->len;
    h = refbuf_new (total);
    memcpy (h->data, st->file_header, 13);
    pos = 13;
    for (i = 0; i < 3; i++)
    {
        if (parts[i] == NULL) continue;
        memcpy (h->data + pos, parts[i]->data, parts[i]->len);
        pos += parts[i]->len;
    }
    h->len = pos;
    refbuf_release (st->header);    /* listeners keep their own reference */
    st->header = h;
    st->header_dirty = 0;
}


static int flv_tag_is_sync (flv_source_t *st, const unsigned char *t)
{
    int type = t[0] & 0x1f;
    if (type == 9)
        return (t[11] >> 4) == 1;              /* keyframe */
    if (type == 8)
        return st->has_video == 0;              /* audio only: any tag */
    return 0;
}


/* In-stream titles (2026-12-10): an FLV script tag "onMetaData" { title, artist } built from the
 * /admin/metadata title, so FLV players that read metadata during playback (FFmpeg based, e.g. VLC
 * over https where ICY is not read) see each new title. Returns the tag (header + body +
 * PreviousTagSize) or NULL when there is nothing to send. */
static unsigned char *flv_title_tag (flv_source_t *st, uint32_t ts, size_t *len)
{
    char title[512], artist[256];
    unsigned char *t;
    size_t tl, al, body, o = 0;
    time_t now = time (NULL);

    if (st->icy == NULL || !st->icy->ready) return NULL;
    thread_mutex_lock (&st->icy->lock);
    if (st->icy->version == 0 || (st->icy->version == st->title_version && now - st->title_sent < 30))
    {
        thread_mutex_unlock (&st->icy->lock);
        return NULL;
    }
    snprintf (title, sizeof title, "%s", st->icy->title);
    snprintf (artist, sizeof artist, "%s", st->icy->artist);
    st->title_version = st->icy->version;
    thread_mutex_unlock (&st->icy->lock);
    st->title_sent = now;

    tl = strlen (title); al = strlen (artist);
    /* "onMetaData" string + ECMA array of 2 string entries + end marker */
    body = (1 + 2 + 10) + (1 + 4) + (2 + 5 + 1 + 2 + tl) + (2 + 6 + 1 + 2 + al) + 3;
    t = malloc (11 + body + 4);
    if (t == NULL) return NULL;
    t[o++] = 18;
    t[o++] = (body >> 16) & 255; t[o++] = (body >> 8) & 255; t[o++] = body & 255;
    t[o++] = (ts >> 16) & 255; t[o++] = (ts >> 8) & 255; t[o++] = ts & 255; t[o++] = (ts >> 24) & 255;
    t[o++] = 0; t[o++] = 0; t[o++] = 0;
    t[o++] = 0x02; t[o++] = 0; t[o++] = 10; memcpy (t + o, "onMetaData", 10); o += 10;
    t[o++] = 0x08; t[o++] = 0; t[o++] = 0; t[o++] = 0; t[o++] = 2;
    t[o++] = 0; t[o++] = 5; memcpy (t + o, "title", 5); o += 5;
    t[o++] = 0x02; t[o++] = (tl >> 8) & 255; t[o++] = tl & 255; memcpy (t + o, title, tl); o += tl;
    t[o++] = 0; t[o++] = 6; memcpy (t + o, "artist", 6); o += 6;
    t[o++] = 0x02; t[o++] = (al >> 8) & 255; t[o++] = al & 255; memcpy (t + o, artist, al); o += al;
    t[o++] = 0; t[o++] = 0; t[o++] = 9;
    t[o++] = ((11 + body) >> 24) & 255; t[o++] = ((11 + body) >> 16) & 255; t[o++] = ((11 + body) >> 8) & 255; t[o++] = (11 + body) & 255;
    *len = o;
    return t;
}


/* Cut complete tags out of st->buf into one block. Returns NULL when more data is needed. */
static refbuf_t *flv_take_block (source_t *source, flv_source_t *st)
{
    size_t off = 0;
    int first = 1, sync = 0;
    unsigned char *out = NULL;
    size_t out_len = 0, out_cap = 0;
    refbuf_t *r;

    if (!st->got_file_header)
    {
        if (st->len < 13)
            return NULL;
        if (memcmp (st->buf, "FLV", 3) != 0)
        {
            ERROR1 ("source on %s is not FLV (no FLV signature)", source->mount);
            source->flags &= ~SOURCE_RUNNING;
            return NULL;
        }
        memcpy (st->file_header, st->buf, 13);
        st->file_header[9] = st->file_header[10] = st->file_header[11] = st->file_header[12] = 0;
        st->got_file_header = 1;
        st->header_dirty = 1;
        off = 13;
        media_info_flv_start (source);
        media_info_rate_init (source, &st->rate);
    }
    while (st->len - off >= 11)
    {
        const unsigned char *t = st->buf + off;
        size_t size = ((size_t)t[1] << 16) | ((size_t)t[2] << 8) | t[3];
        size_t total = 11 + size + 4;
        int type = t[0] & 0x1f;
        int keep = 1;

        if (size > FLV_MAX_TAG)
        {
            ERROR2 ("FLV tag of %lu bytes on %s is too large, dropping the source", (unsigned long)size, source->mount);
            source->flags &= ~SOURCE_RUNNING;
            free (out);
            return NULL;
        }
        if (st->len - off < total)
            break;
        media_info_rate_add (source, &st->rate, type == 9 ? 1 : (type == 8 ? 2 : 0), total);
        if (type == 18)
            media_info_flv_meta (source, t + 11, size);
        else if ((type == 8 || type == 9) && size >= 1)
            media_info_flv_tag (source, type, t + 11, size, &st->mi_seen);
        if (type == 9 && size >= 2)
        {
            st->has_video = 1;
            if ((t[11] & 0x0f) == 7 && t[12] == 0)          /* AVC sequence header */
            {
                flv_keep (&st->avc, t, total);
                st->header_dirty = 1;
                keep = 0;
            }
        }
        else if (type == 8 && size >= 2 && (t[11] >> 4) == 10 && t[12] == 0)   /* AAC sequence header */
        {
            flv_keep (&st->aac, t, total);
            st->header_dirty = 1;
            keep = 0;
        }
        else if (type == 18)
        {
            flv_keep (&st->meta, t, total);
            st->header_dirty = 1;
        }
        if (keep)
        {
            int is_sync = flv_tag_is_sync (st, t);
            if (!first && (is_sync || out_len + total > FLV_BLOCK_TARGET))
                break;                                      /* next block starts here */
            if (first)
            {
                sync = is_sync;
                if (is_sync)
                {
                    /* a new title (or the 30 s repeat) goes first in a block that starts on a keyframe */
                    size_t ml = 0;
                    uint32_t ts = ((uint32_t)t[7] << 24) | ((uint32_t)t[4] << 16) | ((uint32_t)t[5] << 8) | t[6];
                    unsigned char *mt = flv_title_tag (st, ts, &ml);
                    if (mt)
                    {
                        out_cap = ml + total + FLV_BLOCK_TARGET;
                        out = realloc (out, out_cap);
                        memcpy (out, mt, ml);
                        out_len = ml;
                        free (mt);
                    }
                }
            }
            if (out_len + total > out_cap)
            {
                out_cap = out_len + total + FLV_BLOCK_TARGET;
                out = realloc (out, out_cap);
            }
            memcpy (out + out_len, t, total);
            out_len += total;
            first = 0;
        }
        off += total;
    }
    if (off > 0)
    {
        memmove (st->buf, st->buf + off, st->len - off);
        st->len -= off;
    }
    if (st->header_dirty && st->got_file_header)
        flv_rebuild_header (st);
    if (out_len == 0)
    {
        free (out);
        return NULL;
    }
    {
        /* one queue block, or a chain of pieces when a big keyframe does not fit; only the first is a start point */
        refbuf_t *first_r = NULL, *last = NULL;
        size_t done = 0;
        while (done < out_len)
        {
            size_t n = out_len - done > FLV_MAX_QBLOCK ? FLV_MAX_QBLOCK : out_len - done;
            refbuf_t *piece = refbuf_new ((unsigned)n);
            memcpy (piece->data, out + done, n);
            piece->len = (unsigned)n;
            if (first_r == NULL) first_r = piece; else last->next = piece;
            last = piece;
            done += n;
        }
        free (out);
        r = first_r;
        if (sync)
            r->flags |= SOURCE_BLOCK_SYNC;
        st->pending = r->next;
        r->next = NULL;
        return r;
    }
}


static refbuf_t *flv_get_buffer (source_t *source)
{
    flv_source_t *st = source->format->_state;
    format_plugin_t *format = source->format;
    refbuf_t *r;
    int bytes;

    if (st->pending)
    {
        r = st->pending;
        st->pending = r->next;
        r->next = NULL;
        source->client->queue_pos += r->len;
        return r;
    }
    while (1)
    {
        r = flv_take_block (source, st);
        if (r)
        {
            source->client->queue_pos += r->len;
            return r;
        }
        if ((source->flags & SOURCE_RUNNING) == 0)
            return NULL;
        if (st->cap - st->len < FLV_READ_SLICE)
        {
            size_t ncap = st->cap ? st->cap * 2 : FLV_READ_SLICE * 4;
            unsigned char *nb;
            if (ncap > FLV_MAX_TAG * 2 + FLV_READ_SLICE)
            {
                ERROR1 ("FLV input buffer on %s grew too large, dropping the source", source->mount);
                source->flags &= ~SOURCE_RUNNING;
                return NULL;
            }
            nb = realloc (st->buf, ncap);
            if (nb == NULL)
                return NULL;
            st->buf = nb;
            st->cap = ncap;
        }
        bytes = client_read_bytes (source->client, st->buf + st->len, FLV_READ_SLICE);
        if (bytes <= 0)
            return NULL;
        st->len += bytes;
        format->read_bytes += bytes;
        rate_add (source->in_bitrate, bytes, source->client->worker->current_time.tv_sec);   /* incoming_bitrate */
    }
}


static int flv_create_client_data (format_plugin_t *format, mc_http_t *http, client_t *client)
{
    flv_client_t *cd = calloc (1, sizeof (flv_client_t));
    flv_source_t *st = format->_state;

    if (cd && st && st->header)
    {
        cd->header = st->header;
        refbuf_addref (cd->header);
    }
    client->format_data = cd;
    client->free_client_data = flv_free_client_data;
    icy_cli_prepare (client);
    /* Do NOT give the client an empty refbuf here (format_ebml.c does): mc_http_complete chains the HTTP
     * response in front of it and the listener then gets those uninitialised bytes as intro content. */
    {
        int r = format_client_headers (format, http, client);
        if (r >= 0 && cd) icy_cli_setup (client, http, &cd->icy);
        return r;
    }
}


static void flv_free_client_data (client_t *client)
{
    flv_client_t *cd = client->format_data;
    if (cd)
    {
        refbuf_release (cd->header);
        icy_cli_free (&cd->icy);
        free (cd);
    }
    client->format_data = NULL;
}


static int flv_write_buf_to_client (client_t *client)
{
    flv_client_t *cd = client->format_data;
    source_t *source = client->shared_data;
    flv_source_t *st = (source && source->format) ? source->format->_state : NULL;
    icy_src_t *icy = st ? st->icy : NULL;

    if (cd && cd->header && cd->pos < cd->header->len)
    {
        int ret = cd->icy.interval
            ? icy_send (client, &cd->icy, icy, cd->header->data + cd->pos, cd->header->len - cd->pos)
            : client_send_bytes (client, cd->header->data + cd->pos, cd->header->len - cd->pos);
        if (ret > 0)
            cd->pos += ret;
        return ret;
    }
    if (cd && cd->icy.interval)
        return icy_write_queue (client, &cd->icy, icy);
    return format_generic_write_to_client (client);
}


static void flv_write_buf_to_file (source_t *source, refbuf_t *refbuf)
{
    flv_source_t *st = source->format->_state;

    if (st->file_headers_written == 0 && st->header)
    {
        if (fwrite (st->header->data, 1, st->header->len, source->dumpfile) != st->header->len)
            goto fail;
        st->file_headers_written = 1;
    }
    if (fwrite (refbuf->data, 1, refbuf->len, source->dumpfile) != refbuf->len)
        goto fail;
    return;
fail:
    WARN0 ("Write to dump file failed, disabling");
    fclose (source->dumpfile);
    source->dumpfile = NULL;
}
