/* Mcaster1
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * Copyright 2010-2022, Karl Heyes <karl@kheyes.plus.com>,
 * Copyright 2000-2004, Jack Moffitt <jack@xiph.org>,
 *                      Michael Smith <msmith@xiph.org>,
 *                      oddsock <oddsock@xiph.org>,
 *                      Karl Heyes <karl@xiph.org>
 *                      and others (see AUTHORS for details).
 */

/* -*- c-basic-offset: 4; indent-tabs-mode: nil; -*- */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef HAVE_STRINGS_H
#include <strings.h>
#endif

#include "thread/thread.h"

#include "curl_ice.h"
#include "connection.h"
#include "refbuf.h"
#include "client.h"
#include "logging.h"
#include "format.h"
#include "source.h"
#include "cfgfile.h"
#include "stats.h"
#include "global.h"

#include <stdarg.h>

#define CATMODULE "yp"

struct yp_server
{
    char        *url;
    char        *server_id;
    unsigned    url_timeout;
    unsigned    touch_interval;
    int         remove;

    char        *logfile;
    int         logid;
    time_t      next_health_check;
    int         health_check_status;  // 1=alive, 0=down, -1=not checked

    /* 2026-12-18 (Dave): verbose YP log without spam. Routine touches, health checks that
     * stay OK and local ICY2 updates are counted, then written once an hour as a summary. */
    time_t      next_summary;
    unsigned    st_touch_ok, st_touch_fail, st_touch_quiet, st_add_ok, st_add_fail,
                st_remove, st_icy2, st_health_ok, st_health_fail;

    CURL *curl;
    struct ypdata_tag *mounts, *pending_mounts;
    struct yp_server *next;
    char curl_error[CURL_ERROR_SIZE];
};


typedef struct ypdata_tag
{
    int remove;
    int release;
    int cmd_ok;

    char *sid;
    char *mount;
    char *listen_url;
    char *cluster_password;
    char *current_song;

    struct yp_server *server;
    time_t      next_update;
    unsigned    touch_interval;
    char        *error_msg;
    int         (*process)(struct ypdata_tag *yp, char *s, unsigned len);

    /* 2026-12-18: what the YP log last said about this listing (log only on change) */
    char        *song_plain;        /* current song, not URL escaped (for the log) */
    char        *logged_song;
    char        *logged_listeners;
    char        *logged_msg;        /* last YPMessage written (goyp says "Touched" every time) */
    int         waiting_logged;     /* "needs stream details" already written */
    time_t      listed_at;          /* when the add succeeded */
    unsigned    touches;            /* successful touches since the add */
    long        last_http;          /* HTTP status of the last request */
    double      last_secs;          /* time the last request took */

    struct ypdata_tag *next;
} ypdata_t;

#define  YP_CURRENT_SONG        1
#define  YP_CLUSTER_PASSWORD    2


typedef struct _yp_change_t
{
   char *mount;
   void (*callback) (struct _yp_change_t *);
   void *extra;
   struct _yp_change_t *next;
} yp_change_t;


yp_change_t **yp_changes, *yp_changes_head;
int yp_pending_thread;
static rwlock_t yp_lock;
static mutex_t yp_pending_lock;
int yp_initialised;

static volatile struct yp_server *active_yps = NULL, *pending_yps = NULL;
static volatile int yp_update = 0;
static time_t now;
static unsigned serv_max_listeners = 0;
static char *serv_admin = NULL;

static void *yp_update_thread(void *arg);
static void add_yp_info (ypdata_t *yp, void *info, int type);
static int do_yp_remove (ypdata_t *yp, char *s, unsigned len);
static int do_yp_add (ypdata_t *yp, char *s, unsigned len);
static int do_yp_touch (ypdata_t *yp, char *s, unsigned len);
static void yp_destroy_ypdata(ypdata_t *ypdata);
static int  directory_recheck (client_t *client);
static void yp_log (struct yp_server *server, const char *mount, const char *action, const char *message);
static void yp_logf (struct yp_server *server, const char *mount, const char *action, const char *fmt, ...);
static void yp_set_str (char **dst, const char *src);


struct _client_functions directory_client_ops =
{
    directory_recheck,
    NULL
};

static client_t ypclient;


/* curl callback used to parse headers coming back from the YP server */
static size_t response_header (void *ptr, size_t size, size_t nmemb, void *stream)
{
    ypdata_t *yp = stream;
    unsigned bytes = size * nmemb;
    const char *cptr = (const char *)ptr;   /* avoid void* arithmetic (MSVC) */

    // DEBUG2 ("header from YP is \"%.*s\"", bytes, cptr);
    if (strncasecmp (cptr, "YPResponse:", 11) == 0)
    {
        unsigned resp = 0;
        sscanf (cptr+11, "%u", &resp);
        if (resp == 1)
            yp->cmd_ok = resp;
    }

    if (strncasecmp (cptr, "YPMessage:", 10) == 0)
    {
        unsigned len = bytes - 10;
        free (yp->error_msg);
        yp->error_msg = calloc (1, len);
        if (yp->error_msg)
        {
            sscanf (cptr+10, " %[^\r\n]", yp->error_msg);
            INFO2 ("message for %s, %s", yp->mount, yp->error_msg);
        }
    }

    if (yp->process == do_yp_add)
    {
        if (strncasecmp (cptr, "SID:", 4) == 0)
        {
            unsigned len = bytes - 4;
            free (yp->sid);
            yp->sid = calloc (1, len);
            if (yp->sid)
                sscanf (cptr+4, " %[^\r\n]", yp->sid);
        }
    }
    if (strncasecmp (cptr, "TouchFreq:", 10) == 0)
    {
        unsigned secs = 300;
        sscanf (cptr+10, "%u", &secs);
        if (secs < 30)
            secs = 30;
        if (yp->touch_interval != secs)
        {
            INFO2 ("touch interval for %s set to %u", yp->mount, secs);
            yp_logf (yp->server, yp->mount, "touch-interval", "the directory asks for a touch every %us (was %us)", secs, yp->touch_interval);
            yp->touch_interval = secs;
        }
    }
    return (int)bytes;
}


/* capture returned data, but don't do anything with it, shouldn't be any */
static size_t handle_returned_data (void *ptr, size_t size, size_t nmemb, void *stream)
{
    return (int)(size*nmemb);
}


/* search the active and pending YP server lists */
static struct yp_server *find_yp_server (const char *url)
{
    struct yp_server *server;

