/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* icy_inject.h: ICY ("Shoutcast") title metadata for video mounts (FLV / WebM), 2026-12-10.
 *
 * A listener that asks with "Icy-MetaData: 1" (VLC, foobar2000, most players) gets
 * "icy-metaint: 16000" and a StreamTitle block every 16000 bytes, like an MP3 mount. Players
 * strip the blocks before the demuxer, so the FLV / WebM data is untouched; listeners that do not
 * ask (browsers) get the plain stream. The title comes from /admin/metadata (set_tag). */

#ifndef __ICY_INJECT_H__
#define __ICY_INJECT_H__

#include "thread/thread.h"
#include "refbuf.h"

struct _format_plugin_tag;
struct _client_tag;
struct _ice_http_t;

#define ICY_INJECT_INTERVAL 16000

typedef struct
{
    mutex_t lock;
    int ready;
    refbuf_t *block;            /* "\x0N" + StreamTitle='...'; padded to 16 */
    unsigned version;
    char artist[256], title[512], url[512];
} icy_src_t;

typedef struct
{
    unsigned interval;          /* 0 = listener did not ask */
    unsigned since;             /* stream bytes since the last block */
    refbuf_t *cur;              /* block being sent */
    unsigned cur_pos;
    unsigned version;           /* last block version this listener got */
} icy_cli_t;

void icy_src_init (icy_src_t *s);
void icy_src_free (icy_src_t *s);
void icy_src_set_tag (icy_src_t *s, const char *tag, const char *value);

/* Call before format_client_headers(); forces HTTP/1.0 like the MP3 reader (no chunking). */
void icy_cli_prepare (struct _client_tag *client);
/* Call after format_client_headers(): adds icy-metaint when the listener asked. */
void icy_cli_setup (struct _client_tag *client, struct _ice_http_t *http, icy_cli_t *c);
void icy_cli_free (icy_cli_t *c);

/* Send up to len stream bytes with blocks inserted. Returns stream bytes sent (>= 0), or -1. */
int icy_send (struct _client_tag *client, icy_cli_t *c, icy_src_t *s, const char *buf, unsigned len);
/* format_generic_write_to_client() with blocks inserted. */
int icy_write_queue (struct _client_tag *client, icy_cli_t *c, icy_src_t *s);

#endif
