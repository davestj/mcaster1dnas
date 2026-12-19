/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* media_info.c
 *
 * Per mount "what is this stream" statistics (2026-12-10, Dave):
 *
 *   source_protocol   rtmp | https | http | shoutcast | relay   (how the source connected)
 *   source_method     PUT | SOURCE | RTMP | RELAY
 *   container         webm | flv | ogg | mpeg | aac | ...
 *   video_codec       H.264 | HEVC | VP8 | VP9 | AV1 | Theora ...
 *   video_width / video_height / video_fps / video_kbps
 *   audio_codec       AAC | MP3 | Opus | Vorbis ...
 *   audio_samplerate / audio_channels / audio_kbps
 *   encoder           (FLV onMetaData "encoder", WebM "WritingApp")
 *
 * They show in /status-json.xsl, /admin/stats (XML), /admin/mcaster1stats and on the status
 * and admin pages, like every other per mount value. Fields a stream does not carry are left out.
 *
 * The WebM part walks the EBML header (Segment > Info / Tracks > TrackEntry > Video / Audio).
 * The FLV part reads the onMetaData script tag (AMF0) and the codec ids of the first tags.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "source.h"
#include "client.h"
#include "stats.h"
#include "media_info.h"

#define CATMODULE "media-info"
#include "logging.h"

static int ebml_vint (const unsigned char *p, size_t n, uint64_t *v, int keep_marker, int *unknown);


/* ------------------------------------------------------------------ measured bitrates */

void media_info_rate_init (source_t *source, media_rate_t *r)
{
    const char *ib = NULL;
    memset (r, 0, sizeof (*r));
    r->t0 = time (NULL);
    if (source && source->client && source->client->parser)
        ib = httpp_getvar (source->client->parser, "ice-bitrate");
    r->have_ice_bitrate = (ib && atoi (ib) > 0);
}

/* kind: 1 video, 2 audio, 0 other. Every 5 s the rates go to the stats. */
void media_info_rate_add (source_t *source, media_rate_t *r, int kind, size_t n)
{
    time_t now;
    long secs;
    if (source == NULL || r == NULL) return;
    if (kind == 1) r->vbytes += n; else if (kind == 2) r->abytes += n; else r->obytes += n;
    now = time (NULL);
    if (r->t0 == 0) { r->t0 = now; return; }
    secs = (long)(now - r->t0);
    if (secs < 5 || source->stats == 0) return;
    {
        long vk = (long)(r->vbytes * 8 / 1000 / secs), ak = (long)(r->abytes * 8 / 1000 / secs);
        long tk = (long)((r->vbytes + r->abytes + r->obytes) * 8 / 1000 / secs);
        stats_lock (source->stats, source->mount);
        if (r->vbytes) stats_set_args (source->stats, "video_kbps", "%ld", vk);
        if (r->abytes)
        {
            stats_set_args (source->stats, "audio_kbps", "%ld", ak);
            stats_set_args (source->stats, "audio_bitrate", "%ld", (long)(r->abytes * 8 / secs));   /* bits/s, like Vorbis/FLAC */
        }
        if (tk > 0)
        {
            stats_set_args (source->stats, "bitrate", "%ld", tk);
            if (!r->have_ice_bitrate)
                stats_set_args (source->stats, "ice-bitrate", "%ld", tk);
        }
        stats_release (source->stats);
    }
    r->vbytes = r->abytes = r->obytes = 0;
    r->t0 = now;
}

/* WebM cluster data (everything after the header, in order): SimpleBlock / Block bytes are
 * counted to their track's kind. Elements may be split across calls. */
