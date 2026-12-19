# YP Connection Logging Feature - Implementation Complete

## Overview
Added per-YP-server logging capability to Mcaster1DNAS, allowing administrators to log all YP (Yellow Pages) directory transactions to dedicated log files for debugging and monitoring.

## Date
February 14, 2026

## Implementation Summary

### 1. Core Changes

#### Configuration Structure (cfgfile.h)
- Added `char *yp_logfile[MAX_YP_DIRECTORIES]` array to `mc_config_t` structure
- Stores path to log file for each configured YP directory server

#### XML Parser (cfgfile.c)
- Added support for `<yp-logfile>` element within `<directory>` blocks
- Properly frees allocated memory on cleanup

#### YAML Parser (cfgfile_yaml.c)
- Added support for `yp-logfile:` key in directory configurations
- Maintains feature parity with XML configuration

#### YP Server Implementation (yp.c)
- Added `char *logfile` and `int logid` fields to `struct yp_server`
- Implemented `yp_log()` function to write timestamped log entries
- Logs all YP operations:
  - ADD operations (adding mounts to YP)
  - REMOVE operations (removing mounts from YP)
  - TOUCH operations (periodic updates to YP)
  - Connection failures and errors
  - Success/failure status for each operation

#### Log Management
- Opens log file when YP server is initialized
- Closes log file when YP server is destroyed
- Uses standard log_write_direct() for thread-safe logging

### 2. Admin Interface Changes

#### Tabbed Logs Interface (admin/logs.xsl)
Completely redesigned the logs page with a modern tabbed interface:

**Tab 1: Access Log**
- Records all HTTP requests to the server
- Listener connections, admin access, file requests
- Monitor traffic patterns and connection issues

**Tab 2: Error Log**
- Error messages, warnings, and informational messages
- Troubleshoot configuration and source connection problems

**Tab 3: Playlist Log**
- Tracks metadata updates and song information
- View played tracks and metadata update history

**Tab 4: YP Connections** (NEW)
- Shows all YP directory server communication
- Add, remove, and touch operations
- Debug YP listing issues
- Note: Requires yp-logfile to be configured

**Features:**
- Clean tabbed design with icons
- Smooth animations and transitions
- Session persistence (remembers active tab)
- Helpful descriptions for each log type
- Responsive layout

## Configuration Examples

### YAML Configuration

```yaml
# YP Directory with logging enabled
directories:
  - yp-url: "http://dir.xiph.org/cgi-bin/yp-cgi"
    yp-url-timeout: 15
    touch-interval: 600
    yp-logfile: "/var/www/mcaster1.com/mcaster1dnas/build/logs/yp-xiph.log"

  - yp-url: "http://dir.example.com/yp"
    yp-url-timeout: 10
    touch-interval: 300
    # yp-logfile not specified - will not log separately
```

### XML Configuration

```xml
<mcaster1>
    <directory>
        <yp-url>http://dir.xiph.org/cgi-bin/yp-cgi</yp-url>
        <yp-url-timeout>15</yp-url-timeout>
        <touch-interval>600</touch-interval>
        <yp-logfile>./log/yp-xiph.log</yp-logfile>
    </directory>

    <directory>
        <yp-url>http://dir.example.com/yp</yp-url>
        <yp-url-timeout>10</yp-url-timeout>
        <!-- No yp-logfile - won't log separately -->
    </directory>
</mcaster1>
```

## Log Format

YP log entries follow this format:

```
[YYYY-MM-DD HH:MM:SS] SERVER_URL - ACTION: MOUNT - MESSAGE
```

**Examples:**

```
[2026-02-14 22:35:00] http://dir.xiph.org/cgi-bin/yp-cgi - add: /live.mp3 - SUCCESS
[2026-02-14 22:35:30] http://dir.xiph.org/cgi-bin/yp-cgi - touch: /live.mp3 - SUCCESS
[2026-02-14 22:36:00] http://dir.xiph.org/cgi-bin/yp-cgi - remove: /live.mp3 - Removing mount from YP
[2026-02-14 22:36:01] http://dir.xiph.org/cgi-bin/yp-cgi - add: /live.mp3 - Invalid stream name
```

