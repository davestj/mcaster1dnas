/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* rtmp.c
 *
 * RTMP ingest (publish only).
 *
 *   rtmp://host:<rtmp port>/<app>/<mount>?pass=<source password>[&user=<source user>]
 *
 * One thread per publisher: handshake (simple, or the Flash digest handshake when the
 * client asks for it), chunk stream, AMF0 connect / releaseStream / FCPublish /
 * createStream / publish. Audio, video and @setDataFrame messages become FLV tags.
 * The FLV goes on air through the server's own HTTP source path (PUT /<mount>,
 * Content-Type video/x-flv, Basic auth with the user + password from the stream key)
 * on a loopback listener, so mount rules, source auth, limits, stats and listeners
 * all work exactly as for any other source. format_flv.c serves it to listeners.
 *
 * YAML:
 *   rtmp:
 *     port: 1935              # 0 or missing = off
 *     bind-address: 0.0.0.0
 *     source-port: 9330       # a plain HTTP listen port of this server (default: the first non TLS one)
 *
 * 2026-12-09  Initial version (DJ Pulse: The TV Decks -> Mcaster1DNAS RTMP).
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#ifndef _WIN32

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#ifdef HAVE_OPENSSL
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

#include "cfgfile.h"
#include "global.h"
#include "rtmp.h"

#define CATMODULE "rtmp"
#include "logging.h"

#define RTMP_HS_SIZE        1536
#define RTMP_MAX_CONNS      16
#define RTMP_MAX_MSG        (8 * 1024 * 1024)
#define RTMP_MAX_CHUNK      (16 * 1024 * 1024)
#define RTMP_OUT_CHUNK      4096
#define RTMP_IDLE_SECS      30
#define RTMP_CSTREAMS       32

static int  rtmp_fd = -1;
static volatile int rtmp_running = 0;
static pthread_t rtmp_accept_thread;
static int  rtmp_thread_started = 0;
static pthread_mutex_t rtmp_lock = PTHREAD_MUTEX_INITIALIZER;
static int  rtmp_conns = 0;
static char rtmp_src_host[64] = "127.0.0.1";
static int  rtmp_src_port = 0;

typedef struct
{
    uint32_t csid;
    uint32_t ts, delta, len, type, sid;
    int ext;
    unsigned char *buf;
    uint32_t got, cap;
} rtmp_cstream;

typedef struct
{
    int fd;
    int src;                    /* loopback HTTP source connection, -1 = not publishing */
    char peer[64];
    char app[128];
    char mount[128];
    uint32_t in_chunk, out_chunk;
    uint32_t ack_window;
    uint64_t in_bytes, acked;
    uint64_t sent_bytes;
    rtmp_cstream cs[RTMP_CSTREAMS];
    int ncs;
    unsigned char *wbuf;        /* FLV output buffer */
    size_t wlen, wcap;
} rtmp_conn;


/* ------------------------------------------------------------------ socket I/O */