void media_info_webm_scan (source_t *source, media_rate_t *r, const unsigned char *p, size_t n)
{
    size_t off = 0;
    if (r == NULL) return;
    while (off < n)
    {
        if (r->mode == 1)
        {
            size_t k = (r->left < (uint64_t)(n - off)) ? (size_t)r->left : n - off;
            r->left -= k; off += k;
            if (r->left == 0) r->mode = 0;
            continue;
        }
        /* collect an element header (id + size): up to 12 bytes */
        while (r->hlen < (int)sizeof (r->hb) && off < n)
        {
            uint64_t id, size;
            int a, b, unk = 0;
            r->hb[r->hlen++] = p[off++];
            a = ebml_vint (r->hb, (size_t)r->hlen, &id, 1, NULL);
            if (a == 0) continue;
            b = ebml_vint (r->hb + a, (size_t)(r->hlen - a), &size, 0, &unk);
            if (b == 0) { if (r->hlen - a >= 8) { r->hlen = 0; } continue; }
            /* complete header */
            r->hlen = 0;
            if (id == 0x1F43B675 || id == 0xA0 || id == 0x18538067)     /* Cluster, BlockGroup, Segment: go inside */
            {
                media_info_rate_add (source, r, 0, (size_t)(a + b));
                break;
            }
            if (unk) { break; }                                         /* unknown size leaf: resync on next id */
            if (id == 0xA3 || id == 0xA1)                               /* SimpleBlock / Block */
            {
                int kind = 0;
                if (off < n)
                {
                    int tn = (p[off] & 0x80) ? (p[off] & 0x7f) : -1;
                    kind = (tn == r->vtrack && tn > 0) ? 1 : (tn == r->atrack && tn > 0) ? 2 : 0;
                }
                media_info_rate_add (source, r, kind, (size_t)(a + b + size));
            }
            else
                media_info_rate_add (source, r, 0, (size_t)(a + b + size));
            r->left = size; r->mode = r->left ? 1 : 0;
            break;
        }
        if (r->hlen >= (int)sizeof (r->hb)) r->hlen = 0;                /* garbage: start again */
    }
}


/* ------------------------------------------------------------------ protocol */

void media_info_source_protocol (source_t *source)
{
    client_t *client = source->client;
    const char *proto = "http", *method = "PUT", *ua = NULL;

    if (client == NULL || source->stats == 0)
        return;
    if (client->parser)
        ua = httpp_getvar (client->parser, "user-agent");
    if (ua && strncmp (ua, "Mcaster1DNAS-RTMP/", 18) == 0)
    {
        proto = "rtmp"; method = "RTMP";        /* rtmp.c logs in on loopback for the publisher */
    }
    else if (source->flags & SOURCE_SHOUTCAST_COMPAT)
    {
        proto = "shoutcast"; method = "SOURCE";
    }
    else if (client->parser == NULL || client->parser->req_type == httpp_req_none || client->parser->req_type == httpp_req_get)
    {
        proto = "relay"; method = "RELAY";
    }
    else
    {
        if (client->connection.ssl)
            proto = "https";
        method = client->parser->req_type == httpp_req_source ? "SOURCE" : "PUT";
    }
    stats_set (source->stats, "source_protocol", proto);
    stats_set (source->stats, "source_method", method);
}


/* ------------------------------------------------------------------ helpers */

static void set_int (source_t *s, const char *k, long v)
{
    if (v > 0) stats_set_args (s->stats, k, "%ld", v);
}

static void set_fps (source_t *s, double fps)
{
    if (fps > 0.5 && fps < 1000.0)
    {
        if (fps - (long)fps < 0.01)
            stats_set_args (s->stats, "video_fps", "%ld", (long)fps);
        else
            stats_set_args (s->stats, "video_fps", "%.2f", fps);
    }
}

static void clear_media (source_t *s)
{
    static const char *keys[] = { "video_codec", "video_width", "video_height", "video_fps", "video_kbps",
        "audio_codec", "audio_samplerate", "audio_channels", "audio_kbps", "encoder", NULL };
    int i;
    for (i = 0; keys[i]; i++)
        stats_set (s->stats, keys[i], NULL);
}


/* A title carried inside the stream itself (FLV onMetaData title/artist, WebM Segment Title):
 * same stats as /admin/metadata, so title streaming works without a separate call.
 * Caller holds the stats lock. A later /admin/metadata update wins as usual. */