    server = (struct yp_server *)active_yps;
    while (server)
    {
        if (strcmp (server->url, url) == 0)
            return server;
        server = server->next;
    }
    server = (struct yp_server *)pending_yps;
    while (server)
    {
        if (strcmp (server->url, url) == 0)
            break;
        server = server->next;
    }
    return server;
}


static void destroy_yp_server (struct yp_server *server)
{
    if (server == NULL)
        return;
    DEBUG1 ("Removing YP server entry for %s", server->url);
    if (server->curl)
        curl_easy_cleanup (server->curl);
    if (server->mounts) WARN0 ("active ypdata not freed up");
    if (server->pending_mounts) WARN0 ("pending ypdata not freed up");
    if (server->logid >= 0)
    {
        yp_log (server, NULL, "stopped", "YP logging for this directory stopped (server shutting down or directory removed from the config)");
        log_close (server->logid);
    }
    free (server->url);
    free (server->server_id);
    free (server->logfile);
    free (server);
}


static void yp_schedule (ypdata_t *yp, unsigned offset)
{
    time_t when = time(NULL) + offset;
    yp->next_update = when;
    if ((uint64_t)when < ypclient.counter)
        ypclient.counter = (uint64_t)when;
}


static int directory_recheck (client_t *client)
{
    int ret = -1;

    if (thread_rwlock_tryrlock (&yp_lock) < 0)
    {
        client->schedule_ms = client->worker->time_ms + 300;
        return 0;
    }
    do {
        if (ypclient.connection.error)
            break;
        if (active_yps || yp_update)
        {
            ret = 0;
            if (yp_update || active_yps->mounts)
            {
                if (yp_update || client->counter <= client->worker->current_time.tv_sec)
                {
                    client->counter = (uint64_t)-1;
                    client->worker = NULL;
                    thread_rwlock_unlock (&yp_lock);
                    thread_create ("YP Thread", yp_update_thread, NULL, THREAD_DETACHED);
                    return 1;
                }
            }
        }
        client->schedule_ms = client->worker->time_ms + 1000;
    } while (0);
    thread_rwlock_unlock (&yp_lock);
    return ret;
}


/* Log YP directory operations to dedicated log file if configured */
static void yp_log (struct yp_server *server, const char *mount, const char *action, const char *message)
{
    if (server == NULL || server->logid < 0)
        return;

    char timestamp[128];
    time_t t = time(NULL);
    struct tm *tm_info = localtime(&t);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", tm_info);

    if (mount && message)
        log_write_direct (server->logid, "[%s] %s - %s: %s - %s", timestamp, server->url, action, mount, message);
    else if (mount)
        log_write_direct (server->logid, "[%s] %s - %s: %s", timestamp, server->url, action, mount);
    else if (message)
        log_write_direct (server->logid, "[%s] %s - %s: %s", timestamp, server->url, action, message);
    else
        log_write_direct (server->logid, "[%s] %s - %s", timestamp, server->url, action);
}


/* 2026-12-18: printf style YP log line */
static void yp_logf (struct yp_server *server, const char *mount, const char *action, const char *fmt, ...)
{
    char msg[1024];
    va_list ap;

    if (server == NULL || server->logid < 0)
        return;
    va_start (ap, fmt);
    vsnprintf (msg, sizeof msg, fmt, ap);
    va_end (ap);
    yp_log (server, mount, action, msg);
}

static void yp_set_str (char **dst, const char *src)
{
    free (*dst);
    *dst = src ? strdup (src) : NULL;
}

/* "2h 13m" style age for the log */
static void yp_age (time_t since, char *buf, size_t len)
{
    long secs = since > 0 ? (long)(time (NULL) - since) : 0;
    if (secs >= 3600)
        snprintf (buf, len, "%ldh %02ldm", secs / 3600, (secs % 3600) / 60);
    else
        snprintf (buf, len, "%ldm %02lds", secs / 60, secs % 60);
}


/* Public: ICY2 metadata event. These are LOCAL (they are not sent to the directory), so the
 * frequent admin updates are only counted for the hourly summary; the rare ones (a source
 * connecting, static metadata at start) still get a line in every YP log. */
void yp_log_icy2 (const char *mount, const char *event, int field_count)
{
    struct yp_server *server = (struct yp_server *)active_yps;
    int frequent = (event && strcmp (event, "admin-update") == 0);
    while (server) {
        server->st_icy2++;
        if (!frequent)
            yp_logf (server, mount, "icy2-local", "ICY2 %s: %d field(s) (local metadata, not sent to the directory)", event ? event : "update", field_count);
        server = server->next;
    }
}


static void yp_client_add (mc_config_t *config)
{
    if (config->num_yp_directories == 0 || active_yps || global_state() != MC_RUNNING)
        return;
    INFO0 ("Starting Directory client for YP processing");
    ypclient.ops = &directory_client_ops;
    ypclient.counter = 0;
    ypclient.connection.error = 0;
    ypclient.flags = CLIENT_ACTIVE|CLIENT_SKIP_ACCESSLOG;
    client_add_incoming (&ypclient);
}


/* search for a ypdata entry corresponding to a specific mountpoint */
static ypdata_t *find_yp_mount (ypdata_t *mounts, const char *mount)
{
    ypdata_t *yp = mounts;
    while (yp)
    {
        if (strcmp (yp->mount, mount) == 0)
            break;
        yp = yp->next;
    }
    return yp;
}


