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

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <libxml/xmlmemory.h>
#include <libxml/parser.h>
#include <libxml/tree.h>

#include "cfgfile.h"
#include "connection.h"
#include "refbuf.h"
#include "client.h"
#include "source.h"
#include "global.h"
#include "event.h"
#include "stats.h"
#include "compat.h"
#include "xslt.h"
#include "fserve.h"
#include "admin.h"
#include "slave.h"

#include "format.h"

#include "logging.h"
#include "auth.h"
#include "songdata_api.h"
#include "yp.h"

#define CATMODULE "admin"


static int command_fallback(client_t *client, source_t *source, int response);
static int command_metadata(client_t *client, source_t *source, int response);
static int command_shoutcast_metadata(client_t *client, source_t *source);
static int command_show_listeners(client_t *client, source_t *source, int response);
static int command_move_clients(client_t *client, source_t *source, int response);
static int command_stats(client_t *client, const char *filename);
static int command_stats_mount (client_t *client, source_t *source, int response);
static int command_kill_client(client_t *client, source_t *source, int response);
static int command_reset_stats (client_t *client, source_t *source, int response);
static int command_manageauth(client_t *client, source_t *source, int response);
static int command_buildm3u(client_t *client, const char *mount);
static int command_show_image (client_t *client, const char* mount);
static int command_kill_source(client_t *client, source_t *source, int response);
static int command_updatemetadata(client_t *client, source_t *source, int response);
static int command_admin_function (client_t *client, int response);
static int command_list_log (client_t *client, int response);
static int command_manage_relay (client_t *client, int response);
static int command_songdata (client_t *client, int response);
#ifdef MY_ALLOC
static int command_alloc(client_t *client);
#endif

static int admin_handle_general_request(client_t *client, const char *command);


struct admin_command
{
    const char *request;
    admin_response_type response;
    union {
        void *x; /* not used but helps on initialisations */
        int (*source)(client_t *client, source_t *source, int response);
        int (*general)(client_t *client, int response);
    } handle;
};



static struct admin_command admin_general[] =
{
    { "managerelays",       RAW,    { command_manage_relay } },
    { "listmounts",         RAW,    { command_list_mounts } },
    { "function",           RAW,    { command_admin_function } },
#ifdef MY_ALLOC
    { "alloc",              RAW,    { command_alloc } },
#endif
    { "streamlist.txt",     TEXT,   { command_list_mounts } },
    { "streams",            TEXT,   { command_list_mounts } },
    { "showlog.txt",        TEXT,   { command_list_log } },
    { "showlog.xsl",        XSLT,   { command_list_log } },
    { "managerelays.xsl",   XSLT,   { command_manage_relay } },
    { "listmounts.xsl",     XSLT,   { command_list_mounts } },
    { "moveclients.xsl",    XSLT,   { command_list_mounts } },
    { "webplayer.xsl",      XSLT,   { command_list_mounts } },
    { "function.xsl",       XSLT,   { command_admin_function } },
    { "response.xsl",       XSLT,   { NULL } },
    { "songdata",           RAW,    { command_songdata } },
    { "songdata.xsl",       XSLT,   { command_songdata } },
    { NULL }
};



static struct admin_command admin_mount[] =
{
    { "fallback",           RAW,    { command_fallback } },
    { "metadata",           RAW,    { command_metadata } },
    { "listclients",        RAW,    { command_show_listeners } },
    { "updatemetadata",     RAW,    { command_updatemetadata } },
    { "killclient",         RAW,    { command_kill_client } },
    { "moveclients",        RAW,    { command_move_clients } },
    { "killsource",         RAW,    { command_kill_source } },
    { "stats",              RAW,    { command_stats_mount } },
    { "manageauth",         RAW,    { command_manageauth } },
    { "admin.cgi",          RAW,    { command_shoutcast_metadata } },
    { "resetstats",         XSLT,   { command_reset_stats } },
    { "metadata.xsl",       XSLT,   { command_metadata } },
    { "listclients.xsl",    XSLT,   { command_show_listeners } },
    { "updatemetadata.xsl", XSLT,   { command_updatemetadata } },
    { "killclient.xsl",     XSLT,   { command_kill_client } },
    { "moveclients.xsl",    XSLT,   { command_move_clients } },
    { "killsource.xsl",     XSLT,   { command_kill_source } },
    { "manageauth.xsl",     XSLT,   { command_manageauth } },
    { NULL }
};

/* build an XML doc containing information about currently running sources.
 * If a mountpoint is passed then that source will not be added to the XML
 * doc even if the source is running */
xmlDocPtr admin_build_sourcelist (const char *mount, int show_listeners)
{
    avl_node *node;
    source_t *source;
    xmlNodePtr xmlnode, srcnode;
    xmlDocPtr doc;
    char buf[22];
    time_t now = time(NULL);

    doc = xmlNewDoc(XMLSTR("1.0"));
    xmlnode = xmlNewDocNode(doc, NULL, XMLSTR("mcaster1stats"), NULL);
    xmlDocSetRootElement(doc, xmlnode);

    if (mount) {
        xmlNewChild(xmlnode, NULL, XMLSTR("current_source"), XMLSTR(mount));
    }

    node = avl_get_first(global.source_tree);
    while(node) {
        source = (source_t *)node->key;
        if (mount && strcmp (mount, source->mount) == 0)
        {
            node = avl_get_next (node);
            continue;
        }

        thread_rwlock_rlock (&source->lock);
        if (source_available (source))
        {
            mc_config_t *config;
            mount_proxy *mountinfo;

            srcnode = xmlNewChild (xmlnode, NULL, XMLSTR("source"), NULL);
            xmlSetProp (srcnode, XMLSTR("mount"), XMLSTR(source->mount));

            snprintf (buf, sizeof(buf), "%lu", source->listeners);
            xmlNewChild (srcnode, NULL, XMLSTR("listeners"), XMLSTR(buf));
            xmlNewChild (srcnode, NULL, XMLSTR("Listeners"), XMLSTR(buf)); // for backward compatability

            config = config_get_config();
            mountinfo = config_find_mount (config, source->mount);
            if (mountinfo)
            {
                if (mountinfo->auth)
                {
                    xmlNewChild (srcnode, NULL, XMLSTR("authenticator"), XMLSTR(mountinfo->auth->type));
                }
                if (mountinfo->fallback.mount)
                    xmlNewChild (srcnode, NULL, XMLSTR("fallback"), XMLSTR(mountinfo->fallback.mount));
            }
            config_release_config();

            if (source_running (source))
            {
                if (source->client)
                {
                    snprintf (buf, sizeof(buf), "%lu",
                            (unsigned long)(now - source->client->connection.con_time));
                    xmlNewChild (srcnode, NULL, XMLSTR("Connected"), XMLSTR(buf));
                }
                xmlNewChild (srcnode, NULL, XMLSTR("content-type"), XMLSTR(source->format->contenttype));
                if (show_listeners)
                    admin_source_listeners (source, srcnode);
            }
        }
        thread_rwlock_unlock (&source->lock);
        node = avl_get_next(node);
    }
    return(doc);
}