static void set_title (source_t *s, const char *artist, const char *title)
{
    char song[600];
    if (title == NULL || title[0] == 0) return;
    stats_set (s->stats, "title", title);
    if (artist && artist[0])
    {
        stats_set (s->stats, "artist", artist);
        snprintf (song, sizeof (song), "%s - %s", artist, title);
        stats_set (s->stats, "yp_currently_playing", song);
    }
    else
        stats_set (s->stats, "yp_currently_playing", title);
}


/* ------------------------------------------------------------------ WebM / Matroska (EBML) */

/* Read an EBML variable size integer. keep_marker = 1 for element ids. Returns bytes used, 0 on error. */
static int ebml_vint (const unsigned char *p, size_t n, uint64_t *v, int keep_marker, int *unknown)
{
    int len = 1, i;
    unsigned char mask = 0x80;
    uint64_t val;

    if (n == 0) return 0;
    while (len <= 8 && !(p[0] & mask)) { mask >>= 1; len++; }
    if (len > 8 || (size_t)len > n) return 0;
    val = keep_marker ? p[0] : (p[0] & (mask - 1));
    for (i = 1; i < len; i++) val = (val << 8) | p[i];
    if (unknown)
    {
        uint64_t all = ((uint64_t)1 << (7 * len)) - 1;
        *unknown = !keep_marker && val == all;
    }
    *v = val;
    return len;
}

static uint64_t be_uint (const unsigned char *p, uint64_t n)
{
    uint64_t v = 0;
    while (n--) v = (v << 8) | *p++;
    return v;
}

static double be_float (const unsigned char *p, uint64_t n)
{
    if (n == 4) { union { uint32_t u; float f; } x; x.u = (uint32_t)be_uint (p, 4); return x.f; }
    if (n == 8) { union { uint64_t u; double d; } x; x.u = be_uint (p, 8); return x.d; }
    return 0.0;
}

typedef struct
{
    int type;               /* 1 video, 2 audio */
    int num;                /* TrackNumber */
    char codec[32];
    long w, h, ch;
    double rate, fps;
} mkv_track;

static const char *mkv_codec_name (const char *id)
{
    static const struct { const char *id, *name; } map[] = {
        { "V_VP8", "VP8" }, { "V_VP9", "VP9" }, { "V_AV1", "AV1" }, { "V_MPEG4/ISO/AVC", "H.264" },
        { "V_MPEGH/ISO/HEVC", "HEVC" }, { "V_THEORA", "Theora" }, { "A_OPUS", "Opus" }, { "A_VORBIS", "Vorbis" },
        { "A_AAC", "AAC" }, { "A_MPEG/L3", "MP3" }, { "A_FLAC", "FLAC" }, { "A_PCM/INT/LIT", "PCM" }, { NULL, NULL } };
    int i;
    for (i = 0; map[i].id; i++)
        if (strncmp (id, map[i].id, strlen (map[i].id)) == 0) return map[i].name;
    return id;
}