/* Read exactly n bytes. -1 on close, error, idle timeout or server shutdown. */
static int rd (rtmp_conn *c, void *buf, size_t n)
{
    size_t got = 0;
    time_t idle = time (NULL);
    while (got < n)
    {
        struct pollfd p = { c->fd, POLLIN, 0 };
        int r = poll (&p, 1, 1000);
        if (!rtmp_running)
            return -1;
        if (r == 0)
        {
            if (time (NULL) - idle > RTMP_IDLE_SECS)
                return -1;
            continue;
        }
        if (r < 0)
        {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t k = recv (c->fd, (char *)buf + got, n - got, 0);
        if (k <= 0)
        {
            if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            return -1;
        }
        got += (size_t)k;
        idle = time (NULL);
    }
    c->in_bytes += n;
    return 0;
}

static int wr_fd (int fd, const void *buf, size_t n)
{
    size_t done = 0;
    while (done < n)
    {
        ssize_t k = send (fd, (const char *)buf + done, n - done, MSG_NOSIGNAL);
        if (k < 0)
        {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)k;
    }
    return 0;
}

static uint32_t be24 (const unsigned char *p) { return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2]; }
static uint32_t be32 (const unsigned char *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void put24 (unsigned char *p, uint32_t v) { p[0] = (v >> 16) & 0xff; p[1] = (v >> 8) & 0xff; p[2] = v & 0xff; }
static void put32 (unsigned char *p, uint32_t v) { p[0] = (v >> 24) & 0xff; p[1] = (v >> 16) & 0xff; p[2] = (v >> 8) & 0xff; p[3] = v & 0xff; }


/* ------------------------------------------------------------------ handshake */

#ifdef HAVE_OPENSSL
static const unsigned char rtmp_fms_key[68] = {
    'G','e','n','u','i','n','e',' ','A','d','o','b','e',' ','F','l','a','s','h',' ',
    'M','e','d','i','a',' ','S','e','r','v','e','r',' ','0','0','1',
    0xF0,0xEE,0xC2,0x4A,0x80,0x68,0xBE,0xE8,0x2E,0x00,0xD0,0xD1,0x02,0x9E,0x7E,0x57,
    0x6E,0xEC,0x5D,0x2D,0x29,0x80,0x6F,0xAB,0x93,0xB8,0xE6,0x36,0xCF,0xEB,0x31,0xAE };
static const unsigned char rtmp_fp_key[30] = {
    'G','e','n','u','i','n','e',' ','A','d','o','b','e',' ','F','l','a','s','h',' ',
    'P','l','a','y','e','r',' ','0','0','1' };

static unsigned digest_pos (const unsigned char *b, unsigned base)
{
    return ((unsigned)b[base] + b[base + 1] + b[base + 2] + b[base + 3]) % 728 + base + 4;
}

/* HMAC-SHA256 over the 1536 byte block without the 32 digest bytes at pos. */
static void digest_calc (const unsigned char *b, unsigned pos, const unsigned char *key, int keylen, unsigned char *out)
{
    unsigned char tmp[RTMP_HS_SIZE - 32];
    unsigned int olen = 32;
    memcpy (tmp, b, pos);
    memcpy (tmp + pos, b + pos + 32, RTMP_HS_SIZE - pos - 32);
    HMAC (EVP_sha256 (), key, keylen, tmp, sizeof (tmp), out, &olen);
}

/* Returns the digest position in C1 (scheme found), or -1. */
static int digest_find (const unsigned char *c1, unsigned *base_out)
{
    static const unsigned bases[2] = { 8, 772 };
    int i;
    for (i = 0; i < 2; i++)
    {
        unsigned pos = digest_pos (c1, bases[i]);
        unsigned char d[32];
        digest_calc (c1, pos, rtmp_fp_key, sizeof (rtmp_fp_key), d);
        if (memcmp (d, c1 + pos, 32) == 0)
        {
            *base_out = bases[i];
            return (int)pos;
        }
    }
    return -1;
}
#endif

static void fill_random (unsigned char *p, size_t n)
{
#ifdef HAVE_OPENSSL
    if (RAND_bytes (p, (int)n) == 1)
        return;
#endif
    for (size_t i = 0; i < n; i++)
        p[i] = (unsigned char)(rand () & 0xff);
}

static int handshake (rtmp_conn *c)
{
    unsigned char c0c1[1 + RTMP_HS_SIZE], s[1 + 2 * RTMP_HS_SIZE], c2[RTMP_HS_SIZE];
    unsigned char *s1 = s + 1, *s2 = s + 1 + RTMP_HS_SIZE, *c1 = c0c1 + 1;

    if (rd (c, c0c1, sizeof (c0c1)) < 0)
        return -1;
    if (c0c1[0] != 3)
    {
        WARN2 ("RTMP from %s: unsupported version %d (RTMPE / RTMPT are not supported)", c->peer, c0c1[0]);
        return -1;
    }
    s[0] = 3;
    fill_random (s1, RTMP_HS_SIZE);
    put32 (s1, (uint32_t)time (NULL));
#ifdef HAVE_OPENSSL
    if (c1[4] | c1[5] | c1[6] | c1[7])
    {
        unsigned base = 0;
        int cpos = digest_find (c1, &base);
        if (cpos >= 0)
        {
            unsigned char key2[32];
            unsigned int olen = 32;
            unsigned spos;
            s1[4] = 4; s1[5] = 5; s1[6] = 0; s1[7] = 1;
            spos = digest_pos (s1, base);
            digest_calc (s1, spos, rtmp_fms_key, 36, s1 + spos);
            fill_random (s2, RTMP_HS_SIZE);
            HMAC (EVP_sha256 (), rtmp_fms_key, sizeof (rtmp_fms_key), c1 + cpos, 32, key2, &olen);
            HMAC (EVP_sha256 (), key2, 32, s2, RTMP_HS_SIZE - 32, s2 + RTMP_HS_SIZE - 32, &olen);
            goto send;
        }
    }
#endif
    memset (s1 + 4, 0, 4);                      /* simple handshake */
    memcpy (s2, c1, RTMP_HS_SIZE);
#ifdef HAVE_OPENSSL
send:
#endif
    if (wr_fd (c->fd, s, sizeof (s)) < 0)
        return -1;
    return rd (c, c2, sizeof (c2));
}


/* ------------------------------------------------------------------ sending messages */

static int send_msg (rtmp_conn *c, uint32_t csid, uint8_t type, uint32_t sid, const unsigned char *data, uint32_t len)
{
    unsigned char hdr[12];
    uint32_t off = 0;

    hdr[0] = (unsigned char)(csid & 0x3f);              /* fmt 0 */
    put24 (hdr + 1, 0);
    put24 (hdr + 4, len);
    hdr[7] = type;
    hdr[8] = sid & 0xff; hdr[9] = (sid >> 8) & 0xff; hdr[10] = (sid >> 16) & 0xff; hdr[11] = (sid >> 24) & 0xff;
    if (wr_fd (c->fd, hdr, 12) < 0)
        return -1;
    while (off < len)
    {
        uint32_t n = len - off > c->out_chunk ? c->out_chunk : len - off;
        if (off > 0)
        {
            unsigned char h3 = (unsigned char)(0xC0 | (csid & 0x3f));
            if (wr_fd (c->fd, &h3, 1) < 0)
                return -1;
        }
        if (wr_fd (c->fd, data + off, n) < 0)
            return -1;
        off += n;
    }
    return 0;
}

static int send_ctl32 (rtmp_conn *c, uint8_t type, uint32_t v, int extra)
{
    unsigned char b[5];
    put32 (b, v);
    b[4] = (unsigned char)extra;
    return send_msg (c, 2, type, 0, b, extra >= 0 ? 5 : 4);
}


/* ------------------------------------------------------------------ AMF0 */

typedef struct { unsigned char b[2048]; uint32_t n; } amf_out;

static void amf_raw (amf_out *o, const void *p, uint32_t n) { if (o->n + n <= sizeof (o->b)) { memcpy (o->b + o->n, p, n); o->n += n; } }
static void amf_str (amf_out *o, const char *s)
{
    size_t l = strlen (s);
    unsigned char h[3] = { 0x02, (unsigned char)(l >> 8), (unsigned char)l };
    amf_raw (o, h, 3); amf_raw (o, s, (uint32_t)l);
}
static void amf_num (amf_out *o, double d)
{
    unsigned char b[9]; uint64_t v; int i;
    memcpy (&v, &d, 8);
    b[0] = 0x00;
    for (i = 0; i < 8; i++) b[1 + i] = (unsigned char)(v >> (56 - 8 * i));
    amf_raw (o, b, 9);
}
static void amf_null (amf_out *o) { unsigned char z = 0x05; amf_raw (o, &z, 1); }
static void amf_obj (amf_out *o) { unsigned char z = 0x03; amf_raw (o, &z, 1); }
static void amf_key (amf_out *o, const char *k)
{
    size_t l = strlen (k);
    unsigned char h[2] = { (unsigned char)(l >> 8), (unsigned char)l };
    amf_raw (o, h, 2); amf_raw (o, k, (uint32_t)l);
}
static void amf_end (amf_out *o) { unsigned char e[3] = { 0, 0, 9 }; amf_raw (o, e, 3); }

/* Skip one AMF0 value. 0 ok, -1 bad. */
static int amf_skip (const unsigned char *b, uint32_t len, uint32_t *pos, int depth)
{
    uint32_t p = *pos, n;
    if (p >= len || depth > 16) return -1;
    switch (b[p++])
    {
        case 0x00: p += 8; break;
        case 0x01: p += 1; break;
        case 0x02: if (p + 2 > len) return -1; p += 2 + ((b[p] << 8) | b[p + 1]); break;
        case 0x0C: if (p + 4 > len) return -1; p += 4 + be32 (b + p); break;
        case 0x05: case 0x06: break;
        case 0x0B: p += 10; break;
        case 0x08: p += 4; /* fall through: ECMA array = object with a count */
        case 0x03:
            while (1)
            {
                if (p + 3 > len) return -1;
                n = (b[p] << 8) | b[p + 1];
                if (n == 0 && b[p + 2] == 0x09) { p += 3; break; }
                p += 2 + n;
                *pos = p;
                if (amf_skip (b, len, pos, depth + 1) < 0) return -1;
                p = *pos;
            }
            break;
        case 0x0A:
            if (p + 4 > len) return -1;
            n = be32 (b + p); p += 4;
            while (n--) { *pos = p; if (amf_skip (b, len, pos, depth + 1) < 0) return -1; p = *pos; }
            break;
        default: return -1;
    }
    if (p > len) return -1;
    *pos = p;
    return 0;
}

/* Read an AMF0 string at pos into out (NUL terminated). */
static int amf_get_str (const unsigned char *b, uint32_t len, uint32_t *pos, char *out, size_t outsz)
{
    uint32_t p = *pos, n;
    if (p + 3 > len || b[p] != 0x02) return -1;
    n = (b[p + 1] << 8) | b[p + 2];
    if (p + 3 + n > len) return -1;
    if (out && outsz)
    {
        size_t k = n < outsz - 1 ? n : outsz - 1;
        memcpy (out, b + p + 3, k);
        out[k] = 0;
    }
    *pos = p + 3 + n;
    return 0;
}

static int amf_get_num (const unsigned char *b, uint32_t len, uint32_t *pos, double *d)
{
    uint64_t v = 0; int i;
    if (*pos + 9 > len || b[*pos] != 0x00) return -1;
    for (i = 0; i < 8; i++) v = (v << 8) | b[*pos + 1 + i];
    memcpy (d, &v, 8);
    *pos += 9;
    return 0;
}

/* Find a string property in the AMF0 object at pos (pos is not moved). */
static int amf_obj_str (const unsigned char *b, uint32_t len, uint32_t pos, const char *key, char *out, size_t outsz)
{
    uint32_t p = pos, n;
    size_t kl = strlen (key);
    if (p >= len || (b[p] != 0x03 && b[p] != 0x08)) return -1;
    p += b[p] == 0x08 ? 5 : 1;
    while (p + 3 <= len)
    {
        n = (b[p] << 8) | b[p + 1];
        if (n == 0 && b[p + 2] == 0x09) return -1;
        int match = n == kl && p + 2 + n <= len && memcmp (b + p + 2, key, kl) == 0;
        p += 2 + n;
        if (match)
            return amf_get_str (b, len, &p, out, outsz);
        if (amf_skip (b, len, &p, 0) < 0) return -1;
    }
    return -1;
}

static int send_result (rtmp_conn *c, double txid, int with_stream_id)
{
    amf_out o; o.n = 0;
    amf_str (&o, "_result"); amf_num (&o, txid); amf_null (&o);
    if (with_stream_id) amf_num (&o, 1.0); else { unsigned char u = 0x06; amf_raw (&o, &u, 1); }
    return send_msg (c, 3, 20, 0, o.b, o.n);
}

static int send_status (rtmp_conn *c, const char *level, const char *code, const char *desc)
{
    amf_out o; o.n = 0;
    amf_str (&o, "onStatus"); amf_num (&o, 0); amf_null (&o);
    amf_obj (&o);
    amf_key (&o, "level"); amf_str (&o, level);
    amf_key (&o, "code"); amf_str (&o, code);
    amf_key (&o, "description"); amf_str (&o, desc);
    amf_end (&o);
    return send_msg (c, 5, 20, 1, o.b, o.n);
}


/* ------------------------------------------------------------------ source side (FLV over HTTP PUT) */

static void url_decode (char *s)
{
    char *o = s;
    while (*s)
    {
        if (*s == '%' && s[1] && s[2])
        {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol (h, NULL, 16);
            s += 3;
        }
        else if (*s == '+') { *o++ = ' '; s++; }
        else *o++ = *s++;
    }
    *o = 0;
}

static void query_get (const char *q, const char *key, char *out, size_t outsz)
{
    size_t kl = strlen (key);
    out[0] = 0;
    while (q && *q)
    {
        const char *amp = strchr (q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen (q);
        if (seg > kl && strncmp (q, key, kl) == 0 && q[kl] == '=')
        {
            size_t vl = seg - kl - 1;
            if (vl >= outsz) vl = outsz - 1;
            memcpy (out, q + kl + 1, vl);
            out[vl] = 0;
            url_decode (out);
            return;
        }
        q = amp ? amp + 1 : NULL;
    }
}

static void base64 (const unsigned char *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i, o = 0;
    for (i = 0; i + 2 < n; i += 3)
    {
        out[o++] = t[in[i] >> 2]; out[o++] = t[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
        out[o++] = t[((in[i + 1] & 15) << 2) | (in[i + 2] >> 6)]; out[o++] = t[in[i + 2] & 63];
    }
    if (i < n)
    {
        out[o++] = t[in[i] >> 2];
        if (i + 1 < n) { out[o++] = t[((in[i] & 3) << 4) | (in[i + 1] >> 4)]; out[o++] = t[(in[i + 1] & 15) << 2]; }
        else { out[o++] = t[(in[i] & 3) << 4]; out[o++] = '='; }
        out[o++] = '=';
    }
    out[o] = 0;
}

/* Log in as a source on /mount through our own HTTP listener. 0 ok, else the HTTP status (or -1). */
static int source_open (rtmp_conn *c, const char *user, const char *pass)
{
    struct sockaddr_in a;
    char cred[512], b64[700], req[1400], resp[1024];
    int fd, status = -1;
    size_t got = 0;

    fd = socket (AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    memset (&a, 0, sizeof (a));
    a.sin_family = AF_INET;
    a.sin_port = htons ((uint16_t)rtmp_src_port);
    inet_pton (AF_INET, rtmp_src_host, &a.sin_addr);
    if (connect (fd, (struct sockaddr *)&a, sizeof (a)) < 0) { close (fd); return -1; }
    snprintf (cred, sizeof (cred), "%s:%s", user, pass);
    base64 ((unsigned char *)cred, strlen (cred), b64);
    memset (cred, 0, sizeof (cred));
    snprintf (req, sizeof (req),
              "PUT /%s HTTP/1.1\r\nHost: %s:%d\r\nAuthorization: Basic %s\r\nUser-Agent: Mcaster1DNAS-RTMP/1.0\r\n"
              "Content-Type: video/x-flv\r\nIce-Name: %s\r\nIce-Public: 0\r\nX-Forwarded-For: %s\r\n\r\n",
              c->mount, rtmp_src_host, rtmp_src_port, b64, c->mount, c->peer);
    memset (b64, 0, sizeof (b64));
    if (wr_fd (fd, req, strlen (req)) < 0) { memset (req, 0, sizeof (req)); close (fd); return -1; }
    memset (req, 0, sizeof (req));
    while (got < sizeof (resp) - 1)
    {
        struct pollfd p = { fd, POLLIN, 0 };
        if (poll (&p, 1, 6000) <= 0) break;
        ssize_t k = recv (fd, resp + got, sizeof (resp) - 1 - got, 0);
        if (k <= 0) break;
        got += (size_t)k;
        resp[got] = 0;
        if (strstr (resp, "\r\n\r\n")) break;
    }
    resp[got] = 0;
    if (sscanf (resp, "HTTP/%*s %d", &status) != 1)
        status = -1;
    if (status != 200) { close (fd); return status; }
    c->src = fd;
    return 0;
}

static int flv_put (rtmp_conn *c, const unsigned char *p, size_t n)
{
    if (c->wlen + n > c->wcap)
    {
        size_t ncap = (c->wlen + n) * 2;
        unsigned char *nb = realloc (c->wbuf, ncap);
        if (nb == NULL) return -1;
        c->wbuf = nb; c->wcap = ncap;
    }
    memcpy (c->wbuf + c->wlen, p, n);
    c->wlen += n;
    return 0;
}

/* One FLV tag to the source connection. */
static int flv_tag (rtmp_conn *c, uint8_t type, uint32_t ts, const unsigned char *data, uint32_t len)
{
    unsigned char h[11], t[4];
    if (c->src < 0) return 0;
    h[0] = type;
    put24 (h + 1, len);
    put24 (h + 4, ts & 0xffffff);
    h[7] = (ts >> 24) & 0xff;
    h[8] = h[9] = h[10] = 0;
    put32 (t, 11 + len);
    c->wlen = 0;
    if (flv_put (c, h, 11) < 0 || flv_put (c, data, len) < 0 || flv_put (c, t, 4) < 0) return -1;
    if (wr_fd (c->src, c->wbuf, c->wlen) < 0)
        return -1;
    c->sent_bytes += c->wlen;
    return 0;
}


/* ------------------------------------------------------------------ messages */

static int on_command (rtmp_conn *c, const unsigned char *b, uint32_t len)
{
    char name[64];
    double txid = 0;
    uint32_t pos = 0;

    if (amf_get_str (b, len, &pos, name, sizeof (name)) < 0)
        return 0;
    amf_get_num (b, len, &pos, &txid);

    if (strcmp (name, "connect") == 0)
    {
        amf_out o; o.n = 0;
        amf_obj_str (b, len, pos, "app", c->app, sizeof (c->app));
        send_ctl32 (c, 5, 2500000, -1);                 /* window ack size */
        send_ctl32 (c, 6, 2500000, 2);                  /* peer bandwidth, dynamic */
        send_ctl32 (c, 1, RTMP_OUT_CHUNK, -1);          /* our chunk size */
        c->out_chunk = RTMP_OUT_CHUNK;
        amf_str (&o, "_result"); amf_num (&o, txid);
        amf_obj (&o); amf_key (&o, "fmsVer"); amf_str (&o, "FMS/3,0,1,123"); amf_key (&o, "capabilities"); amf_num (&o, 31); amf_end (&o);
        amf_obj (&o); amf_key (&o, "level"); amf_str (&o, "status"); amf_key (&o, "code"); amf_str (&o, "NetConnection.Connect.Success");
        amf_key (&o, "description"); amf_str (&o, "Connection succeeded."); amf_key (&o, "objectEncoding"); amf_num (&o, 0); amf_end (&o);
        return send_msg (c, 3, 20, 0, o.b, o.n);
    }
    if (strcmp (name, "createStream") == 0)
        return send_result (c, txid, 1);
    if (strcmp (name, "releaseStream") == 0 || strcmp (name, "FCPublish") == 0 || strcmp (name, "getStreamLength") == 0)
        return txid > 0 ? send_result (c, txid, 0) : 0;
    if (strcmp (name, "publish") == 0)
    {
        char full[256], user[128], pass[256], *q;
        size_t i;
        unsigned char flvhdr[13] = { 'F', 'L', 'V', 1, 5, 0, 0, 0, 9, 0, 0, 0, 0 };
        int st;

        if (c->src >= 0)
            return 0;
        if (pos < len && b[pos] == 0x05) pos++;          /* null command object */
        if (amf_get_str (b, len, &pos, full, sizeof (full)) < 0)
        {
            send_status (c, "error", "NetStream.Publish.BadName", "No stream key.");
            return -1;
        }
        q = strchr (full, '?');
        if (q) *q++ = 0;
        query_get (q, "user", user, sizeof (user));
        query_get (q, "pass", pass, sizeof (pass));
        if (user[0] == 0) snprintf (user, sizeof (user), "source");
        for (i = 0; full[i]; i++)
            if (!((full[i] >= 'a' && full[i] <= 'z') || (full[i] >= 'A' && full[i] <= 'Z') || (full[i] >= '0' && full[i] <= '9') || full[i] == '-' || full[i] == '_' || full[i] == '.'))
                break;
        if (full[0] == 0 || full[i] != 0 || i > 100)
        {
            WARN1 ("RTMP from %s: bad stream name", c->peer);
            send_status (c, "error", "NetStream.Publish.BadName", "Stream key is the mount name (letters, numbers, . _ -) then ?pass=");
            memset (pass, 0, sizeof (pass));
            return -1;
        }
        snprintf (c->mount, sizeof (c->mount), "%s", full);
        st = source_open (c, user, pass);
        memset (pass, 0, sizeof (pass));
        if (st != 0)
        {
            char desc[320];
            if (st == 401 || st == 403)
                snprintf (desc, sizeof (desc), "Mcaster1DNAS refused the source login for /%s (%d).", c->mount, st);
            else if (st == 409)
                snprintf (desc, sizeof (desc), "/%s is already in use.", c->mount);
            else
                snprintf (desc, sizeof (desc), "Mcaster1DNAS did not accept /%s (%d).", c->mount, st);
            WARN3 ("RTMP from %s: publish /%s refused (%d)", c->peer, c->mount, st);
            send_status (c, "error", st == 409 ? "NetStream.Publish.BadName" : "NetStream.Publish.Unauthorized", desc);
            return -1;
        }
        if (wr_fd (c->src, flvhdr, sizeof (flvhdr)) < 0)
            return -1;
        INFO3 ("RTMP publish /%s from %s (app %s)", c->mount, c->peer, c->app[0] ? c->app : "-");
        {
            char desc[320];
            snprintf (desc, sizeof (desc), "Publishing /%s.", c->mount);
            return send_status (c, "status", "NetStream.Publish.Start", desc);
        }
    }
    if (strcmp (name, "FCUnpublish") == 0 || strcmp (name, "deleteStream") == 0 || strcmp (name, "closeStream") == 0)
        return c->src >= 0 ? -1 : 0;                     /* end of the show */
    return 0;
}

static int on_message (rtmp_conn *c, rtmp_cstream *s)
{
    const unsigned char *b = s->buf;
    uint32_t len = s->len;

    switch (s->type)
    {
        case 1:                                          /* set chunk size */
            if (len >= 4)
            {
                uint32_t v = be32 (b) & 0x7fffffff;
                if (v < 1 || v > RTMP_MAX_CHUNK) return -1;
                c->in_chunk = v;
            }
            return 0;
        case 5:                                          /* window ack size from the client */
            if (len >= 4) c->ack_window = be32 (b);
            return 0;
        case 17:                                         /* AMF3 command: AMF0 after one byte */
            return len > 1 ? on_command (c, b + 1, len - 1) : 0;
        case 20:
            return on_command (c, b, len);
        case 15:                                         /* AMF3 data */
            b++; len = len ? len - 1 : 0;
            /* fall through */
        case 18:
        {
            uint32_t pos = 0;
            char nm[32];
            if (amf_get_str (b, len, &pos, nm, sizeof (nm)) == 0 && strcmp (nm, "@setDataFrame") == 0)
                return flv_tag (c, 18, 0, b + pos, len - pos);
            return flv_tag (c, 18, s->ts, b, len);
        }
        case 8:
        case 9:
            return flv_tag (c, (uint8_t)s->type, s->ts, b, len);
        default:
            return 0;
    }
}


/* ------------------------------------------------------------------ chunk stream */

static rtmp_cstream *cstream (rtmp_conn *c, uint32_t csid)
{
    int i;
    for (i = 0; i < c->ncs; i++)
        if (c->cs[i].csid == csid) return &c->cs[i];
    if (c->ncs >= RTMP_CSTREAMS) return NULL;
    memset (&c->cs[c->ncs], 0, sizeof (rtmp_cstream));
    c->cs[c->ncs].csid = csid;
    return &c->cs[c->ncs++];
}

static int read_chunks (rtmp_conn *c)
{
    while (rtmp_running)
    {
        unsigned char b0, x[11];
        uint32_t csid, fmt, tsf = 0, n;
        rtmp_cstream *s;

        if (rd (c, &b0, 1) < 0) return -1;
        fmt = b0 >> 6;
        csid = b0 & 0x3f;
        if (csid == 0) { if (rd (c, x, 1) < 0) return -1; csid = 64 + x[0]; }
        else if (csid == 1) { if (rd (c, x, 2) < 0) return -1; csid = 64 + x[0] + 256u * x[1]; }
        s = cstream (c, csid);
        if (s == NULL) return -1;
        if (fmt <= 2)
        {
            if (rd (c, x, fmt == 0 ? 11 : (fmt == 1 ? 7 : 3)) < 0) return -1;
            tsf = be24 (x);
            if (fmt <= 1) { s->len = be24 (x + 3); s->type = x[6]; }
            if (fmt == 0) s->sid = x[7] | (x[8] << 8) | (x[9] << 16) | ((uint32_t)x[10] << 24);
            s->ext = tsf == 0xffffff;
        }
        if (s->ext)
        {
            if (rd (c, x, 4) < 0) return -1;
            if (fmt <= 2) tsf = be32 (x);
        }
        if (s->got == 0)                                 /* a new message starts */
        {
            if (fmt == 0) { s->ts = tsf; s->delta = 0; }
            else if (fmt <= 2) { s->delta = tsf; s->ts += tsf; }
            else s->ts += s->delta;
        }
        if (s->len > RTMP_MAX_MSG) return -1;
        if (s->cap < s->len)
        {
            unsigned char *nb = realloc (s->buf, s->len);
            if (nb == NULL) return -1;
            s->buf = nb; s->cap = s->len;
        }
        n = s->len - s->got;
        if (n > c->in_chunk) n = c->in_chunk;
        if (n && rd (c, s->buf + s->got, n) < 0) return -1;
        s->got += n;
        if (c->ack_window && c->in_bytes - c->acked >= c->ack_window)
        {
            c->acked = c->in_bytes;
            if (send_ctl32 (c, 3, (uint32_t)c->in_bytes, -1) < 0) return -1;
        }
        if (s->got >= s->len)
        {
            s->got = 0;
            if (on_message (c, s) < 0) return -1;
        }
    }
    return -1;
}


/* ------------------------------------------------------------------ threads */

static void *rtmp_conn_thread (void *arg)
{
    rtmp_conn *c = arg;
    int i;

    c->in_chunk = 128;
    c->out_chunk = 128;
    if (handshake (c) == 0)
        read_chunks (c);
    if (c->mount[0] && c->src >= 0)
        INFO3 ("RTMP publish /%s from %s ended (%llu bytes)", c->mount, c->peer, (unsigned long long)c->sent_bytes);
    if (c->src >= 0) close (c->src);
    close (c->fd);
    for (i = 0; i < c->ncs; i++) free (c->cs[i].buf);
    free (c->wbuf);
    free (c);
    pthread_mutex_lock (&rtmp_lock);
    rtmp_conns--;
    pthread_mutex_unlock (&rtmp_lock);
    return NULL;
}

static void *rtmp_accept_loop (void *arg)
{
    (void)arg;
    while (rtmp_running)
    {
        struct pollfd p = { rtmp_fd, POLLIN, 0 };
        struct sockaddr_in a;
        socklen_t al = sizeof (a);
        int fd, one = 1;
        rtmp_conn *c;
        pthread_t t;
        pthread_attr_t at;

        if (poll (&p, 1, 500) <= 0)
            continue;
        fd = accept (rtmp_fd, (struct sockaddr *)&a, &al);
        if (fd < 0)
            continue;
        pthread_mutex_lock (&rtmp_lock);
        if (rtmp_conns >= RTMP_MAX_CONNS)
        {
            pthread_mutex_unlock (&rtmp_lock);
            close (fd);
            WARN0 ("RTMP: too many publishers, connection refused");
            continue;
        }
        rtmp_conns++;
        pthread_mutex_unlock (&rtmp_lock);
        setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof (one));
        c = calloc (1, sizeof (rtmp_conn));
        if (c == NULL) { close (fd); pthread_mutex_lock (&rtmp_lock); rtmp_conns--; pthread_mutex_unlock (&rtmp_lock); continue; }
        c->fd = fd;
        c->src = -1;
        inet_ntop (AF_INET, &a.sin_addr, c->peer, sizeof (c->peer));
        pthread_attr_init (&at);
        pthread_attr_setdetachstate (&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create (&t, &at, rtmp_conn_thread, c) != 0)
        {
            close (fd); free (c);
            pthread_mutex_lock (&rtmp_lock); rtmp_conns--; pthread_mutex_unlock (&rtmp_lock);
        }
        pthread_attr_destroy (&at);
    }
    return NULL;
}

void rtmp_initialize (void)
{
    mc_config_t *config = config_get_config ();
    int port = config->rtmp_port, one = 1;
    char bind_addr[64] = "0.0.0.0";
    listener_t *l;
    struct sockaddr_in a;

    if (config->rtmp_bind)
        snprintf (bind_addr, sizeof (bind_addr), "%s", config->rtmp_bind);
    /* The FLV goes on air through one of our own plain HTTP listeners. Pick an IPv4 one that is not SSL only and not
     * a SHOUTcast compat port; connect to 127.0.0.1 when it listens on all addresses. With source-port set, use
     * that port (and its bind address when it is a specific IPv4 one). */
    rtmp_src_port = 0;
    for (l = config->listen_sock; l; l = l->next)
    {
        struct in_addr tmp;
        const char *ba = l->bind_address;
        int any = (ba == NULL || ba[0] == 0 || strcmp (ba, "0.0.0.0") == 0);
        if (l->ssl == 1 || l->shoutcast_compat)
            continue;
        if (!any && inet_pton (AF_INET, ba, &tmp) != 1)
            continue;                               /* IPv6 or a host name: not usable here */
        if (config->rtmp_source_port > 0 && l->port != config->rtmp_source_port)
            continue;
        rtmp_src_port = l->port;
        snprintf (rtmp_src_host, sizeof (rtmp_src_host), "%s", any ? "127.0.0.1" : ba);
        if (config->rtmp_source_port > 0 || l->next == NULL)
            break;
        /* keep looking: the list is in reverse order of the config file, prefer the first one written */
    }
    config_release_config ();

    if (port <= 0)
        return;
    if (rtmp_src_port <= 0)
    {
        if (port > 0)
            ERROR0 ("RTMP ingest needs a plain (non SSL, non SHOUTcast compat) IPv4 HTTP listen-socket, or rtmp source-port must name one: RTMP is off");
        return;
    }
    rtmp_fd = socket (AF_INET, SOCK_STREAM, 0);
    if (rtmp_fd < 0)
        return;
    setsockopt (rtmp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof (one));
    memset (&a, 0, sizeof (a));
    a.sin_family = AF_INET;
    a.sin_port = htons ((uint16_t)port);
    if (inet_pton (AF_INET, bind_addr, &a.sin_addr) != 1 || bind (rtmp_fd, (struct sockaddr *)&a, sizeof (a)) < 0 || listen (rtmp_fd, 16) < 0)
    {
        ERROR3 ("RTMP ingest cannot listen on %s:%d (%s)", bind_addr, port, strerror (errno));
        close (rtmp_fd);
        rtmp_fd = -1;
        return;
    }
    rtmp_running = 1;
    {
        /* Block every signal in the RTMP threads (publisher threads inherit this mask), like
         * thread.c does: SIGTERM/SIGHUP must reach the server's own signal thread (signalfd). */
        sigset_t all, old;
        int rc;
        sigfillset (&all);
        pthread_sigmask (SIG_SETMASK, &all, &old);
        rc = pthread_create (&rtmp_accept_thread, NULL, rtmp_accept_loop, NULL);
        pthread_sigmask (SIG_SETMASK, &old, NULL);
        if (rc == 0)
            goto started;
    }
    {
        rtmp_running = 0;
        close (rtmp_fd);
        rtmp_fd = -1;
        return;
    }
started:
    rtmp_thread_started = 1;
    INFO4 ("RTMP ingest listening on %s:%d (sources go through %s:%d)", bind_addr, port, rtmp_src_host, rtmp_src_port);
}

void rtmp_shutdown (void)
{
    int i;
    if (!rtmp_thread_started)
        return;
    rtmp_running = 0;
    pthread_join (rtmp_accept_thread, NULL);
    rtmp_thread_started = 0;
    if (rtmp_fd >= 0) close (rtmp_fd);
    rtmp_fd = -1;
    for (i = 0; i < 30; i++)                             /* publisher threads see rtmp_running = 0 within a second */
    {
        int left;
        pthread_mutex_lock (&rtmp_lock);
        left = rtmp_conns;
        pthread_mutex_unlock (&rtmp_lock);
        if (left == 0) break;
        usleep (100000);
    }
}

#else   /* _WIN32: RTMP ingest is Linux only for now */

void rtmp_initialize (void) { }
void rtmp_shutdown (void) { }

#endif