int admin_send_response (xmlDocPtr doc, client_t *client,
        admin_response_type response, const char *xslt_template)
{
    int ret = -1;

    client->flags |= CLIENT_KEEPALIVE; // allow these for keepalives
    if (response == RAW)
    {
        xmlChar *buff = NULL;
        int len = 0;
        xmlDocDumpFormatMemoryEnc (doc, &buff, &len, NULL, 1);
        refbuf_t *rb = refbuf_new (len);
        memcpy (rb->data, buff, len);
        xmlFree(buff);
        xmlFreeDoc (doc);

        mc_http_t http = MC_HTTP_INIT;
        mc_http_setup_flags (&http, client, 200, 0, NULL);
        http.in_length = len;
        mc_http_printf (&http, "Content-Type", 0, "%s", "text/xml");
        mc_http_apply_block (&http, rb);
        return client_http_send (&http);
    }
    if (response == XSLT)
    {
        char *fullpath_xslt_template;
        int fullpath_xslt_template_len;
        mc_config_t *config = config_get_config();

        fullpath_xslt_template_len = strlen (config->adminroot_dir) +
            strlen(xslt_template) + 2;
        fullpath_xslt_template = malloc(fullpath_xslt_template_len);
        snprintf(fullpath_xslt_template, fullpath_xslt_template_len, "%s%s%s",
            config->adminroot_dir, PATH_SEPARATOR, xslt_template);
        config_release_config();

        DEBUG1("Sending XSLT (%s)", fullpath_xslt_template);
        ret = xslt_transform_admin (doc, fullpath_xslt_template, client);
        free(fullpath_xslt_template);
    }
    return ret;
}


static struct admin_command *find_admin_command (struct admin_command *list, const char *uri)
{
    for (; list->request; list++)
    {
        if (strcmp (list->request, uri) == 0)
            break;
    }
    if (list->request == NULL)
    {
        list = NULL;
        if (strcmp (uri, "stats.xml") != 0)
            DEBUG1("request (%s) not a builtin", uri);
    }
    return list;
}


// wrapper to free up memory allocated for moved client.
static void admin_client_destroy (client_t *client)
{
    free ((void*)client->aux_data);
    client_destroy (client);
}

struct _client_functions admin_mount_ops =
{
    admin_mount_request,
    admin_client_destroy
};


int admin_mount_request (client_t *client)
{
    source_t *source;
    const char *mount = client->mount;

    client->ops = &admin_mount_ops;
    if (client_add_incoming (client))   // if add to worker, run from there
        return 0;
    if ((client->flags & CLIENT_AUTHENTICATED) == 0)
    {
        WARN1 ("Failed auth for source \"%s\"", client->mount);
        return client_send_401 (client, NULL);
    }

    const char *uri = httpp_getvar (client->parser, "__admin_cmd");
    struct admin_command *cmd = find_admin_command (admin_mount, uri);
    if (cmd == NULL)
        return command_stats (client, uri);

    if (cmd == NULL || cmd->handle.source == NULL)
    {
        INFO0("mount request not recognised");
        return client_send_400 (client, "unknown request");
    }
    avl_tree_rlock(global.source_tree);
    source = source_find_mount_raw(mount);

    if (source == NULL)
    {
        avl_tree_unlock(global.source_tree);
        client->mount = NULL;
        if (strncmp (cmd->request, "stats", 5) == 0)
            return command_stats (client, uri);
        if (strncmp (cmd->request, "listclients", 11) == 0)
            return fserve_list_clients (client, mount, cmd->response, 1);
        if (strncmp (cmd->request, "killclient", 10) == 0)
            return fserve_kill_client (client, mount, cmd->response);
        WARN1("Admin command on non-existent source %s", mount);
        return client_send_400 (client, "Source does not exist");
    }
    else
    {
        thread_rwlock_wlock (&source->lock);
        avl_tree_unlock (global.source_tree);

        // see if we should move workers. avoid excessive write lock bubbles in worker run queue
        worker_t *src_worker = source->client->worker;
        if (src_worker != client->worker)
        {
            thread_rwlock_rlock (&workers_lock);
            thread_rwlock_unlock (&source->lock);
            // DEBUG0 (" moving admin request to alternate worker");
            int ret = client_change_worker (client, src_worker);
            thread_rwlock_unlock (&workers_lock);
            return ret;
        }
        if (source_available (source) == 0)
        {
            thread_rwlock_unlock (&source->lock);
            INFO1("Received admin command on unavailable mount \"%s\"", mount);
            return client_send_400 (client, "Source is not available");
        }
        return cmd->handle.source (client, source, cmd->response);
    }
}


int admin_handle_request (client_t *client, const char *uri)
{
    /* Block plain-HTTP access to INTERACTIVE admin endpoints to prevent credential
     * exposure (CWE-319). Machine-to-machine metadata-update endpoints used by third-
     * party source encoders (BUTT, SAM Broadcaster, edcast, Mixxx, Sc_trans, ices,
     * RadioDJ, Altacast, Mcaster1DSPEncoder, etc.) follow the 20-year-old Icecast2 /
     * Shoutcast source-client protocol which predates TLS and universally sends plain-
     * HTTP Basic-auth GETs to /admin/metadata and /admin.cgi?mode=updinfo. Blocking
     * these would break compatibility with every real-world source encoder, so they
     * are explicitly exempted. These paths carry the pre-shared source password only
     * (already sent in clear on the streaming PUT on the same port) and 10-80 bytes
     * of song metadata per track change — the CWE-319 threat model for interactive
     * credential exposure does not apply. */
#ifdef HAVE_OPENSSL
    if (client->connection.ssl == NULL)
    {
        const char *mode = httpp_get_query_param (client->parser, "mode");
        int is_shoutcast_updinfo = (strcmp (uri, "/admin.cgi") == 0);
        int is_icecast_metadata  = (strcmp (uri, "/admin/metadata") == 0);
        int is_updinfo_mode      = (mode && strcmp (mode, "updinfo") == 0);

        if (!is_shoutcast_updinfo && !is_icecast_metadata && !is_updinfo_mode)
            return client_send_403 (client, "Admin access requires HTTPS");
    }
#endif

    const char *mount = httpp_get_query_param(client->parser, "mount");

    if (strcmp (uri, "/admin.cgi") == 0)
    {
        const char *pass = httpp_get_query_param (client->parser, "pass");
        if (pass == NULL)
            return client_send_400 (client, "missing pass parameter");
        uri++;
        if (mount == NULL)
        {
            char *mount_pass = strdup (pass);
            char *sep = strchr (mount_pass, ':');
            mount = client->server_conn->shoutcast_mount;
            if (sep && pass[0] == '/' && sep[1] != '\0')
            {
                mount = mount_pass;
                *sep = '\0';
                pass = sep + 1;
                // DEBUG2 ("admin.cgi, Using mount %s, pass %s", mount, pass);
                client->password = strdup (pass);
            }
            if (mount == NULL)
            {
                free (mount_pass);
                return client_send_400 (client, "unknown mountpoint");
            }
            httpp_set_query_param (client->parser, "mount", mount);
            httpp_setvar (client->parser, HTTPP_VAR_ICYPASSWORD, pass);
            free (mount_pass);
            mount = httpp_get_query_param (client->parser, "mount");
        }
        else
        {
            httpp_setvar (client->parser, HTTPP_VAR_ICYPASSWORD, pass);
            client->password = strdup (pass);
        }
        httpp_setvar (client->parser, HTTPP_VAR_PROTOCOL, "ICY");
        client->username = strdup ("source");
    }
    else
        uri += 7;

    if (connection_check_admin_pass (client->parser))
        client->flags |= CLIENT_AUTHENTICATED;
    else
    {
        /* special case for slaves requesting a streamlist for authenticated relaying */
        if (strcmp (uri, "streams") == 0 || strcmp (uri, "streamlist.txt") == 0)
        {
            if (connection_check_relay_pass (client->parser))
                client->flags |= CLIENT_AUTHENTICATED;
        }
    }

    if (mount)
    {
        xmlSetStructuredErrorFunc ((char*)mount, config_xml_parse_failure);
        client->mount = mount;
        // install a command copy in parser in case delayed auth needs it. It may of been aliased
        httpp_setvar (client->parser, "__admin_cmd", uri);

        /* no auth/stream required for this */
        if (strcmp (uri, "buildm3u") == 0)
            return command_buildm3u (client, mount);
        if (strcmp (uri, "showimage") == 0)
            return command_show_image (client, mount);

        /* This is a mount request, but admin user is allowed */
        if ((client->flags & CLIENT_AUTHENTICATED) == 0)
        {
            switch (auth_check_source (client, mount))
            {
                case 0:
                    client->flags |= CLIENT_AUTHENTICATED;
                    break;
                default:
                    INFO1("Bad or missing password on mount modification "
                            "admin request (%s)", uri);
                    return client_send_401 (client, NULL);
                case 1:
                    return 1;
            }
        }
        if (strcmp (uri, "streams") == 0)
            return auth_add_listener ("/admin/streams", client);
        return admin_mount_request (client);
    }

    return admin_handle_general_request (client, uri);
}