/* Walk elements in [p, p+n). Masters we care about are entered; everything else skipped. */
static __thread char mkv_title[256];     /* per thread: sources run on several workers */
static void mkv_walk (const unsigned char *p, size_t n, int depth, mkv_track *tr, int *ntr, char *app, size_t appsz)
{
    size_t off = 0;
    mkv_track *cur = (*ntr > 0) ? &tr[*ntr - 1] : NULL;

    while (off < n && depth < 8)
    {
        uint64_t id, size;
        int a, b, unk = 0;
        a = ebml_vint (p + off, n - off, &id, 1, NULL);
        if (a == 0) return;
        b = ebml_vint (p + off + a, n - off - a, &size, 0, &unk);
        if (b == 0) return;
        off += a + b;
        if (unk || size > n - off) size = n - off;          /* live streams: unknown / cut short */

        switch (id)
        {
            case 0x18538067:            /* Segment */
            case 0x1654AE6B:            /* Tracks */
            case 0x1549A966:            /* Info */
            case 0xE0:                  /* Video */
            case 0xE1:                  /* Audio */
                mkv_walk (p + off, (size_t)size, depth + 1, tr, ntr, app, appsz);
                break;
            case 0xAE:                  /* TrackEntry */
                if (*ntr < 8)
                {
                    memset (&tr[*ntr], 0, sizeof (mkv_track));
                    (*ntr)++;
                    mkv_walk (p + off, (size_t)size, depth + 1, tr, ntr, app, appsz);
                }
                break;
            case 0x1F43B675:            /* Cluster: header ends */
                return;
            default:
                if (*ntr > 0) cur = &tr[*ntr - 1];
                if (cur && id == 0x83 && size <= 8) cur->type = (int)be_uint (p + off, size);           /* TrackType */
                else if (cur && id == 0xD7 && size <= 8) cur->num = (int)be_uint (p + off, size);       /* TrackNumber */
                else if (cur && id == 0x86 && size < sizeof (cur->codec))                                 /* CodecID */
                { memcpy (cur->codec, p + off, (size_t)size); cur->codec[size] = 0; }
                else if (cur && id == 0xB0 && size <= 8) cur->w = (long)be_uint (p + off, size);         /* PixelWidth */
                else if (cur && id == 0xBA && size <= 8) cur->h = (long)be_uint (p + off, size);         /* PixelHeight */
                else if (cur && id == 0x9F && size <= 8) cur->ch = (long)be_uint (p + off, size);        /* Channels */
                else if (cur && id == 0xB5) cur->rate = be_float (p + off, size);                        /* SamplingFrequency */
                else if (cur && id == 0x2383E3) cur->fps = be_float (p + off, size);                     /* FrameRate */
                else if (cur && id == 0x23E383 && size <= 8)                                              /* DefaultDuration ns */
                { uint64_t d = be_uint (p + off, size); if (d) cur->fps = 1e9 / (double)d; }
                else if (id == 0x5741 && app && size < appsz)                                             /* WritingApp */
                { memcpy (app, p + off, (size_t)size); app[size] = 0; }
                else if (id == 0x7BA9 && depth >= 1 && size < sizeof (mkv_title))                         /* Info Title */
                { memcpy (mkv_title, p + off, (size_t)size); mkv_title[size] = 0; }
                break;
        }
        off += (size_t)size;
    }
}

void media_info_webm_header (source_t *source, const unsigned char *h, size_t n, media_rate_t *r)
{
    mkv_track tr[8];
    char app[96] = "";
    int ntr = 0, i, got_v = 0, got_a = 0;

    if (source == NULL || source->stats == 0 || h == NULL || n < 8)
        return;
    stats_lock (source->stats, source->mount);
    clear_media (source);
    stats_set (source->stats, "container", "webm");
    mkv_title[0] = 0;
    mkv_walk (h, n, 0, tr, &ntr, app, sizeof (app));
    set_title (source, NULL, mkv_title);
    for (i = 0; i < ntr; i++)
    {
        if (tr[i].type == 1 && !got_v)
        {
            got_v = 1;
            if (tr[i].codec[0]) stats_set (source->stats, "video_codec", mkv_codec_name (tr[i].codec));
            if (r) r->vtrack = tr[i].num;
            set_int (source, "video_width", tr[i].w);
            set_int (source, "video_height", tr[i].h);
            set_fps (source, tr[i].fps);
        }
        else if (tr[i].type == 2 && !got_a)
        {
            got_a = 1;
            if (tr[i].codec[0]) stats_set (source->stats, "audio_codec", mkv_codec_name (tr[i].codec));
            if (r) r->atrack = tr[i].num;
            set_int (source, "audio_samplerate", (long)tr[i].rate);
            set_int (source, "audio_channels", tr[i].ch);
        }
    }
    if (app[0]) stats_set (source->stats, "encoder", app);
    stats_release (source->stats);
    INFO4 ("%s: webm, video %s, audio %s, %d track(s)", source->mount,
           got_v ? "yes" : "no", got_a ? "yes" : "no", ntr);
}


/* ------------------------------------------------------------------ FLV */