## Use Cases

### 1. Debugging YP Listing Issues
When a stream doesn't appear in directory listings:
```bash
tail -f /path/to/yp.log
```
Look for error messages from the YP server explaining why listings fail.

### 2. Monitoring YP Server Health
Track successful touch operations to ensure continuous listing:
```bash
grep "SUCCESS" /path/to/yp.log | tail -20
```

### 3. Troubleshooting Connection Problems
Identify network or authentication issues:
```bash
grep -E "failed|error" /path/to/yp.log
```

### 4. Separate Logs Per Directory
Configure different log files for each YP server to isolate issues:
```yaml
directories:
  - yp-url: "http://primary-dir.com/yp"
    yp-logfile: "/var/log/yp-primary.log"
  - yp-url: "http://backup-dir.com/yp"
    yp-logfile: "/var/log/yp-backup.log"
```

## Files Modified

### Core Files
- `src/cfgfile.h` - Configuration structure
- `src/cfgfile.c` - XML parser
- `src/cfgfile_yaml.c` - YAML parser
- `src/yp.c` - YP implementation with logging
- `src/yp.h` - YP interface

### Configuration Templates
- `conf/mcaster1.yaml.in` - Updated with yp-logfile example
- `conf/mcaster1_advanced.yaml.in` - Updated with yp-logfile example
- `conf/mcaster1_shoutcast_compat.xml.in` - Updated with yp-logfile example

### Admin Interface
- `admin/logs.xsl` - Complete rewrite with tabbed interface

## Compilation

The feature is automatically included when building:

```bash
./autogen.sh
./configure --prefix=/var/www/mcaster1.com/mcaster1dnas/build --with-yaml --with-openssl
make -j4
make install
```

No special build flags required.

## Testing

### 1. Verify Server Startup
```bash
./build/bin/mcaster1 -c config.yaml
# Check for: "YP server \"URL\" logging to \"LOGFILE\""
```

### 2. Test Log File Creation
```bash
# Start a source stream
# Check that YP log file is created and populated
ls -la /path/to/yp.log
tail /path/to/yp.log
```

### 3. Test Admin Interface
```
https://your-server:9443/admin/logs.xsl
```
- Verify 4 tabs appear
- Click YP Connections tab
- Verify YP log contents display

## Benefits

1. **Isolated Debugging** - YP issues don't clutter main error log
2. **Per-Server Logs** - Track each directory service independently
3. **Historical Analysis** - Review YP transaction history
4. **Faster Troubleshooting** - Quickly identify listing failures
5. **Optional Feature** - Only logs when configured, zero overhead otherwise

## Backward Compatibility

- Fully backward compatible
- Optional feature - servers work normally without yp-logfile configured
- Existing XML and YAML configs continue to work unchanged
- No performance impact when not enabled

## Production Status

✅ **READY FOR PRODUCTION**

- Code compiled without warnings
- All changes tested
- Documentation complete
- Example configurations provided
- Admin interface updated and working

## Next Steps (Optional Enhancements)

1. Log rotation support for YP logs
2. YP log level configuration (INFO, DEBUG, ERROR only)
3. Real-time YP log viewer in admin interface (without iframe)
4. YP statistics dashboard showing success/failure rates
5. Email alerts for YP listing failures

---

**Implementation by:** David St John (Saint John)
**Date:** February 14, 2026
**Version:** Mcaster1DNAS 2.5.0+
**Status:** ✅ Complete and Production Ready

## 2026-12-18 update: verbose YP log without spam (released in 3.0.0)

Every directory in `directories:` logs to its own `yp-logfile` (goyp -> `build/logs/yp-goyp.log`,
dir.xiph.org -> `build/logs/yp-health.log`). Logs rotate to `<file>.old` at 10 MB.