static int admin_handle_general_request (client_t *client, const char *uri)
{
    struct admin_command *cmd;

    if ((client->flags & CLIENT_AUTHENTICATED) == 0)
    {
        INFO1("Bad or missing password on admin command request (%s)", uri);
        return client_send_401 (client, NULL);
    }

    cmd = find_admin_command (admin_general, uri);
    xmlSetStructuredErrorFunc ((char*)uri, config_xml_parse_failure);
    if (cmd == NULL)
    {
        INFO1 ("processing file %s", uri);
        return command_stats (client, uri);
    }
    if (cmd->handle.general == NULL)
        return client_send_400 (client, "unknown request");
    return cmd->handle.general (client, cmd->response);
}


#define COMMAND_REQUIRE(client,name,var) command_require(client,name,&(var))
static int command_require (client_t *client, const char *name, const char **var)
{
    *var = httpp_get_query_param((client)->parser, (name));
    if (*var == NULL)
        return -1;
    return 0;
}

#define COMMAND_OPTIONAL(client,name,var) \
    (var) = httpp_get_query_param((client)->parser, (name))

int html_success (client_t *client, const char *message)
{
    mc_http_t http = MC_HTTP_INIT;
    if (mc_http_setup_flags (&http, client, 200, 0, NULL) < 0) return -1;
    mc_http_printf (&http, NULL, 0,
            "<!DOCTYPE html>"
            "<html lang=\"en\"><head><meta charset=\"UTF-8\"/>"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1.0\"/>"
            "<title>Success - Mcaster1DNAS Admin</title>"
            "<link rel=\"stylesheet\" href=\"https://cdnjs.cloudflare.com/ajax/libs/font-awesome/6.4.0/css/all.min.css\"/>"
            "<link rel=\"stylesheet\" href=\"/admin/mcaster1-modern.css\"/>"
            "</head><body>"
            "<div class=\"mcaster-main\"><div class=\"mcaster-container\">"
            "<div class=\"mcaster-card\" style=\"max-width:600px;margin:2rem auto;text-align:center;\">"
            "<h2><i class=\"fas fa-check-circle\" style=\"color:var(--dnas-green);\"></i> Success</h2>"
            "<p style=\"font-size:1.125rem;\">%s</p>"
            "<a href=\"javascript:history.back()\" class=\"btn btn-primary\"><i class=\"fas fa-arrow-left\"></i> Go Back</a>"
            "</div></div></div></body></html>", message);
    return client_http_send (&http);
}


static int command_move_clients (client_t *client, source_t *source, int response)
{
    const char *dest_source, *rate_str = "";
    xmlDocPtr doc;
    xmlNodePtr node;
    int parameters_passed = 0;
    uint64_t rate = 0;
    char buf[255];

    if((COMMAND_OPTIONAL(client, "destination", dest_source))) {
        parameters_passed = 1;
    }
    if ((COMMAND_OPTIONAL(client, "rate", rate_str)))
        if (rate_str == NULL || sscanf (rate_str, "%" SCNu64, &rate) != 1 || rate > 10000000)
            parameters_passed = 0;

    if (!parameters_passed) {
        doc = admin_build_sourcelist(source->mount, 0);
        thread_rwlock_unlock (&source->lock);
        return admin_send_response(doc, client, response, "moveclients.xsl");
    }
    INFO3 ("source is \"%s\", destination is \"%s\" (%" PRIu64 ")", source->mount, dest_source, rate);

    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("iceresponse"), NULL);
    xmlDocSetRootElement(doc, node);

    if (source->listeners)
    {
        fbinfo fb = { .mount = (char*)dest_source, .limit = rate };
        source_set_fallback (source, &fb);
        source->listener_check = source->listeners;
        source->flags |= SOURCE_LISTENERS_SYNC;
    }

    snprintf (buf, sizeof(buf), "Clients moved from %s to %s",
            source->mount, dest_source);
    thread_rwlock_unlock (&source->lock);
    xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR(buf));
    xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("1"));

    return admin_send_response (doc, client, response, "response.xsl");
}


static int admin_function (const char *function, char *buf, unsigned int len)
{
    if (strcmp (function, "reopenlog") == 0)
    {
        mc_config_t *config = config_grab_config();

        restart_logging (config);
        config_release_config();
        snprintf (buf, len, "Re-opening log files");
        return 0;
    }
    if (strcmp (function, "updatecfg") == 0)
    {
        global . schedule_config_reread = 1;
        snprintf (buf, len, "Requesting reread of configuration file");
        return 0;
    }
    return -1;
}


static int command_admin_function (client_t *client, int response)
{
    xmlDocPtr doc;
    xmlNodePtr node;
    const char *perform;
    char buf[256];

    if (COMMAND_REQUIRE (client, "perform", perform) < 0)
        return client_send_400 (client, "missing arg, perform");
    if (admin_function (perform, buf, sizeof buf) < 0)
        return client_send_400 (client, "No such handler");
    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("iceresponse"), NULL);
    xmlDocSetRootElement(doc, node);

    xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR(buf));
    xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("1"));

    return admin_send_response (doc, client, response, "response.xsl");
}