static const char *flv_vcodec (int id)
{
    switch (id) { case 2: return "Sorenson H.263"; case 4: return "VP6"; case 5: return "VP6 alpha";
                  case 7: return "H.264"; case 12: return "HEVC"; case 13: return "AV1"; default: return NULL; }
}

static const char *flv_acodec (int id)
{
    switch (id) { case 0: case 3: return "PCM"; case 1: return "ADPCM"; case 2: case 14: return "MP3";
                  case 4: case 5: case 6: return "Nellymoser"; case 10: return "AAC"; case 11: return "Speex";
                  case 13: return "Opus"; default: return NULL; }
}

void media_info_flv_start (source_t *source)
{
    if (source == NULL || source->stats == 0) return;
    stats_lock (source->stats, source->mount);
    clear_media (source);
    stats_set (source->stats, "container", "flv");
    stats_release (source->stats);
}

/* First audio / video tag: codec ids (used when there is no onMetaData). */
void media_info_flv_tag (source_t *source, int type, const unsigned char *data, size_t len, int *seen)
{
    const char *c;
    if (source == NULL || source->stats == 0 || len < 1) return;
    if ((type == 9 && (*seen & 1)) || (type == 8 && (*seen & 2)) || (type != 8 && type != 9)) return;
    stats_lock (source->stats, source->mount);
    if (type == 9 && !(*seen & 1))
    {
        *seen |= 1;
        if ((c = flv_vcodec (data[0] & 0x0f))) stats_set (source->stats, "video_codec", c);
    }
    else if (type == 8 && !(*seen & 2))
    {
        static const long rates[4] = { 5512, 11025, 22050, 44100 };
        *seen |= 2;
        if ((c = flv_acodec (data[0] >> 4))) stats_set (source->stats, "audio_codec", c);
        stats_set_args (source->stats, "audio_codecid", "%d", data[0] >> 4);   /* FLV sound format: 10 AAC, 2 MP3 */
        if ((data[0] >> 4) != 10 && (data[0] >> 4) != 13)       /* AAC / Opus: real rate is in the config */
            set_int (source, "audio_samplerate", rates[(data[0] >> 2) & 3]);
        set_int (source, "audio_channels", (data[0] & 1) ? 2 : 1);
    }
    stats_release (source->stats);
}

/* AMF0 value skip / read. Returns bytes used or 0. */
static size_t amf_skip_val (const unsigned char *p, size_t n, int depth);

static size_t amf_skip_props (const unsigned char *p, size_t n, int depth)
{
    size_t off = 0;
    while (off + 3 <= n)
    {
        size_t kl = ((size_t)p[off] << 8) | p[off + 1], v;
        if (kl == 0 && p[off + 2] == 9) return off + 3;
        off += 2 + kl;
        if (off >= n) return 0;
        v = amf_skip_val (p + off, n - off, depth + 1);
        if (v == 0) return 0;
        off += v;
    }
    return 0;
}

static size_t amf_skip_val (const unsigned char *p, size_t n, int depth)
{
    if (n < 1 || depth > 8) return 0;
    switch (p[0])
    {
        case 0: return n >= 9 ? 9 : 0;
        case 1: return n >= 2 ? 2 : 0;
        case 2: { size_t l; if (n < 3) return 0; l = ((size_t)p[1] << 8) | p[2]; return n >= 3 + l ? 3 + l : 0; }
        case 3: { size_t r = amf_skip_props (p + 1, n - 1, depth); return r ? r + 1 : 0; }
        case 5: case 6: return 1;
        case 8: { size_t r; if (n < 5) return 0; r = amf_skip_props (p + 5, n - 5, depth); return r ? r + 5 : 0; }
        case 10: { uint32_t c, i; size_t off = 5; if (n < 5) return 0; c = (uint32_t)be_uint (p + 1, 4);
                   for (i = 0; i < c && i < 100000; i++) { size_t v = amf_skip_val (p + off, n - off, depth + 1); if (!v) return 0; off += v; } return off; }
        case 11: return n >= 11 ? 11 : 0;
        case 12: { size_t l; if (n < 5) return 0; l = (size_t)be_uint (p + 1, 4); return n >= 5 + l ? 5 + l : 0; }
        default: return 0;
    }
}