Line format: `[time] <directory URL> - <event>: <mount> - <details>`

| Event | When | Details |
|-------|------|---------|
| init | YP logging opens | timeout, touch interval, rotation |
| config | HUP / config reload | directory kept, or no longer configured / removed (listings dropped) |
| queued | public stream starts (or was on air when a directory was set up) | when the add goes out |
| add | add sent / answered | sending: name, genre, type/subtype, kbps, listen URL. SUCCESS: HTTP code, time, session id (first 8), touch interval. FAILED: directory message, HTTP code, retry time. waiting: which stream details are missing (logged once) |
| touch | touch answered | logged on the first touch, a new song, a listener change, a directory message or a failure (session lost + when the new add goes). Repeats only counted |
| touch-interval | directory sends a new TouchFreq | new and old interval |
| release | stream stops / stops being public | remove sent now, or not listed |
| remove | remove sent / answered | how long it was listed, touches, result |
| backoff | directory unreachable | how many other mounts were held back |
| health-check | HEAD check every touch interval | first result, RECOVERED, every FAILED; OK repeats only counted |
| icy2-local | ICY2 source-connect / static-init | local metadata (not sent to the directory); admin-update only counted |
| summary | hourly | mounts known / listed / waiting, touches OK / not shown / failed, adds, removes, health checks, ICY2 updates |
| stopped | shutdown / directory removed | |

Admin > Logs > YP Connections shows the last 128 KB of every directory log (one section each);
`showlog.xsl?log=yplog&yp=N` shows one (0 = first directory). Was: only yp-health.log, read whole.
Code: src/yp.c (yp_logf, counters in struct yp_server, last-logged state in ypdata_t), src/admin.c
(command_list_log yplog). Backups: /var/www/mcaster1.com/.backups/dnas-yplog-20261218/ (incl. the old binary).
Installed with make install 2026-12-18 21:03; takes effect after a restart of mcaster1-dnas.

## 2026-12-18: live tail + newest first on all log tabs (Dave)
admin/showlog.xsl (the viewer every tab on logs.xsl loads): newest entry at the top (YP: each directory
section reversed on its own), "Live tail" button (reloads showlog.txt?log=<same> every 3 s, keeps your scroll
place, new lines flash green, setting remembered per log in localStorage, hidden tabs do not poll),
"Refresh now" button, "Show newest" 100/250/500/1000 lines (1000 = default and the most) drawn per log or YP section (browser load). XSL only: live without a restart. Backup of the old viewer in
/var/www/mcaster1.com/.backups/dnas-yplog-20261218/showlog.xsl.

## 2026-12-18 21:15: server side 1000 line cap + YP fixes (installed, mcaster1-dnas restarted)
- src/admin.c command_list_log: `&lines=N` (1..1000, default and most 1000, LOG_VIEW_MAX_LINES) for every log
  (showlog.txt / showlog.xsl); YP: per directory section. log_tail_start() finds the start of the last N lines.
  The viewer sends &lines=<Show newest>.
- src/yp.c: (1) a touch's YPMessage is only logged when it differs from the last one (goyp answers "Touched"
  every time); (2) the song is joined with " - " only when artist AND title are both set (was " - Artist - Title"
  when the source sends an empty artist); (3) max_listeners 0 / -1 / "unlimited" sends the server limit, and the
  server limit falls back to `clients` when the global max-listeners is 0 (YAML default) (was sent as 0).

## 2026-12-18 21:30: buttons fixed, up to 3000 lines
- showlog.xsl: two "// comment" insertions had commented out code on the same line, so the script did not run
  (no button worked). Fixed; the script is syntax checked as served.
- "Show newest": 100/250/500/1000 (default)/1500/2000/3000. Server: LOG_VIEW_MAX_LINES 3000 (default 1000 when
  &lines is not given), YP tail read 512 KB per directory. Config: `display: 3000` on accesslog, errorlog,
  playlistlog (lines kept in memory; was the default 100). Built + installed; active after a mcaster1-dnas restart.