static void add_relay_xmlnode (xmlNodePtr node, relay_server *relay)
{
    xmlNodePtr relaynode = xmlNewChild (node, NULL, XMLSTR("relay"), NULL);
    relay_server_host *host = relay->hosts;
    char str [50];

    xmlNewChild (relaynode, NULL, XMLSTR("localmount"), XMLSTR(relay->localmount));
    snprintf (str, sizeof (str), "%d", (relay->flags & RELAY_RUNNING) ? 1 : 0);
    xmlNewChild (relaynode, NULL, XMLSTR("enable"), XMLSTR(str));
    snprintf (str, sizeof (str), "%d", (relay->flags & RELAY_ON_DEMAND) ? 1 : 0);
    xmlNewChild (relaynode, NULL, XMLSTR("on_demand"), XMLSTR(str));
    snprintf (str, sizeof (str), "%d", (relay->flags & RELAY_FROM_MASTER ? 1 : 0));
    xmlNewChild (relaynode, NULL, XMLSTR("from_master"), XMLSTR(str));
    snprintf (str, sizeof (str), "%d", relay->run_on);
    xmlNewChild (relaynode, NULL, XMLSTR("run_on"), XMLSTR(str));
    while (host)
    {
        xmlNodePtr masternode = xmlNewChild (relaynode, NULL, XMLSTR("master"), NULL);
        xmlNewChild (masternode, NULL, XMLSTR("server"), XMLSTR(host->ip));
        xmlNewChild (masternode, NULL, XMLSTR("mount"), XMLSTR(host->mount));
        snprintf (str, sizeof (str), "%d", host->port);
        xmlNewChild (masternode, NULL, XMLSTR("port"), XMLSTR(str));
        snprintf (str, sizeof (str), "%d", host->priority);
        xmlNewChild (masternode, NULL, XMLSTR("priority"), XMLSTR(str));
        if (host == relay->in_use)
            xmlNewChild (masternode, NULL, XMLSTR("active"), XMLSTR("true"));
        host = host->next;
    }
}


static int command_manage_relay (client_t *client, int response)
{
    const char *relay_mount, *enable;
    const char *msg;
    relay_server *relay;
    xmlDocPtr doc;
    xmlNodePtr node;

    COMMAND_OPTIONAL (client, "relay", relay_mount);
    COMMAND_OPTIONAL (client, "enable", enable);

    if (relay_mount == NULL || enable == NULL)
    {
        avl_node *relaynode;
        doc = xmlNewDoc (XMLSTR("1.0"));
        node = xmlNewDocNode (doc, NULL, XMLSTR("icerelaystats"), NULL);
        xmlDocSetRootElement(doc, node);
        avl_tree_rlock (global.relays);
        relaynode = avl_get_first (global.relays);
        while (relaynode)
        {
            relay_server *relay = (relay_server*)relaynode->key;
            add_relay_xmlnode (node, relay);
            relaynode = avl_get_next (relaynode);
        }

        avl_tree_unlock (global.relays);
        return admin_send_response (doc, client, response, "managerelays.xsl");
    }

    avl_tree_rlock (global.relays);

    relay = slave_find_relay (relay_mount);
    msg = "no such relay";
    if (relay)
    {
        source_t *source = relay->source;
        client_t *client;

        thread_rwlock_wlock (&source->lock);
        client = source->client;
        if (atoi (enable))
            relay->flags |= RELAY_RUNNING;
        else
            relay->flags &= ~RELAY_RUNNING;
        if (client)
        {
            client->schedule_ms = 0;
            worker_wakeup (client->worker);
        }
        thread_rwlock_unlock (&source->lock);
        msg = "relay has been changed";
    }
    avl_tree_unlock (global.relays);

    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("iceresponse"), NULL);
    xmlDocSetRootElement(doc, node);
    xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR(msg));
    xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("1"));
    return admin_send_response(doc, client, response, "response.xsl");
}


/* populate within srcnode, groups of 0 or more listener tags detailing
 * information about each listener connected on the provide source.
 */
void admin_source_listeners (source_t *source, xmlNodePtr srcnode)
{
    avl_node *node;

    if (source == NULL)
        return;
    node = avl_get_first (source->clients);
    while (node)
    {
        client_t *listener = (client_t *)node->key;
        stats_listener_to_xml (listener, srcnode);
        node = avl_get_next (node);
    }
}


static int command_reset_stats (client_t *client, source_t *source, int response)
{
    const char *msg = "Failed to reset values";
    const char *name = httpp_get_query_param (client->parser, "setting");
    int all = 0, ok = 0;
    xmlDocPtr doc;
    xmlNodePtr node;

    if (name == NULL)
        all = 1;
    if (all || strstr (name, "peak"))
    {
        source->peak_listeners = source->listeners;
        source->prev_listeners = source->peak_listeners+1;
        ok = 1;
    }
    if (all || strstr (name, "read"))
        if (source->format)
        {
            source->format->read_bytes = 0;
            ok = 1;
        }
    if (all || strstr (name, "sent"))
        if (source->format)
        {
            source->format->sent_bytes = 0;
            ok = 1;
        }

    if (ok)
        msg = "have reset settings";
    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("iceresponse"), NULL);
    xmlDocSetRootElement(doc, node);
    xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR(msg));
    xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("1"));
    return admin_send_response (doc, client, response, "response.xsl");
}


static int command_show_listeners (client_t *client, source_t *source, int response)
{
    xmlDocPtr doc;
    xmlNodePtr node, srcnode;
    uint64_t id = -1;
    const char *ID_str = NULL;
    char buf[22];

    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("mcaster1stats"), NULL);
    srcnode = xmlNewChild(node, NULL, XMLSTR("source"), NULL);

    xmlSetProp(srcnode, XMLSTR("mount"), XMLSTR(source->mount));
    xmlDocSetRootElement(doc, node);

    snprintf(buf, sizeof(buf), "%lu", source->listeners);
    xmlNewChild(srcnode, NULL, XMLSTR("listeners"), XMLSTR(buf));

    COMMAND_OPTIONAL(client, "id", ID_str);
    if (ID_str)
        sscanf (ID_str, "%" SCNu64, &id);

    if (id == -1)
        admin_source_listeners (source, srcnode);
    else
    {
        client_t *listener = source_find_client (source, id);

        if (listener)
            stats_listener_to_xml (listener, srcnode);
    }
    thread_rwlock_unlock (&source->lock);

    return admin_send_response (doc, client, response, "listclients.xsl");
}


static int command_show_image (client_t *client, const char *mount)
{
    source_t *source;

    avl_tree_rlock (global.source_tree);
    source = source_find_mount_raw (mount);
    if (source && source->format && source->format->get_image)
    {
        thread_rwlock_rlock (&source->lock);
        avl_tree_unlock (global.source_tree);
        if (source->format->get_image (client, source->format) == 0)
        {
            thread_rwlock_unlock (&source->lock);
            return fserve_setup_client (client);
        }
        thread_rwlock_unlock (&source->lock);
    }
    else
        avl_tree_unlock (global.source_tree);
    return client_send_404 (client, "No image available");
}


static int command_buildm3u (client_t *client, const char *mount)
{
    const char *username = NULL;
    const char *password = NULL;

    if (COMMAND_REQUIRE(client, "username", username) < 0 ||
            COMMAND_REQUIRE(client, "password", password) < 0)
        return client_send_400 (client, "missing arg, username/password");

    free (client->username);
    client->username = strdup (username);
    free (client->password);
    client->password = strdup (password);
    return client_send_m3u (client, mount);
}