/* data = the script tag body: "onMetaData" string + ECMA array / object. */
void media_info_flv_meta (source_t *source, const unsigned char *data, size_t len)
{
    size_t off, kl;
    double w = 0, h = 0, fps = 0, vr = 0, ar = 0, sr = 0, vc = -1, ac = -1;
    int stereo = -1;
    char enc[96] = "", mtitle[256] = "", martist[256] = "";

    if (source == NULL || source->stats == 0 || len < 16 || data[0] != 2) return;
    kl = ((size_t)data[1] << 8) | data[2];
    if (3 + kl >= len) return;
    off = 3 + kl;                                           /* skip "onMetaData" (or "@setDataFrame") */
    if (data[off] == 2)                                     /* "@setDataFrame", "onMetaData", {...} */
    {
        kl = ((size_t)data[off + 1] << 8) | data[off + 2];
        off += 3 + kl;
        if (off >= len) return;
    }
    if (data[off] == 8) off += 5;
    else if (data[off] == 3) off += 1;
    else return;
    while (off + 3 <= len)
    {
        char key[48];
        size_t v;
        kl = ((size_t)data[off] << 8) | data[off + 1];
        if (kl == 0 && data[off + 2] == 9) break;
        if (off + 2 + kl >= len) break;
        memset (key, 0, sizeof (key));
        memcpy (key, data + off + 2, kl < sizeof (key) - 1 ? kl : sizeof (key) - 1);
        off += 2 + kl;
        if (data[off] == 0 && off + 9 <= len)
        {
            double d = be_float (data + off + 1, 8);
            if (!strcmp (key, "width")) w = d;
            else if (!strcmp (key, "height")) h = d;
            else if (!strcmp (key, "framerate") || !strcmp (key, "fps")) fps = d;
            else if (!strcmp (key, "videodatarate")) vr = d;
            else if (!strcmp (key, "audiodatarate")) ar = d;
            else if (!strcmp (key, "audiosamplerate")) sr = d;
            else if (!strcmp (key, "videocodecid")) vc = d;
            else if (!strcmp (key, "audiocodecid")) ac = d;
            else if (!strcmp (key, "audiochannels")) stereo = d >= 2 ? 1 : 0;
        }
        else if (data[off] == 1 && off + 2 <= len && !strcmp (key, "stereo"))
            stereo = data[off + 1] ? 1 : 0;
        else if (data[off] == 2 && off + 3 <= len && (!strcmp (key, "encoder") || !strcmp (key, "title") || !strcmp (key, "artist")))
        {
            size_t sl = ((size_t)data[off + 1] << 8) | data[off + 2];
            char *dst = !strcmp (key, "encoder") ? enc : (!strcmp (key, "title") ? mtitle : martist);
            size_t dsz = !strcmp (key, "encoder") ? sizeof (enc) : sizeof (mtitle);
            if (off + 3 + sl <= len && sl < dsz) { memcpy (dst, data + off + 3, sl); dst[sl] = 0; }
        }
        v = amf_skip_val (data + off, len - off, 0);
        if (v == 0) break;
        off += v;
    }
    stats_lock (source->stats, source->mount);
    if (vc >= 0 && flv_vcodec ((int)vc)) stats_set (source->stats, "video_codec", flv_vcodec ((int)vc));
    if (ac >= 0 && flv_acodec ((int)ac)) stats_set (source->stats, "audio_codec", flv_acodec ((int)ac));
    set_int (source, "video_width", (long)w);
    set_int (source, "video_height", (long)h);
    set_fps (source, fps);
    set_int (source, "video_kbps", (long)(vr + 0.5));
    set_int (source, "audio_kbps", (long)(ar + 0.5));
    set_int (source, "audio_samplerate", (long)sr);
    if (stereo >= 0) set_int (source, "audio_channels", stereo ? 2 : 1);
    if (enc[0]) stats_set (source->stats, "encoder", enc);
    set_title (source, martist, mtitle);
    stats_release (source->stats);
}
