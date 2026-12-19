/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* icy_inject.c: ICY title metadata for video mounts (FLV / WebM), 2026-12-10 (Dave).
 *
 * Title streaming for players: a listener that sends "Icy-MetaData: 1" gets
 * "icy-metaint: 16000" and, every 16000 stream bytes, a metadata block:
 *   one length byte (n), then n*16 bytes "StreamTitle='Artist - Title';StreamUrl='...';" + NUL padding,
 * or a single 0 byte when the title has not changed since that listener's last block.
 * The player (VLC etc.) removes the blocks before demuxing and shows the title as "Now playing".
 * Listeners that do not ask get the stream unchanged.
 *
 * The current block lives in the source plugin's icy_src_t (mutex); each listener copies it when
 * its version changed, so no reference counting crosses threads.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "client.h"
#include "format.h"
#include "params.h"
#include "icy_inject.h"

#define CATMODULE "icy-inject"
#include "logging.h"

#define ICY_MAX_TEXT (255 * 16)

void icy_src_init (icy_src_t *s)
{
    memset (s, 0, sizeof (*s));
    thread_mutex_create (&s->lock);
    s->ready = 1;
}

void icy_src_free (icy_src_t *s)
{
    if (s == NULL || !s->ready) return;
    thread_mutex_lock (&s->lock);
    refbuf_release (s->block);
    s->block = NULL;
    thread_mutex_unlock (&s->lock);
    thread_mutex_destroy (&s->lock);
    s->ready = 0;
}

/* ' would end the StreamTitle early in most players: use a typographic apostrophe. */
static void icy_clean (char *dst, size_t dsz, const char *src)
{
    size_t o = 0;
    for (; src && *src && o + 4 < dsz; src++)
    {
        if (*src == '\'') { memcpy (dst + o, "\xE2\x80\x99", 3); o += 3; }
        else if ((unsigned char)*src >= 0x20) dst[o++] = *src;
    }
    dst[o] = 0;
}

/* tag NULL = commit: build the block from what was set. */
void icy_src_set_tag (icy_src_t *s, const char *tag, const char *value)
{
    if (s == NULL || !s->ready) return;
    thread_mutex_lock (&s->lock);
    if (tag)
    {
        char *dst = NULL; size_t dsz = 0;
        if (strcmp (tag, "title") == 0) { dst = s->title; dsz = sizeof (s->title); }
        else if (strcmp (tag, "artist") == 0) { dst = s->artist; dsz = sizeof (s->artist); }
        else if (strcmp (tag, "url") == 0) { dst = s->url; dsz = sizeof (s->url); }
        if (dst) icy_clean (dst, dsz, value ? value : "");
    }
    else
    {
        char text[ICY_MAX_TEXT + 1], song[800];
        int tl, n;
        refbuf_t *b;
        if (s->artist[0] && s->title[0]) snprintf (song, sizeof (song), "%s - %s", s->artist, s->title);
        else snprintf (song, sizeof (song), "%s", s->title[0] ? s->title : s->artist);
        tl = snprintf (text, sizeof (text), "StreamTitle='%s';StreamUrl='%s';", song, s->url);
        if (tl > ICY_MAX_TEXT) tl = ICY_MAX_TEXT;
        n = (tl + 15) / 16;
        b = refbuf_new (1 + n * 16);
        memset (b->data, 0, 1 + n * 16);
        b->data[0] = (char)n;
        memcpy (b->data + 1, text, tl);
        b->len = 1 + n * 16;
        refbuf_release (s->block);
        s->block = b;
        s->version++;
        DEBUG1 ("icy block now \"%s\"", song);
    }
    thread_mutex_unlock (&s->lock);
}

void icy_cli_prepare (client_t *client)
{
    const char *m = httpp_getvar (client->parser, "icy-metadata");
    if (m && atoi (m))
    {
        httpp_deletevar (client->parser, HTTPP_VAR_VERSION);
        httpp_setvar (client->parser, HTTPP_VAR_VERSION, "1.0");   /* no chunked encoding, like the MP3 reader */
    }
}

void icy_cli_setup (client_t *client, mc_http_t *http, icy_cli_t *c)
{
    const char *m = httpp_getvar (client->parser, "icy-metadata");
    memset (c, 0, sizeof (*c));
    if (m && atoi (m) && (client->flags & CLIENT_AUTHENTICATED) && (client->flags & CLIENT_CHUNKED) == 0)
    {
        c->interval = ICY_INJECT_INTERVAL;
        mc_http_printf (http, "icy-metaint", 0, "%u", c->interval);
    }
}

void icy_cli_free (icy_cli_t *c)
{
    if (c == NULL) return;
    refbuf_release (c->cur);
    c->cur = NULL;
}

int icy_send (client_t *client, icy_cli_t *c, icy_src_t *s, const char *buf, unsigned len)
{
    static char zero = 0;
    int ret;
    unsigned n;

    if (c->since >= c->interval)
    {
        const char *m; unsigned ml;
        if (c->cur == NULL && c->cur_pos == 0)
        {
            /* pick this block: the new title, or one 0 byte when nothing changed */
            if (s && s->ready)
            {
                thread_mutex_lock (&s->lock);
                if (s->block && s->version != c->version)
                {
                    c->cur = refbuf_new (s->block->len);
                    memcpy (c->cur->data, s->block->data, s->block->len);
                    c->cur->len = s->block->len;
                    c->version = s->version;
                }
                thread_mutex_unlock (&s->lock);
            }
        }
        if (c->cur) { m = c->cur->data + c->cur_pos; ml = c->cur->len - c->cur_pos; }
        else { m = &zero; ml = 1; }
        ret = client_send_bytes (client, m, ml);
        if (ret <= 0) return ret < 0 ? -1 : 0;
        if ((unsigned)ret < ml)
        {
            if (c->cur == NULL) return 0;       /* cannot happen for 1 byte */
            c->cur_pos += ret;
            client->schedule_ms += 10;
            return 0;
        }
        refbuf_release (c->cur);
        c->cur = NULL; c->cur_pos = 0; c->since = 0;
    }
    n = c->interval - c->since;
    if (n > len) n = len;
    if (n == 0) return 0;
    ret = client_send_bytes (client, buf, n);
    if (ret > 0) c->since += ret;
    return ret;
}

/* format_generic_write_to_client() with blocks inserted (queue data). */
int icy_write_queue (client_t *client, icy_cli_t *c, icy_src_t *s)
{
    refbuf_t *refbuf = client->refbuf;
    int ret;

    if (c->interval == 0 || (refbuf->flags & BUFFER_CONTAINS_HDR))
        return format_generic_write_to_client (client);
    ret = icy_send (client, c, s, refbuf->data + client->pos, refbuf->len - client->pos);
    if (ret > 0)
    {
        client->pos += ret;
        client->counter += ret;
        client->queue_pos += ret;
    }
    return ret;
}