static int command_manageauth (client_t *client, source_t *source, int response)
{
    xmlDocPtr doc;
    xmlNodePtr node, srcnode, msgnode;
    const char *action = NULL;
    const char *username = NULL;
    const char *message = NULL;
    int ret = AUTH_OK;
    mc_config_t *config = config_get_config ();
    mount_proxy *mountinfo = config_find_mount (config, source->mount);

    do
    { 
        if (mountinfo == NULL || mountinfo->auth == NULL)
        {
            WARN1 ("manage auth request for %s but no facility available", source->mount);
            break;
        }
        COMMAND_OPTIONAL (client, "action", action);
        COMMAND_OPTIONAL (client, "username", username);

        if (action == NULL)
            action = "list";

        if (!strcmp(action, "add"))
        {
            const char *password = NULL;
            COMMAND_OPTIONAL (client, "password", password);

            if (username == NULL || password == NULL)
            {
                WARN1 ("manage auth request add for %s but no user/pass", source->mount);
                break;
            }
            ret = mountinfo->auth->adduser(mountinfo->auth, username, password);
            if (ret == AUTH_FAILED) {
                message = "User add failed - check the mcaster1 error log";
            }
            if (ret == AUTH_USERADDED) {
                message = "User added";
            }
            if (ret == AUTH_USEREXISTS) {
                message = "User already exists - not added";
            }
        }
        if (!strcmp(action, "delete"))
        {
            if (username == NULL)
            {
                WARN1 ("manage auth request delete for %s but no username", source->mount);
                break;
            }
            ret = mountinfo->auth->deleteuser(mountinfo->auth, username);
            if (ret == AUTH_FAILED) {
                message = "User delete failed - check the mcaster1 error log";
            }
            if (ret == AUTH_USERDELETED) {
                message = "User deleted";
            }
        }

        doc = xmlNewDoc(XMLSTR "1.0");
        node = xmlNewDocNode(doc, NULL, XMLSTR("mcaster1stats"), NULL);
        srcnode = xmlNewChild(node, NULL, XMLSTR("source"), NULL);
        xmlSetProp(srcnode, XMLSTR "mount", XMLSTR(source->mount));
        thread_rwlock_unlock (&source->lock);

        if (message) {
            msgnode = xmlNewChild(node, NULL, XMLSTR("iceresponse"), NULL);
            xmlNewChild(msgnode, NULL, XMLSTR "message", XMLSTR(message));
        }

        xmlDocSetRootElement(doc, node);

        if (mountinfo && mountinfo->auth && mountinfo->auth->listuser)
            mountinfo->auth->listuser (mountinfo->auth, srcnode);

        config_release_config ();

        return admin_send_response (doc, client, response, "manageauth.xsl");
    } while (0);

    thread_rwlock_unlock (&source->lock);
    config_release_config ();
    return client_send_400 (client, "missing parameter");
}


static int command_kill_source (client_t *client, source_t *source, int response)
{
    xmlDocPtr doc;
    xmlNodePtr node;

    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("iceresponse"), NULL);
    xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR("Source Removed"));
    xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("1"));
    xmlDocSetRootElement(doc, node);

    source->flags &= ~SOURCE_RUNNING;

    thread_rwlock_unlock (&source->lock);
    return admin_send_response (doc, client, response, "response.xsl");
}


static int command_kill_client (client_t *client, source_t *source, int response)
{
    const char *idtext;
    uint64_t id;
    client_t *listener;
    xmlDocPtr doc;
    xmlNodePtr node;
    char buf[50] = "";

    if (COMMAND_REQUIRE(client, "id", idtext) < 0)
    {
        thread_rwlock_unlock (&source->lock);
        return client_send_400 (client, "missing arg, id");
    }

    if (sscanf (idtext, "%" SCNu64, &id) != 1)
    {
        thread_rwlock_unlock (&source->lock);
        return client_send_400 (client, "invalid value, id");
    }

    listener = source_find_client(source, id);

    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("iceresponse"), NULL);
    xmlDocSetRootElement(doc, node);

    if(listener != NULL) {
        INFO1("Admin request: client %" PRIu64 " removed", id);

        /* This tags it for removal on the next iteration of the main source
         * loop
         */
        listener->connection.error = 1;
        snprintf(buf, sizeof(buf), "Client %" PRIu64 " removed", id);
        xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR(buf));
        xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("1"));
    }
    else {
        snprintf(buf, sizeof(buf), "Client %" PRIu64 " not found", id);
        xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR(buf));
        xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("0"));
    }
    thread_rwlock_unlock (&source->lock);
    return admin_send_response (doc, client, response, "response.xsl");
}


static int command_fallback (client_t *client, source_t *source, int response)
{
    char *mount = strdup (source->mount);
    mount_proxy *mountinfo;
    mc_config_t *config;

    thread_rwlock_unlock (&source->lock);
    DEBUG0("Got fallback request");
    config = config_grab_config();
    mountinfo = config_find_mount (config, mount);
    free (mount);
    if (mountinfo)
    {
        const char *fallback;
        char buffer[200];
        if (COMMAND_REQUIRE(client, "fallback", fallback) < 0)
            return client_send_400 (client, "missing arg, fallback");

        xmlFree (mountinfo->fallback.mount);
        mountinfo->fallback.mount = (char *)xmlCharStrdup (fallback);
        snprintf (buffer, sizeof (buffer), "Fallback for \"%s\" configured", mountinfo->mountname);
        config_release_config ();
        return html_success (client, buffer);
    }
    config_release_config ();
    return client_send_400 (client, "no mount details available");
}


/* ICY2 v2.2 extended metadata: HTTP param name → stats key mapping */
static const struct { const char *param; const char *stat; } icy2_param_map[] = {
    { "icy-meta-show-title",      "icy2-show-title" },
    { "icy-meta-show-episode",    "icy2-show-episode" },
    { "icy-meta-show-season",     "icy2-show-season" },
    { "icy-meta-show-start-time", "icy2-show-start-time" },
    { "icy-meta-show-end-time",   "icy2-show-end-time" },
    { "icy-meta-playlist-name",   "icy2-playlist-name" },
    { "icy-meta-dj-handle",       "icy2-dj-handle" },
    { "icy-meta-dj-bio",          "icy2-dj-bio" },
    { "icy-meta-dj-photo",        "icy2-dj-photo" },
    { "icy-meta-track-artist",    "icy2-track-artist" },
    { "icy-meta-track-title",     "icy2-track-title" },
    { "icy-meta-track-album",     "icy2-track-album" },
    { "icy-meta-track-artwork",   "icy2-track-artwork" },
    { "icy-meta-track-bpm",       "icy2-track-bpm" },
    { "icy-meta-track-buy-url",   "icy2-track-buy-url" },
    { "icy-meta-track-label",     "icy2-track-label" },
    { "icy-meta-notice-board",    "icy2-notice-board" },
    { "icy-meta-upcoming-show",   "icy2-upcoming-show" },
    { "icy-meta-emergency-alert", "icy2-emergency-alert" },
    { "icy-meta-hashtags",        "icy2-hashtags" },
    { "icy-meta-tip-url",         "icy2-tip-url" },
    { "icy-meta-chat-url",        "icy2-chat-url" },
    { "icy-meta-request-url",     "icy2-request-url" },
    { "icy-meta-share-url",       "icy2-share-url" },
    { "icy-meta-video-platform",  "icy2-video-platform" },
    { "icy-meta-video-link",      "icy2-video-link" },
    { "icy-meta-video-title",     "icy2-video-title" },
    { "icy-meta-station-id",      "icy2-station-id" },
    { "icy-meta-station-slogan",  "icy2-station-slogan" },
    { "icy-meta-station-logo",    "icy2-station-logo" },
    { "icy-meta-station-country", "icy2-station-country" },
    { NULL, NULL }
};


