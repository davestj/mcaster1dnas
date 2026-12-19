/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* media_info.h: per mount protocol + video / audio details in the stats (2026-12-10). */

#ifndef __MEDIA_INFO_H__
#define __MEDIA_INFO_H__

#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "source.h"

/* Measured bitrates of a video mount (2026-12-10): bytes per kind, turned into
 * video_kbps / audio_kbps / audio_bitrate / bitrate / ice-bitrate every 5 s. */
typedef struct
{
    uint64_t vbytes, abytes, obytes;    /* video, audio, other since the last tick */
    time_t   t0;
    int      have_ice_bitrate;          /* the source sent its own ice-bitrate: leave it */
    /* WebM block scanner */
    int      vtrack, atrack;
    int      mode;                      /* 0 element header, 1 skip */
    uint64_t left;
    unsigned char hb[16];
    int      hlen;
} media_rate_t;

void media_info_rate_init (source_t *source, media_rate_t *r);
void media_info_rate_add (source_t *source, media_rate_t *r, int kind, size_t n);
void media_info_webm_scan (source_t *source, media_rate_t *r, const unsigned char *p, size_t n);
void media_info_source_protocol (source_t *source);
void media_info_webm_header (source_t *source, const unsigned char *h, size_t n, media_rate_t *r);
void media_info_flv_start (source_t *source);
void media_info_flv_tag (source_t *source, int type, const unsigned char *data, size_t len, int *seen);
void media_info_flv_meta (source_t *source, const unsigned char *data, size_t len);

#endif