void yp_recheck_config (mc_config_t *config)
{
    int i;
    struct yp_server *server;

    DEBUG0("Updating YP configuration");
    thread_rwlock_wlock (&yp_lock);

    server = (struct yp_server *)active_yps;
    while (server)
    {
        server->remove = 1;
        server = server->next;
    }
    serv_max_listeners = config->max_listeners <= 0 ? config->client_limit : config->max_listeners;   /* 2026-12-18: 0 (YAML default) = no global limit -> clients limit */
    free (serv_admin);
    serv_admin = strdup (config->admin ? config->admin : "");

    /* for each yp url in config, check to see if one exists
       if not, then add it. */
    for (i=0 ; i < config->num_yp_directories; i++)
    {
        server = find_yp_server (config->yp_url[i]);
        if (server == NULL)
        {
            server = calloc (1, sizeof (struct yp_server));

            if (server == NULL)
                break;
            server->server_id = strdup ((char *)config->server_id);
            server->url = strdup (config->yp_url[i]);
            server->url_timeout = config->yp_url_timeout[i];
            server->touch_interval = config->yp_touch_interval[i];
            server->logid = -1;
            server->next_health_check = 0;
            server->health_check_status = -1;  // Not checked yet

            /* Open YP log file - use specified file or create default in log directory */
            if (config->yp_logfile[i])
            {
                server->logfile = strdup (config->yp_logfile[i]);
            }
            else if (config->log_dir)
            {
                /* Create default YP log file in log directory */
                char default_log[512];
                snprintf (default_log, sizeof(default_log), "%s/yp-health.log", config->log_dir);
                server->logfile = strdup (default_log);
            }

            if (server->logfile)
            {
                server->logid = log_open (server->logfile);
                if (server->logid < 0)
                    WARN2 ("Could not open YP log file \"%s\" for server \"%s\"", server->logfile, server->url);
                else
                {
                    INFO2 ("YP server \"%s\" logging to \"%s\"", server->url, server->logfile);
                    log_set_trigger (server->logid, 10*1024*1024);   /* rotate to <file>.old at 10 MB */
                    /* Write initial log entry to create file immediately */
                    yp_logf (server, NULL, "init", "YP logging started: request timeout %us, touch every %us (the directory may change it), "
                            "routine touches + ICY2 updates are summed up once an hour, log rotates at 10 MB",
                            server->url_timeout, server->touch_interval < 30 ? 30 : server->touch_interval);
                }
            }
            server->curl = icecurl_easy_init();
            if (server->curl == NULL)
            {
                destroy_yp_server (server);
                break;
            }
            if (server->touch_interval < 30)
                server->touch_interval = 30;
            curl_easy_setopt (server->curl, CURLOPT_USERAGENT, server->server_id);
            curl_easy_setopt (server->curl, CURLOPT_URL, server->url);
            curl_easy_setopt (server->curl, CURLOPT_HEADERFUNCTION, response_header);
            curl_easy_setopt (server->curl, CURLOPT_WRITEFUNCTION, handle_returned_data);
            curl_easy_setopt (server->curl, CURLOPT_WRITEDATA, server->curl);
            curl_easy_setopt (server->curl, CURLOPT_TIMEOUT, server->url_timeout);
            curl_easy_setopt (server->curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt (server->curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt (server->curl, CURLOPT_MAXREDIRS, 3L);
            curl_easy_setopt (server->curl, CURLOPT_ERRORBUFFER, &(server->curl_error[0]));
            server->next = (struct yp_server *)pending_yps;
            pending_yps = server;
            INFO3 ("Adding new YP server \"%s\" (timeout %ds, default interval %ds)",
                    server->url, server->url_timeout, server->touch_interval);
        }
        else
        {
            server->remove = 0;
            yp_log (server, NULL, "config", "configuration reloaded: this directory is still configured (timeout and interval changes need a restart)");
        }
    }
    server = (struct yp_server *)active_yps;
    while (server)
    {
        if (server->remove)
            yp_log (server, NULL, "config", "configuration reloaded: this directory is no longer configured, its listings will be dropped");
        server = server->next;
    }
    yp_update = 1;
    yp_client_add (config);
    thread_rwlock_unlock (&yp_lock);
}


void yp_initialize (mc_config_t *config)
{
    thread_rwlock_create (&yp_lock);
    thread_mutex_create (&yp_pending_lock);
    yp_recheck_config (config);
    yp_changes_head = NULL;
    yp_changes = &yp_changes_head;
    yp_pending_thread = 0;
    yp_initialised = 1;
}



/* handler for curl, checks if successful handling occurred
 * return 0 for ok, -1 for this entry failed, -2 for server fail.
 * On failure case, update and process are modified
 */
#if 0
// shell routine to check for POST requests that would go out
//
static int send_to_yp (const char *cmd, ypdata_t *yp, char *post)
{
    DEBUG2 ("send YP (%s):%s", cmd, post);
    if (strcmp (cmd, "add") == 0)
    {
        char tmp [30];
        snprintf (tmp, sizeof tmp, "%ld", time(NULL));
        yp->sid = strdup (tmp);
        yp->touch_interval = 35;
    }
    yp_schedule (yp, yp->touch_interval);
    return 0;
}
#else
static int send_to_yp (const char *cmd, ypdata_t *yp, char *post)
{
    int curlcode;
    struct yp_server *server = yp->server;

    // DEBUG2 ("send YP (%s):%s", cmd, post);
    yp->cmd_ok = 0;
    yp->last_http = 0;
    yp->last_secs = 0;
    curl_easy_setopt (server->curl, CURLOPT_POSTFIELDS, post);
    curl_easy_setopt (server->curl, CURLOPT_WRITEHEADER, yp);
    curlcode = curl_easy_perform (server->curl);
    curl_easy_getinfo (server->curl, CURLINFO_RESPONSE_CODE, &yp->last_http);
    curl_easy_getinfo (server->curl, CURLINFO_TOTAL_TIME, &yp->last_secs);
    if (curlcode)
    {
        yp->process = do_yp_add;
        yp_schedule (yp, 1200);
        ERROR3 ("connection to %s failed on %s with \"%s\"", server->url, yp->mount, server->curl_error);
        yp_logf (server, yp->mount, cmd, "FAILED - could not reach the directory: %s (curl error %d, after %.2fs). "
                "The session is dropped; a new add is sent in 1200s, other mounts on this directory back off",
                server->curl_error[0] ? server->curl_error : curl_easy_strerror (curlcode), curlcode, yp->last_secs);
        if (strcmp (cmd, "touch") == 0) server->st_touch_fail++;
        else if (strcmp (cmd, "add") == 0) server->st_add_fail++;
        return -2;
    }
    if (yp->cmd_ok == 0)
    {
        if (yp->error_msg == NULL)
            yp->error_msg = strdup ("no response from server");
        if (yp->process == do_yp_add)
        {
            ERROR4 ("YP %s on %s failed for %s: %s", cmd, server->url, yp->mount, yp->error_msg);
            yp_logf (server, yp->mount, cmd, "FAILED - the directory said: \"%s\" (HTTP %ld, %.2fs). Next add in 7200s",
                    yp->error_msg, yp->last_http, yp->last_secs);
            server->st_add_fail++;
            yp_schedule (yp, 7200);
        }
        else if (yp->process == do_yp_touch)
        {
            /* At this point the touch request failed, either because they rejected our session
             * or the server isn't accessible. This means we have to wait before doing another
             * add request. We have a minimum delay but we could allow the directory server to
             * give us a wait time using the TouchFreq header. This time could be given in such
             * cases as a firewall block or incorrect listenurl.
             */
            unsigned wait = yp->touch_interval < 1200 ? 1200 : yp->touch_interval;
            yp_schedule (yp, wait);
            INFO4 ("YP %s on %s failed for %s: %s", cmd, server->url, yp->mount, yp->error_msg);
            yp_logf (server, yp->mount, cmd, "FAILED - the directory said: \"%s\" (HTTP %ld, %.2fs). Session lost after %u touch(es); "
                    "a new add is sent in %us", yp->error_msg, yp->last_http, yp->last_secs, yp->touches, wait);
            server->st_touch_fail++;
        }
        else
        {
            WARN4 ("YP %s on %s failed for %s: %s", cmd, server->url, yp->mount, yp->error_msg);
            yp_logf (server, yp->mount, cmd, "FAILED - the directory said: \"%s\" (HTTP %ld, %.2fs). The listing may stay "
                    "until the directory times it out", yp->error_msg, yp->last_http, yp->last_secs);
        }
        yp->process = do_yp_add;
        free (yp->sid);
        yp->sid = NULL;
        free (yp->error_msg);
        yp->error_msg = NULL;
        return -1;
    }
    DEBUG3 ("YP %s at %s for %s succeeded", cmd, server->url, yp->mount);
    if (yp->error_msg)
    {
        /* a YPMessage that came with a success: keep it for the caller's log line */
        DEBUG2 ("YP message with success for %s: %s", yp->mount, yp->error_msg);
    }
    return 0;
}
#endif


/* routines for building and issues requests to the YP server */
static int do_yp_remove (ypdata_t *yp, char *s, unsigned len)
{
    int ret = 0;

    if (yp->sid)
    {
        ret = snprintf (s, len, "action=remove&sid=%s", yp->sid);
        if (ret >= (signed)len)
            return ret+1;

        char age[32];
        yp_age (yp->listed_at, age, sizeof age);
        INFO1 ("clearing up YP entry for %s", yp->mount);
        yp_logf (yp->server, yp->mount, "remove", "sending remove (was listed for %s, %u touch(es))", age, yp->touches);
        ret = send_to_yp ("remove", yp, s);
        yp->server->st_remove++;
        if (ret == 0)
            yp_logf (yp->server, yp->mount, "remove", "SUCCESS - removed from the directory (HTTP %ld, %.2fs)", yp->last_http, yp->last_secs);
        free (yp->sid);
        yp->sid = NULL;
    }

    yp->remove = 1;
    yp->process = do_yp_add;
    yp_update = 1;

    return ret;
}


/* the incoming rate can vary a fair bit so to get the expected value I add about 10%
 * (to handle lower figures) and then refer to the most significant 3 bits using shift
 * ops.  This should give us a resoanble estimation for YP
 */
static int get_bitrate_from_inrate (const char *inrate, char *buf, int maxlen)
{
    long v = 0, c = 0;
    if (inrate)
    {
        v = atol (inrate);
        v = (long)(v*1.1) + 5;
        for (; v > 7; c++)
            v >>= 1;
        v <<= c;
        v /= 1024;
        snprintf (buf, maxlen, "%ld", v);
    }
    return buf[0] ? 1 : 0;
}


static int yp_normalise_bitrate (stats_handle_t stats, char *buf, int maxlen)
{
    const char *value = stats_retrieve_nocopy (stats, "incoming_bitrate");
    int rc = 0;
    if (value)
        rc = get_bitrate_from_inrate (value, buf, maxlen);
    return rc;
}


static const char *yp_stat (stats_handle_t stats, const char *name)
{
    const char *v = stats_retrieve_nocopy (stats, name);
    return v ? v : "";
}

static int do_yp_add (ypdata_t *yp, char *s, unsigned len)
{
    mc_params_t post;
    mc_params_setup (&post, "=", "&", PARAMS_ESC);
    mc_params_printf (&post, "action", PARAM_AS, "add");
    stats_handle_t stats = stats_handle (yp->mount);
    do
    {
        if (stats == 0) break;
        const char *name = yp_stat (stats, "server_name"),
                   *genre = yp_stat (stats, "genre"),
                   *type = yp_stat (stats, "server_type");
        char bitrate [30];
        if (name[0] && genre[0] && type[0] && yp_normalise_bitrate (stats, bitrate, sizeof bitrate))
        {
            mc_param_t x[] = {
                { .name="admin",        .value = serv_admin },
                { .name="sn",           .value = (char*)name },
                { .name="genre",        .value = (char*)genre },
                { .name="type",         .value = (char*)type },
                { .name="b",            .value = bitrate },
                { .name="cpswd",        .value = yp->cluster_password },
                { .name="desc",         .value = (char*)yp_stat (stats, "server_description") },
                { .name="url",          .value = (char*)yp_stat (stats, "url") },
                { .name="listenurl",    .value = (char*)yp_stat (stats, "listenurl") },
                { .name="stype",        .value = (char*)yp_stat (stats, "subtype") },
                { .name="",             .value = (char*)yp_stat (stats, "audio_info"), .flags = PARAM_AS }
            };
            for (int i=0; i < (sizeof (x)/sizeof (x[0])); i++)
                mc_params_apply (&post, &x[i]);
            refbuf_t *rb = mc_params_complete (&post);
            yp_logf (yp->server, yp->mount, "add", "sending add: name \"%s\", genre \"%s\", type %s%s%s, %s kbps, listen URL %s",
                    name, genre, type, yp_stat (stats, "subtype")[0] ? "/" : "", yp_stat (stats, "subtype"), bitrate,
                    yp_stat (stats, "listenurl")[0] ? yp_stat (stats, "listenurl") : "(none)");
            stats_release (stats);
            int ret = send_to_yp ("add", yp, rb->data);
            refbuf_release (rb);
            if (ret == 0)
            {
                yp->process = do_yp_touch;
                yp->listed_at = time (NULL);
                yp->touches = 0;
                yp->waiting_logged = 0;
                yp_set_str (&yp->logged_song, NULL);
                yp_set_str (&yp->logged_listeners, NULL);
                yp_set_str (&yp->logged_msg, NULL);
                yp->server->st_add_ok++;
                yp_logf (yp->server, yp->mount, "add", "SUCCESS - listed (HTTP %ld, %.2fs), session %.8s%s, touch every %us, first touch in 5s%s%s",
                        yp->last_http, yp->last_secs, yp->sid ? yp->sid : "(none)", (yp->sid && strlen (yp->sid) > 8) ? "..." : "",
                        yp->touch_interval, yp->error_msg ? ", message: " : "", yp->error_msg ? yp->error_msg : "");
                free (yp->error_msg);
                yp->error_msg = NULL;
                yp_schedule (yp, 5); /* force first touch in 5 secs */
            }
            return ret;
        }
        if (yp->waiting_logged == 0)
        {
            char bitrate_chk [30] = "";
            yp_logf (yp->server, yp->mount, "add", "waiting: not sent yet, the stream is missing%s%s%s%s (a source must send stream name, "
                    "genre, type and bitrate). Checking again every 600s; this is only logged once",
                    name[0] ? "" : " stream name", genre[0] ? "" : " genre", type[0] ? "" : " type",
                    yp_normalise_bitrate (stats, bitrate_chk, sizeof bitrate_chk) ? "" : " bitrate");
            yp->waiting_logged = 1;
        }
        stats_release (stats);
        INFO1 ("mount %s requires stats (sn, genre, type, bitrate)", yp->mount);
        yp_schedule (yp, 600);
    } while (0);
    mc_params_clear (&post);
    return -1;
}


static int do_yp_touch (ypdata_t *yp, char *s, unsigned len)
{
    do
    {
        if (yp->sid == NULL) // go back to add, try get another sid.
        {
            yp_log (yp->server, yp->mount, "touch", "no session for this mount, sending a new add in 60s");
            yp->process = do_yp_add;
            yp_schedule (yp, 60);
            return 0;
        }
        int max_listeners = 1;
        mc_params_t post;
        mc_params_setup (&post, "=", "&", PARAMS_ESC);
        mc_params_printf (&post, "action", PARAM_AS, "touch");
        mc_params_printf (&post, "sid",    PARAM_AS, "%s", yp->sid);
        stats_handle_t stats = stats_handle (yp->mount);
        if (stats)
        {
            mc_params_printf (&post, "st", PARAM_AS, "%s", yp->current_song);
            mc_params_printf (&post, "listeners", PARAM_AS, "%s", yp_stat (stats, "listeners"));
            const char *v = stats_retrieve_nocopy (stats, "max_listeners");
            if (v)
                max_listeners = atoi (v);
            /* 2026-12-18: 0 / -1 / "unlimited" all mean "no mount limit": send the server limit */
            if (v == NULL || strcmp (v, "unlimited") == 0 || max_listeners <= 0)
                max_listeners = serv_max_listeners;
            mc_params_printf (&post, "max_listeners", PARAM_AS, "%d", max_listeners);
            mc_params_printf (&post, "stype", 0, "%s", yp_stat (stats, "subtype"));
            refbuf_t *rb = mc_params_complete (&post);
            char listeners [80];
            snprintf (listeners, sizeof listeners, "%s/%d", yp_stat (stats, "listeners")[0] ? yp_stat (stats, "listeners") : "0", max_listeners);
            stats_release (stats);
            int ret = send_to_yp ("touch", yp, rb->data);
            refbuf_release (rb);
            if (ret == 0)
            {
                const char *song = (yp->song_plain && yp->song_plain[0]) ? yp->song_plain : "";
                int song_new = (yp->logged_song == NULL || strcmp (yp->logged_song, song) != 0);
                int lis_new  = (yp->logged_listeners == NULL || strcmp (yp->logged_listeners, listeners) != 0);
                int msg_new  = (yp->error_msg && (yp->logged_msg == NULL || strcmp (yp->logged_msg, yp->error_msg) != 0));
                yp->touches++;
                yp->server->st_touch_ok++;
                /* 2026-12-18: log a touch when something changed (first touch, new song, listener
                 * count) or the directory sent a message; plain repeats only count for the summary */
                if (yp->touches == 1 || song_new || lis_new || msg_new)
                    yp_logf (yp->server, yp->mount, "touch", "OK%s (HTTP %ld, %.2fs) - song \"%s\"%s, listeners %s%s, next touch in %us%s%s",
                            yp->touches == 1 ? " first touch" : "", yp->last_http, yp->last_secs,
                            song[0] ? song : "(none)", (song_new && yp->touches > 1) ? " (new)" : "",
                            listeners, (lis_new && yp->touches > 1) ? " (changed)" : "", yp->touch_interval,
                            yp->error_msg ? ", message: " : "", yp->error_msg ? yp->error_msg : "");
                else
                    yp->server->st_touch_quiet++;
                yp_set_str (&yp->logged_song, song);
                yp_set_str (&yp->logged_listeners, listeners);
                if (yp->error_msg)
                    yp_set_str (&yp->logged_msg, yp->error_msg);
                free (yp->error_msg);
                yp->error_msg = NULL;
                yp_schedule (yp, yp->touch_interval);
            }
            return ret;
        }
        mc_params_clear (&post);
        yp_log (yp->server, yp->mount, "touch", "no stats for this mount (the source has gone?), dropping the session");
        free (yp->sid);
        yp->sid = NULL; // loop to exit out
    } while (1);
}



static int process_ypdata (struct yp_server *server, ypdata_t *yp)
{
    unsigned len = 1024;
    char *s = NULL, *tmp;

    if (now < yp->next_update)
        return 0;

    /* loop just in case the memory area isn't big enough */
    while (1)
    {
        int ret;
        if ((tmp = realloc (s, len)) == NULL)
            return 0;
        s = tmp;

        if (yp->release)
        {
            yp->process = do_yp_remove;
            yp_schedule (yp, 0);
        }

        ret = yp->process (yp, s, len);
        if (ret <= 0)
        {
            free (s);
            return ret;
        }
        len = ret;
    }
    return 0;
}


/* Perform a health check ping to YP server even when no mounts are active */
static void yp_health_check (struct yp_server *server)
{
    if (server == NULL)
        return;

    time_t current_time = time(NULL);

    /* Only check if it's time for the next health check */
    /* Allow first check to run immediately (next_health_check = 0 at init) */
    if (server->next_health_check > 0 && current_time < server->next_health_check)
        return;

    /* Schedule next health check using touch_interval (default 300 seconds = 5 minutes) */
    server->next_health_check = current_time + server->touch_interval;

    /* Perform simple GET request to check if server is responding */
    CURL *check_curl = icecurl_easy_init();
    if (check_curl == NULL)
    {
        yp_log (server, NULL, "health-check", "FAILED - Could not initialize CURL");
        server->health_check_status = 0;
        return;
    }

    char curl_err[CURL_ERROR_SIZE];
    curl_err[0] = '\0';

    curl_easy_setopt (check_curl, CURLOPT_URL, server->url);
    curl_easy_setopt (check_curl, CURLOPT_USERAGENT, server->server_id);
    curl_easy_setopt (check_curl, CURLOPT_WRITEFUNCTION, handle_returned_data);
    curl_easy_setopt (check_curl, CURLOPT_TIMEOUT, server->url_timeout);
    curl_easy_setopt (check_curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt (check_curl, CURLOPT_ERRORBUFFER, curl_err);
    curl_easy_setopt (check_curl, CURLOPT_NOBODY, 1L);  // HEAD request

    int curlcode = curl_easy_perform (check_curl);
    long http_code = 0;
    double secs = 0;
    curl_easy_getinfo (check_curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_getinfo (check_curl, CURLINFO_TOTAL_TIME, &secs);
    curl_easy_cleanup (check_curl);

    if (curlcode == 0)
    {
        /* 2026-12-18: only the first check and a recovery get a line; repeats go in the summary */
        if (server->health_check_status != 1)
            yp_logf (server, NULL, "health-check", "%s - directory reachable (HTTP %ld, %.2fs). Further OK checks are only counted in the hourly summary",
                    server->health_check_status == 0 ? "RECOVERED" : "SUCCESS", http_code, secs);
        server->health_check_status = 1;
        server->st_health_ok++;
        DEBUG1 ("YP server %s is alive", server->url);
    }
    else
    {
        server->health_check_status = 0;
        server->st_health_fail++;
        char msg[512];
        snprintf (msg, sizeof(msg), "FAILED - directory not responding: %s (curl error %d, after %.2fs); checking again in %us",
                curl_err[0] ? curl_err : curl_easy_strerror (curlcode), curlcode, secs, server->touch_interval);
        yp_log (server, NULL, "health-check", msg);
        WARN2 ("YP server %s health check failed: %s", server->url, curl_err);
    }
}


static void yp_process_server (struct yp_server *server)
{
    ypdata_t *yp;
    int error = 0, within_limit = 20;

    now = time(NULL);

    /* Perform health check if logging is enabled - runs even without mounts */
    if (server->logid >= 0)
    {
        yp_health_check (server);
        /* Schedule next YP thread run for health check */
        if ((uint64_t)server->next_health_check < ypclient.counter)
            ypclient.counter = (uint64_t)server->next_health_check;
    }

    /* 2026-12-18: hourly summary of what was only counted */
    if (server->next_summary == 0)
        server->next_summary = now + 3600;
    else if (now >= server->next_summary)
    {
        unsigned listed = 0, adding = 0, total = 0;
        for (ypdata_t *e = server->mounts; e; e = e->next)
        {
            if (e->remove || e->release) continue;
            total++;
            if (e->process == do_yp_touch && e->sid) listed++; else adding++;
        }
        yp_logf (server, NULL, "summary", "last 60 min: %u mount(s) known, %u listed, %u waiting to be added | touches %u OK (%u routine ones not shown), "
                "%u failed | adds %u OK, %u failed | removes %u | health checks %u OK, %u failed | ICY2 metadata updates %u (local, not sent)",
                total, listed, adding, server->st_touch_ok, server->st_touch_quiet, server->st_touch_fail, server->st_add_ok, server->st_add_fail,
                server->st_remove, server->st_health_ok, server->st_health_fail, server->st_icy2);
        server->st_touch_ok = server->st_touch_fail = server->st_touch_quiet = server->st_add_ok = server->st_add_fail = 0;
        server->st_remove = server->st_icy2 = server->st_health_ok = server->st_health_fail = 0;
        server->next_summary = now + 3600;
    }
    if ((uint64_t)server->next_summary < ypclient.counter)
        ypclient.counter = (uint64_t)server->next_summary;

    unsigned skipped = 0;
    /* DEBUG1("processing yp server %s", server->url); */
    yp = server->mounts;
    while (yp)
    {
        /* if one of the streams shows that the server cannot be contacted then mark the
         * other entries for an update later. Assume YP server is stuck and skip it for now
         */
        if (error == -2)
        {
            static unsigned disperse = 0;
            disperse++;
            DEBUG2 ("skiping %s on %s", yp->mount, server->url);
            skipped++;
            yp->process = do_yp_add;
            yp_schedule (yp, 30 + (disperse%60));
        }
        else if (within_limit)
        {
            within_limit--;
            if (now >= yp->next_update)
            {
                error = process_ypdata (server, yp);
                if (error == -2)
                    WARN1 ("error detected, backing off on %s", server->url);
                now = time(NULL);
            }
        }
        if (yp->remove == 0 && (uint64_t)yp->next_update < ypclient.counter)
            ypclient.counter = (uint64_t)yp->next_update;

        yp = yp->next;
    }
    if (skipped)
        yp_logf (server, NULL, "backoff", "the directory could not be reached, so %u other mount(s) on it were not sent now; "
                "each one will try a new add in 30 to 90s", skipped);
}



static ypdata_t *create_yp_entry (const char *mount)
{
    ypdata_t *yp;
    char *s;

    yp = calloc (1, sizeof (ypdata_t));
    do
    {
        unsigned len = 512;
        int ret;
        char *url;
        mount_proxy *mountproxy = NULL;
        mc_config_t *config;
        static int adjust = 0;

        if (yp == NULL)
            break;
        yp->mount = strdup (mount);
        yp->cluster_password = strdup ("");
        yp->current_song = strdup ("");
        yp->process = do_yp_add;

        url = malloc (len);
        if (url == NULL)
            break;
        config = config_get_config();
        ret = snprintf (url, len, "http://%s:%d%s", config->hostname, config->port, mount);
        if (ret >= (signed)len)
        {
            s = realloc (url, ++ret);
            if (s) url = s;
            snprintf (url, ret, "http://%s:%d%s", config->hostname, config->port, mount);
        }

        mountproxy = config_find_mount (config, mount);
        if (mountproxy && mountproxy->cluster_password)
            add_yp_info (yp, mountproxy->cluster_password, YP_CLUSTER_PASSWORD);
        config_release_config();

        yp->listen_url = util_url_escape (url);
        free (url);
        if (yp->listen_url == NULL)
            break;

        adjust++;
        yp_schedule (yp, (adjust%30));
        return yp;
    } while (0);

    yp_destroy_ypdata (yp);
    return NULL;
}


/* Check for changes in the YP servers configured */
static void check_servers (void)
{
    struct yp_server *server = (struct yp_server *)active_yps,
                     **server_p = (struct yp_server **)&active_yps;

    while (server)
    {
        if (server->remove)
        {
            struct yp_server *to_go = server;
            DEBUG1 ("YP server \"%s\"removed", server->url);
            {
                unsigned n = 0;
                for (ypdata_t *e = server->mounts; e; e = e->next) n++;
                yp_logf (server, NULL, "config", "directory removed from the config: %u listing(s) dropped without a remove", n);
            }
            *server_p = server->next;
            server = server->next;
            destroy_yp_server (to_go);
            continue;
        }
        server_p = &server->next;
        server = server->next;
    }
    /* add new server entries */
    while (pending_yps)
    {
        avl_node *node;

        server = (struct yp_server *)pending_yps;
        pending_yps = server->next;

        DEBUG1("Add pending yps %s", server->url);
        server->next = (struct yp_server *)active_yps;
        active_yps = server;

        /* new YP server configured, need to populate with existing sources */
        avl_tree_rlock (global.source_tree);
        node = avl_get_first (global.source_tree);
        while (node)
        {
            ypdata_t *yp;

            source_t *source = node->key;
            thread_rwlock_rlock (&source->lock);
            if (source->yp_public && (yp = create_yp_entry (source->mount)) != NULL)
            {
                DEBUG1 ("Adding existing mount %s", source->mount);
                yp->server = server;
                yp_logf (server, source->mount, "queued", "public stream already on air when this directory was set up; add in about %lds",
                        (long)(yp->next_update - time (NULL)));
                yp->touch_interval = server->touch_interval;
                yp->next = server->mounts;
                server->mounts = yp;
            }
            thread_rwlock_unlock (&source->lock);
            node = avl_get_next (node);
        }
        avl_tree_unlock (global.source_tree);
    }
}


static void add_pending_yp (struct yp_server *server)
{
    ypdata_t *current, *yp;
    unsigned count = 0;

    if (server->pending_mounts == NULL)
        return;
    current = server->mounts;
    server->mounts = server->pending_mounts;
    server->pending_mounts = NULL;
    yp = server->mounts;
    while (1)
    {
        count++;
        if (yp->next == NULL)
            break;
        yp = yp->next;
    }
    ypclient.counter = 0;
    yp->next = current;
    DEBUG2 ("%u YP entries added to %s", count, server->url);
}


static void delete_marked_yp (struct yp_server *server)
{
    ypdata_t *yp = server->mounts, **prev = &server->mounts;

    while (yp)
    {
        if (yp->remove)
        {
            ypdata_t *to_go = yp;
            DEBUG2 ("removed %s from YP server %s", yp->mount, server->url);
            *prev = yp->next;
            yp = yp->next;
            yp_destroy_ypdata (to_go);
            continue;
        }
        prev = &yp->next;
        yp = yp->next;
    }
}


static void *yp_update_thread(void *arg)
{
    struct yp_server *server;

    // DEBUG0("YP thread started");

    /* do the YP communication */
    thread_rwlock_rlock (&yp_lock);

    server = (struct yp_server *)active_yps;
    while (server)
    {
        /* DEBUG1 ("trying %s", server->url); */
        yp_process_server (server);
        server = server->next;
    }
    thread_rwlock_unlock (&yp_lock);

    /* update the local YP structure */
    thread_rwlock_wlock (&yp_lock);
    if (yp_update)
    {
        check_servers ();
        server = (struct yp_server *)active_yps;
        while (server)
        {
            /* DEBUG1 ("Checking yps %s", server->url); */
            add_pending_yp (server);
            delete_marked_yp (server);
            server = server->next;
        }
        yp_update = 0;
    }
    thread_rwlock_unlock (&yp_lock);

    if (global_state() == MC_RUNNING)
        client_add_incoming (&ypclient);
    // DEBUG0("YP thread shutdown");
    return NULL;
}



static void yp_destroy_ypdata(ypdata_t *ypdata)
{
    if (ypdata) {
        if (ypdata->mount) {
            free (ypdata->mount);
        }
        if (ypdata->sid) {
            free(ypdata->sid);
        }
        if (ypdata->cluster_password) {
            free(ypdata->cluster_password);
        }
        if (ypdata->listen_url) {
            free(ypdata->listen_url);
        }
        if (ypdata->current_song) {
            free(ypdata->current_song);
        }
        free (ypdata->error_msg);
        free (ypdata->song_plain);
        free (ypdata->logged_song);
        free (ypdata->logged_listeners);
        free (ypdata->logged_msg);
        free (ypdata);
    }
}

static void add_yp_info (ypdata_t *yp, void *info, int type)
{
    char *escaped;

    if (info == NULL)
        return;

    escaped = util_url_escape(info);
    if (escaped == NULL)
        return;

    switch (type)
    {
        case YP_CURRENT_SONG:
            free (yp->current_song);
            yp->current_song = escaped;
            yp_set_str (&yp->song_plain, (const char *)info);
            break;
        case YP_CLUSTER_PASSWORD:
            free (yp->cluster_password);
            yp->cluster_password = escaped;
            break;
        default:
            free (escaped);
    }
}


/* Add YP entries to active servers */
static void yp_add_callback (yp_change_t *yp_change)
{
    struct yp_server *server;
    const char *mount = yp_change->mount;

    server = (struct yp_server *)active_yps;
    while (server)
    {
        ypdata_t *yp;

        /* on-demand relays may already have a YP entry */
        yp = find_yp_mount (server->mounts, mount);
        if (yp == NULL)
        {
            /* add new ypdata to each servers pending yp */
            yp = create_yp_entry (mount);
            if (yp)
            {
                DEBUG2 ("Adding %s to %s", mount, server->url);
                yp->server = server;
                yp->touch_interval = server->touch_interval;
                yp->next = server->pending_mounts;
                yp->next_update = time(NULL) + 60;
                yp_log (server, mount, "queued", "public stream started: add will be sent in 60s");
                server->pending_mounts = yp;
                yp_update = 1;
            }
        }
        else
        {
            DEBUG1 ("YP entry %s already exists", mount);
            yp_log (server, mount, "queued", "stream started again but it already has an entry here (kept, no new add)");
        }
        server = server->next;
    }
}



/* Mark an existing entry in the YP list as to be marked for deletion */
static void yp_remove_callback (yp_change_t *yp_change)
{
    struct yp_server *server = (struct yp_server *)active_yps;
    const char *mount = yp_change->mount;

    while (server)
    {
        ypdata_t *list = server->mounts;

        while (1)
        {
            ypdata_t *yp = find_yp_mount (list, mount);
            if (yp == NULL)
                break;
            if (yp->release || yp->remove)
            {
                list = yp->next;
                continue;   /* search again these are old entries */
            }
            DEBUG2 ("release %s on YP %s", mount, server->url);
            yp_logf (server, mount, "release", "stream stopped or is no longer public: %s", yp->sid ? "remove will be sent now" : "it was not listed here, entry dropped");
            yp->release = 1;
            yp->next_update = 0;
            yp_update = 1;
        }
        server = server->next;
    }
}


/* This is similar to yp_remove, but we force a touch
 * attempt */
static void yp_touch_callback (yp_change_t *yp_change)
{
    struct yp_server *server = (struct yp_server *)active_yps;
    ypdata_t *search_list = NULL;

    if (server)
        search_list = server->mounts;

    now = time(NULL);
    while (server)
    {
        ypdata_t *yp = find_yp_mount (search_list, yp_change->mount);
        if (yp)
        {
            /* we may of found old entries not purged yet, so skip them */
            if (yp->release != 0 || yp->remove != 0)
            {
                search_list = yp->next;
                continue;
            }
            add_yp_info (yp, yp_change->extra, YP_CURRENT_SONG);
            if (yp->process == do_yp_touch)
            {
                // update rules, prevent updates being too frequent, at least 30 seconds
                if (yp->next_update - now > 30)
                {
                    if (now - 30 < yp->next_update - yp->touch_interval)
                        yp_schedule (yp, 30);
                    else
                        yp_schedule (yp, 0);
                }
            }
        }
        server = server->next;
        if (server)
            search_list = server->mounts;
    }
    free (yp_change->extra);
    yp_change->extra = NULL;
}


static void *yp_pending_update (void *arg)
{
    yp_change_t *list;
    thread_sleep (50000); // wait a little for a few more updaes to queue up
    DEBUG0 ("running through YP changes");
    thread_mutex_lock (&yp_pending_lock);
    while (yp_changes_head)
    {
        int processed = 0;
        // detaching the list allows lock drop, but we recheck it later
        list = yp_changes_head;
        yp_changes_head = NULL;
        yp_changes = &yp_changes_head;
        thread_mutex_unlock (&yp_pending_lock);

        thread_rwlock_wlock (&yp_lock);
        while (list)
        {
            yp_change_t *yp_change = list;
            list = yp_change->next;
            if (ypclient.connection.error == 0)
                (*yp_change->callback) (yp_change);

            free (yp_change->mount);
            free (yp_change);
            processed++;
        }
        thread_rwlock_unlock (&yp_lock);
        DEBUG1 ("Processed %d changes", processed);
        thread_mutex_lock (&yp_pending_lock);
    }
    yp_pending_thread = 0;
    thread_mutex_unlock (&yp_pending_lock);
    return NULL;
}


static void yp_queue_change (yp_change_t *change)
{
    if (global.running != MC_RUNNING)
    {
        free (change->mount);
        free (change);
        return;
    }
    thread_mutex_lock (&yp_pending_lock);
    if (change)
    {
        *yp_changes = change;
        yp_changes = &change->next;
    }
    if (yp_pending_thread == 0)
    {
        yp_pending_thread = 1;
        thread_create ("YP change", yp_pending_update, NULL, THREAD_DETACHED);
    }
    thread_mutex_unlock (&yp_pending_lock);
}


void yp_touch (const char *mount, stats_handle_t stats)
{
    yp_change_t *yp_change = calloc (1, sizeof (*yp_change));
    char *artist, *title, *song = NULL;

    artist = stats_retrieve (stats, "artist");
    title = stats_retrieve (stats, "title");
    if ((artist && artist[0]) || (title && title[0]))
    {
        char *separator = " - ";
        if (artist == NULL) artist = strdup("");
        if (title == NULL) title = strdup("");
        /* 2026-12-18: only join with " - " when BOTH parts are there (many sources send the
         * whole "Artist - Title" in title with an empty artist: was sent as " - Artist - Title") */
        if (artist[0] == '\0' || title[0] == '\0')
            separator = "";
        song = malloc (strlen (artist) + strlen (title) + strlen (separator) +1);
        if (song)
        {
            sprintf (song, "%s%s%s", artist, separator, title);
            stats_set_flags (stats, "yp_currently_playing", song, STATS_COUNTERS);
        }
    }
    free (artist);
    free (title);
    yp_change->mount = strdup (mount);
    yp_change->callback = yp_touch_callback;
    yp_change->extra = song;
    yp_queue_change (yp_change);
}


/* Add YP entries to active servers */
void yp_add (const char *mount)
{
    yp_change_t *yp_change = calloc (1, sizeof (*yp_change));
    yp_change->mount = strdup (mount);
    yp_change->callback = yp_add_callback;
    yp_queue_change (yp_change);
}


/* Mark any existing entry in the YP list to be marked for deletion */
void yp_remove (const char *mount)
{
    yp_change_t *yp_change = calloc (1, sizeof (*yp_change));
    yp_change->mount = strdup (mount);
    yp_change->callback = yp_remove_callback;
    yp_queue_change (yp_change);
}


void yp_shutdown (void)
{
    DEBUG0 ("releasing directory details");
    if (yp_initialised == 0)
        return;
    thread_rwlock_destroy (&yp_lock);
    thread_mutex_destroy (&yp_pending_lock);

    /* free server and ypdata left */
    while (active_yps)
    {
        struct yp_server *server = (struct yp_server *)active_yps;
        active_yps = server->next;
        destroy_yp_server (server);
    }
    free (serv_admin);
    serv_admin = NULL;
    active_yps = NULL;
    yp_initialised = 0;
    INFO0 ("YP cleanup complete");
}


void yp_stop (void)
{
    worker_t *w = ypclient.worker;
    if (w)
    {
        ypclient.connection.error = 1;
        ypclient.schedule_ms = 0;
        worker_wakeup(w);
        DEBUG0 ("YP client is now stopped");
        thread_mutex_lock (&yp_pending_lock);
        if (yp_pending_thread)
        {
            thread_mutex_unlock (&yp_pending_lock);
            thread_sleep (60000);
        }
        else
            thread_mutex_unlock (&yp_pending_lock);
    }
}