static int command_metadata (client_t *client, source_t *source, int response)
{
    const char *song, *title, *artist, *artwork, *charset, *url, *intro;
    format_plugin_t *plugin;
    xmlDocPtr doc;
    xmlNodePtr node, updated_node;
    int same_ip = 1;
    int stream_updated = 0;
    int icy2_count = 0;

    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("iceresponse"), NULL);
    xmlDocSetRootElement(doc, node);

    DEBUG0("Got metadata update request");

    COMMAND_OPTIONAL(client, "song", song);
    COMMAND_OPTIONAL(client, "title", title);
    COMMAND_OPTIONAL(client, "artist", artist);
    COMMAND_OPTIONAL(client, "url", url);
    COMMAND_OPTIONAL(client, "artwork", artwork);
    COMMAND_OPTIONAL(client, "charset", charset);
    COMMAND_OPTIONAL(client, "intro", intro);
    if (intro == NULL)
        COMMAND_OPTIONAL(client, "preroll", intro);

    plugin = source->format;
    if (source_running (source))
        if (strcmp (client->connection.ip, source->client->connection.ip) != 0)
            if (response == RAW && connection_check_admin_pass (client->parser) == 0)
                same_ip = 0;

    /* Prepare the updated_fields node for the result page */
    updated_node = xmlNewChild(node, NULL, XMLSTR("updated_fields"), NULL);
    /* Include mount name so result page can link back */
    xmlNewChild(node, NULL, XMLSTR("mount"), XMLSTR(source->mount));

    do
    {
        if (same_ip == 0)
        {
            WARN2("ICY2/metadata update on %s blocked: IP mismatch or no admin auth (client=%s)",
                  source->mount, client->connection.ip);
            {
                mc_config_t *_cfg = config_get_config_unlocked();
                if (_cfg && _cfg->access_log.logid >= 0)
                    log_write_direct(_cfg->access_log.logid,
                        "ICY2-META-BLOCKED mount=%s reason=ip-mismatch client=%s",
                        source->mount, client->connection.ip);
            }
            break;
        }

        /* --- Basic stream metadata (requires live plugin) --- */
        if (plugin)
        {
            if (artwork)
                stats_event (source->mount, "artwork", artwork);
            if (intro)
                source_set_intro (source, NULL, intro);

            /* Legacy stats keys that status-json.xsl, status.xsl, and
             * webplayer.xsl read. We write these directly from the admin
             * handler so they land regardless of whether the codec plugin
             * has a working set_tag hook. For codec containers like Ogg,
             * the plugin->set_tag path is fragile because the hook is
             * installed during BOS page detection, which does not always
             * re-run across client reconnects. Writing to stats directly
             * sidesteps that entire lifecycle question. */
            if (song)
            {
                stats_event (source->mount, "title", song);
                stats_event (source->mount, "yp_currently_playing", song);
                stats_event_time (source->mount, "metadata_updated", STATS_GENERAL);
                stream_updated = 1;
            }
            if (title)
            {
                stats_event (source->mount, "title", title);
                stats_event (source->mount, "yp_currently_playing", title);
                stats_event_time (source->mount, "metadata_updated", STATS_GENERAL);
                stream_updated = 1;
            }
            if (artist)
            {
                stats_event (source->mount, "artist", artist);
                stats_event_time (source->mount, "metadata_updated", STATS_GENERAL);
                stream_updated = 1;
            }
            /* 2026-12-10: artist + title given separately: the directory / now playing line is
             * "Artist - Title" (it was the title alone). */
            if (artist && *artist && title && *title)
            {
                char yp_song[1024];
                snprintf (yp_song, sizeof (yp_song), "%s - %s", artist, title);
                stats_event (source->mount, "yp_currently_playing", yp_song);
            }

            if (plugin->set_tag)
            {
                if (charset == NULL && plugin->charset)
                    charset = plugin->charset;
                if (url)
                {
                    plugin->set_tag (plugin, "url", url, charset);
                    INFO2 ("Metadata url on %s set to \"%s\"", source->mount, url);
                }
                if (song)
                {
                    plugin->set_tag (plugin, "artist", NULL, NULL);
                    plugin->set_tag (plugin, "title", song, charset);
                    INFO2("Metadata song on %s set to \"%s\"", source->mount, song);
                }
                if (artist)
                {
                    plugin->set_tag (plugin, "artist", artist, charset);
                    INFO2 ("Metadata artist on %s changed to \"%s\"", source->mount, artist);
                }
                if (title)
                {
                    plugin->set_tag (plugin, "title", title, charset);
                    INFO2 ("Metadata title on %s changed to \"%s\"", source->mount, title);
                }
                /* push updates into the stream */
                plugin->set_tag (plugin, NULL, NULL, charset);
                stream_updated = 1;
            }
        }

        /* --- ICY2 v2.2 extended metadata (stats-only, no plugin required) --- */
        for (int i = 0; icy2_param_map[i].param; i++)
        {
            const char *icy2_val = httpp_get_query_param(client->parser, icy2_param_map[i].param);
            if (icy2_val && *icy2_val)
            {
                stats_event(source->mount, icy2_param_map[i].stat, icy2_val);
                xmlNodePtr uf = xmlNewChild(updated_node, NULL, XMLSTR("field"), NULL);
                xmlSetProp(uf, XMLSTR("param"), XMLSTR(icy2_param_map[i].param));
                xmlSetProp(uf, XMLSTR("stat"),  XMLSTR(icy2_param_map[i].stat));
                xmlNewChild(uf, NULL, XMLSTR("value"), XMLSTR(icy2_val));
                INFO3("ICY2 %s on %s set to \"%s\"",
                      icy2_param_map[i].stat, source->mount, icy2_val);
                icy2_count++;
            }
        }

        if (!stream_updated && icy2_count == 0)
        {
            WARN1("Metadata update on %s: no valid fields provided (nothing to update)",
                  source->mount);
            {
                mc_config_t *_cfg = config_get_config_unlocked();
                if (_cfg && _cfg->access_log.logid >= 0)
                    log_write_direct(_cfg->access_log.logid,
                        "ICY2-META-NOOP mount=%s reason=no-fields client=%s",
                        source->mount, client->connection.ip);
            }
            break;
        }

        {
            mc_config_t *_cfg = config_get_config_unlocked();
            /* Access log: stream (non-ICY2) metadata updated */
            if (stream_updated && _cfg && _cfg->access_log.logid >= 0)
                log_write_direct(_cfg->access_log.logid,
                    "STREAM-META-UPDATE mount=%s song=%s artist=%s title=%s client=%s",
                    source->mount,
                    song   ? song   : "-",
                    artist ? artist : "-",
                    title  ? title  : "-",
                    client->connection.ip);

            if (icy2_count > 0)
            {
                INFO2("%d ICY2 field(s) updated on %s", icy2_count, source->mount);
                yp_log_icy2(source->mount, "admin-update", icy2_count);

                /* Access log: ICY2 metadata update */
                if (_cfg && _cfg->access_log.logid >= 0)
                    log_write_direct(_cfg->access_log.logid,
                        "ICY2-META-UPDATE mount=%s fields=%d client=%s",
                        source->mount, icy2_count, client->connection.ip);
            }
        }

        thread_rwlock_unlock (&source->lock);
        xmlNewChild(node, NULL, XMLSTR("message"), XMLSTR("Metadata update successful"));
        xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("1"));
        return admin_send_response(doc, client, response, "metadata.xsl");

    } while (0);

    INFO1 ("Metadata on mountpoint %s prevented or nothing to update", source->mount);
    thread_rwlock_unlock (&source->lock);
    xmlNewChild(node, NULL, XMLSTR("message"),
            XMLSTR("Mountpoint will not accept this metadata update"));
    xmlNewChild(node, NULL, XMLSTR("return"), XMLSTR("0"));
    return admin_send_response(doc, client, response, "metadata.xsl");
}


static int command_shoutcast_metadata (client_t *client, source_t *source)
{
    const char *action;
    const char *value;
    int same_ip = 1;

    if (COMMAND_REQUIRE(client, "mode", action) < 0)
    {
        thread_rwlock_unlock (&source->lock);
        return client_send_400 (client, "missing arg, mode");
    }

    if ((source->flags & SOURCE_SHOUTCAST_COMPAT) == 0)
    {
        thread_rwlock_unlock (&source->lock);
        ERROR0 ("illegal request on non-shoutcast compatible stream");
        return client_send_400 (client, "Not a shoutcast compatible stream");
    }

    if (strcmp (action, "updinfo") == 0)
    {
        DEBUG0("Got shoutcast metadata update request");
        if (COMMAND_REQUIRE (client, "song", value) < 0)
        {
            thread_rwlock_unlock (&source->lock);
            return client_send_400 (client, "missing arg, song");
        }
        if (source->client && strcmp (client->connection.ip, source->client->connection.ip) != 0)
            if (connection_check_admin_pass (client->parser) == 0)
                same_ip = 0;

        if (same_ip && source->format && source->format->set_tag)
        {
            httpp_set_query_param (client->parser, "mount", client->server_conn->shoutcast_mount);
            client->mount = client->server_conn->shoutcast_mount;
            source->format->set_tag (source->format, "title", value, NULL);
            source->format->set_tag (source->format, NULL, NULL, NULL);

            DEBUG2("Metadata on mountpoint %s changed to \"%s\"", source->mount, value);
            thread_rwlock_unlock (&source->lock);
            return html_success(client, "Metadata update successful");
        }
        thread_rwlock_unlock (&source->lock);
        return client_send_400 (client, "mountpoint will not accept URL updates");
    }
    if (strcmp (action, "viewxml") == 0)
    {
        xmlDocPtr doc;
        DEBUG0("Got shoutcast viewxml request");
        thread_rwlock_unlock (&source->lock);
        doc = stats_get_xml (STATS_ALL, source->mount);
        return admin_send_response (doc, client, XSLT, "viewxml.xsl");
    }
    thread_rwlock_unlock (&source->lock);
    return client_send_400 (client, "No such action");
}


static int command_stats_mount (client_t *client, source_t *source, int response)
{
    thread_rwlock_unlock (&source->lock);
    return command_stats (client, NULL);
}


/* catch all function for admin requests.  If file has xsl extension then
 * transform it using the available stats, else send the XML tree of the
 * stats
 */
static int command_stats (client_t *client, const char *filename)
{
    admin_response_type response = RAW;
    const char *show_mount = NULL;
    xmlDocPtr doc;

    if (filename)
        if (util_check_valid_extension (filename) == XSLT_CONTENT)
            response = XSLT;

    show_mount = httpp_get_query_param (client->parser, "mount");

    doc = stats_get_xml (STATS_ALL, show_mount);
    return admin_send_response (doc, client, response, filename);
}


/* 2026-12-18 (Dave): the log viewer only ever needs the newest lines. Returns where the last
 * max_lines lines of buf[0..len) start (the whole buffer when it has fewer). */
#define LOG_VIEW_MAX_LINES 3000     /* 2026-12-18 Dave: viewer offers up to 3000 */
static size_t log_tail_start (const char *buf, size_t len, int max_lines)
{
    size_t i = len;
    int lines = 0;
    if (len == 0 || max_lines <= 0)
        return 0;
    if (buf[i-1] == '\n')
        i--;                    /* a final newline does not start a line */
    while (i > 0)
    {
        if (buf[i-1] == '\n' && ++lines >= max_lines)
            return i;
        i--;
    }
    return 0;
}

static int command_list_log (client_t *client, int response)
{
    refbuf_t *content;
    const char *logname = httpp_get_query_param (client->parser, "log");
    int log = -1;
    unsigned int len = 0;
    mc_config_t *config;

    if (logname == NULL)
        return client_send_400 (client, "No log specified");

    const char *level_arg = httpp_get_query_param (client->parser, "level");
    int level = level_arg ? atoi (level_arg) : -1;
    if (level < 0 || level > 4)
        level = -1;      // let log subsys to choose

    /* &lines=N (1..3000), default 1000, most 3000 */
    const char *lines_arg = httpp_get_query_param (client->parser, "lines");
    int max_lines = lines_arg ? atoi (lines_arg) : 1000;
    if (max_lines <= 0 || max_lines > LOG_VIEW_MAX_LINES)
        max_lines = LOG_VIEW_MAX_LINES;

    config = config_get_config ();
    if (strcmp (logname, "startup") == 0)
        log = 0;
    else if (strcmp (logname, "errorlog") == 0)
        log = config->error_log.logid;
    else if (strcmp (logname, "accesslog") == 0)
        log = config->access_log.logid;
    else if (strcmp (logname, "playlistlog") == 0)
        log = config->playlist_log.logid;
    else if (strcmp (logname, "yplog") == 0)
    {
        /* YP logs are written to disk, one per directory (yp-logfile). 2026-12-18: show the
         * end (last 128 KB) of EVERY configured directory's log, or just one with &yp=N
         * (0 = first directory). Was: always <log_dir>/yp-health.log, read whole. */
        const char *yp_arg = httpp_get_query_param (client->parser, "yp");
        int only = yp_arg ? atoi (yp_arg) : -1;
        const long tail_max = 512 * 1024;   /* about 3700 YP lines, enough for 3000 */
        size_t cap = 0, used = 0;
        char *all = NULL;
        int i;

        for (i = 0; i < config->num_yp_directories; i++)
        {
            char path[512], head[1200];
            FILE *fp;
            long file_size, from;

            if (only >= 0 && i != only)
                continue;
            if (config->yp_logfile[i])
                snprintf (path, sizeof path, "%s", config->yp_logfile[i]);
            else
                snprintf (path, sizeof path, "%s/yp-health.log", config->log_dir ? config->log_dir : "./logs");
            fp = fopen (path, "rb");
            if (fp)
            {
                fseek (fp, 0, SEEK_END);
                file_size = ftell (fp);
            }
            else
                file_size = -1;
            from = file_size > tail_max ? file_size - tail_max : 0;
            int hl = snprintf (head, sizeof head, "%s===== %s  (log %s, %s%ld KB, newest %d lines max) =====\n",
                    used ? "\n" : "", config->yp_url[i] ? config->yp_url[i] : "?", path,
                    file_size < 0 ? "NOT FOUND " : (from ? "last 512 KB of " : ""), file_size < 0 ? 0 : file_size / 1024, max_lines);
            if (hl < 0) hl = 0;
            if ((size_t)hl >= sizeof head) hl = sizeof head - 1;
            size_t need = used + hl + (file_size > 0 ? (size_t)(file_size - from) : 0) + 1;
            if (need > cap)
            {
                char *n = realloc (all, need);
                if (n == NULL) { if (fp) fclose (fp); break; }
                all = n;
                cap = need;
            }
            memcpy (all + used, head, hl);
            used += hl;
            if (fp)
            {
                fseek (fp, from, SEEK_SET);
                if (from)
                {   /* start at a whole line */
                    int c;
                    while ((c = fgetc (fp)) != EOF && c != '\n')
                        ;
                }
                size_t got = fread (all + used, 1, cap - used - 1, fp);
                size_t skip = log_tail_start (all + used, got, max_lines);   /* newest N lines of this directory */
                if (skip)
                    memmove (all + used, all + used + skip, got - skip);
                used += got - skip;
                fclose (fp);
            }
        }
        if (all == NULL)
        {
            config_release_config();
            WARN0 ("no YP directories / YP logs configured");
            return client_send_400 (client, "YP log not available");
        }
        content = refbuf_new (used + 1);
        memcpy (content->data, all, used);
        content->data[used] = '\0';
        content->len = used;
        free (all);

        config_release_config();

        if (response == XSLT)
        {
            xmlNodePtr xmlnode;
            xmlDocPtr doc;

            doc = xmlNewDoc(XMLSTR("1.0"));
            xmlnode = xmlNewDocNode(doc, NULL, XMLSTR("mcaster1stats"), NULL);
            xmlDocSetRootElement(doc, xmlnode);
            xmlNewTextChild (xmlnode, NULL, XMLSTR("log"), XMLSTR(content->data));
            refbuf_release (content);

            return admin_send_response (doc, client, XSLT, "showlog.xsl");
        }
        else
        {
            mc_http_t http = MC_HTTP_INIT;
            if (mc_http_setup_flags (&http, client, 200, 0, NULL) < 0) return -1;
            mc_http_apply_block (&http, content);
            http.in_length = content->len;
            mc_http_printf (&http, "Content-Type", 0, "text/plain");
            return client_http_send (&http);
        }
    }

    if (log_contents (log, level, NULL, &len) < 0)
    {
        config_release_config();
        WARN1 ("request to show unknown log \"%s\"", logname);
        return client_send_400 (client, "unknown log");
    }
    content = refbuf_new (len+1);
    log_contents (log, level, &content->data, &content->len);
    {
        size_t skip = log_tail_start (content->data, content->len, max_lines);
        if (skip)
        {
            memmove (content->data, content->data + skip, content->len - skip);
            content->len -= skip;
            content->data[content->len] = '\0';
        }
    }

    config_release_config();

    if (response == XSLT)
    {
        xmlNodePtr xmlnode;
        xmlDocPtr doc;

        doc = xmlNewDoc(XMLSTR("1.0"));
        xmlnode = xmlNewDocNode(doc, NULL, XMLSTR("mcaster1stats"), NULL);
        xmlDocSetRootElement(doc, xmlnode);
        xmlNewTextChild (xmlnode, NULL, XMLSTR("log"), XMLSTR(content->data));
        refbuf_release (content);

        return admin_send_response (doc, client, XSLT, "showlog.xsl");
    }
    else
    {
        mc_http_t http = MC_HTTP_INIT;
        if (mc_http_setup_flags (&http, client, 200, 0, NULL) < 0) return -1;
        mc_http_apply_block (&http, content);
        http.in_length = content->len;
        mc_http_printf (&http, "Content-Type", 0, "text/plain");
        return client_http_send (&http);
    }
}


static int command_songdata (client_t *client, int response)
{
    const char *mount = httpp_get_query_param (client->parser, "mount");
    xmlDocPtr doc = songdata_get_xml (mount);
    return admin_send_response (doc, client, response, "songdata.xsl");
}


int command_list_mounts(client_t *client, int response)
{
    DEBUG0("List mounts request");

    client_set_queue (client, NULL);
    if (response == TEXT)
    {
        redirector_update (client);

        refbuf_t *rb;
        if (strcmp (httpp_getvar (client->parser, HTTPP_VAR_URI), "/admin/streams") == 0)
            rb = stats_get_streams (1);
        else
            rb = stats_get_streams (0);

        mc_http_t http = MC_HTTP_INIT;
        if (mc_http_setup_flags (&http, client, 200, 0, NULL) < 0) return -1;
        mc_http_apply_block (&http, rb);
        return client_http_send (&http);
    }
    else
    {
        xmlDocPtr doc;
        // Use full stats XML (same as stats.xsl) to include all metadata
        doc = stats_get_xml (STATS_ALL, NULL);

        return admin_send_response (doc, client, response, "listmounts.xsl");
    }
}


static int command_updatemetadata(client_t *client, source_t *source, int response)
{
    xmlDocPtr doc;
    xmlNodePtr node, srcnode;

    thread_rwlock_unlock (&source->lock);
    doc = xmlNewDoc(XMLSTR("1.0"));
    node = xmlNewDocNode(doc, NULL, XMLSTR("mcaster1stats"), NULL);
    srcnode = xmlNewChild(node, NULL, XMLSTR("source"), NULL);
    xmlSetProp(srcnode, XMLSTR("mount"), XMLSTR(source->mount));
    xmlDocSetRootElement(doc, node);

    return admin_send_response (doc, client, response, "updatemetadata.xsl");
}


#ifdef MY_ALLOC
static int command_alloc(client_t *client)
{
    xmlDocPtr doc = xmlNewDoc (XMLSTR("1.0"));
    xmlNodePtr rootnode = xmlNewDocNode(doc, NULL, XMLSTR("mcaster1stats"), NULL);
    avl_node *node;
    char value[25];

    xmlDocSetRootElement(doc, rootnode);

    snprintf (value, sizeof value, "%d", xmlMemUsed());
    xmlNewChild (rootnode, NULL, XMLSTR("libxml_mem"), XMLSTR(value));

    avl_tree_rlock (global.alloc_tree);
    node = avl_get_first (global.alloc_tree);
    while (node)
    {
        alloc_node *an = node->key;
        xmlNodePtr bnode = xmlNewChild (rootnode, NULL, XMLSTR("block"), NULL);
        xmlSetProp (bnode, XMLSTR("name"), XMLSTR(an->name));
        snprintf (value, sizeof value, "%d", an->count);
        xmlNewChild (bnode, NULL, XMLSTR("count"), XMLSTR(value));
        snprintf (value, sizeof value, "%d", an->allocated);
        xmlNewChild (bnode, NULL, XMLSTR("allocated"), XMLSTR(value));

        node = avl_get_next (node);
    }
    avl_tree_unlock (global.alloc_tree);

    return admin_send_response (doc, client, RAW, "stats.xsl");
}
#endif

