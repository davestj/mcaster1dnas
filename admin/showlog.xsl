<xsl:stylesheet xmlns:xsl="http://www.w3.org/1999/XSL/Transform" version="1.0">
<xsl:output method="html" indent="yes" encoding="UTF-8" doctype-system="about:legacy-compat"/>
<!--
  Log viewer (one per tab on logs.xsl: accesslog, errorlog, playlistlog, yplog).
  2026-12-18 (Dave): newest entry at the TOP, and a "Live tail" button that reloads the log
  every 3 seconds from showlog.txt (same log, plain text) without reloading the page.
  YP logs have one section per directory ("===== url ====="): each section is reversed on its own.
  The live tail setting is remembered per log (localStorage). A tab that is not showing does not poll.
  Browser load: only the newest N lines are drawn ("Show newest", default 1000, most 3000, per YP section), the
  hidden copy of the first load is dropped after use, and a reload is skipped while the last one runs.
-->
<xsl:template match="/mcaster1stats">
<html lang="en">
<head>
    <meta charset="UTF-8"/>
    <meta name="viewport" content="width=device-width, initial-scale=1.0"/>
    <title>Mcaster1DNAS Log Viewer</title>
    <style>
        body { margin: 0; padding: 0.75rem 1rem 1rem; background: #f8fafc;
               font-family: 'SF Mono', 'Monaco', 'Menlo', 'Ubuntu Mono', monospace; font-size: 0.875rem; line-height: 1.5; }
        .bar { position: sticky; top: 0; z-index: 2; display: flex; flex-wrap: wrap; align-items: center; gap: 0.5rem;
               padding: 0.5rem 0; background: #f8fafc; font-family: system-ui, sans-serif; font-size: 0.85rem; }
        .bar button { font: inherit; font-weight: 600; padding: 0.35rem 0.8rem; border-radius: 0.4rem; cursor: pointer;
               border: 1px solid #1e40af; background: #fff; color: #1e40af; }
        .bar button[aria-pressed="true"] { background: #15803d; border-color: #15803d; color: #fff; }
        .bar select { font: inherit; padding: 0.3rem 0.4rem; border: 1px solid #1e40af; border-radius: 0.4rem; background: #fff; color: #0f172a; }
        .bar button:focus-visible { outline: 3px solid #f59e0b; outline-offset: 2px; }
        .dot { width: 0.6rem; height: 0.6rem; border-radius: 50%; background: #94a3b8; display: inline-block; }
        .live .dot { background: #16a34a; box-shadow: 0 0 0 3px rgba(22,163,74,.25); }
        .status { color: #334155; }
        .status.err { color: #b91c1c; font-weight: 600; }
        #log { margin: 0; padding: 1rem; background: #1e293b; color: #e2e8f0; border-radius: 0.5rem;
               overflow-x: auto; white-space: pre-wrap; word-wrap: break-word; }
        #log .ln { display: block; }
        #log .hd { display: block; color: #fbbf24; font-weight: 700; margin-top: 0.75rem; }
        #log .hd:first-child { margin-top: 0; }
        #log .new { background: rgba(34,197,94,.22); transition: background 2s; }
        #log .old { background: transparent; }
        #raw { display: none; }
    </style>
</head>
<body>
    <div class="bar" id="bar">
        <button type="button" id="live" aria-pressed="false" title="Reload this log every 3 seconds">Live tail: off</button>
        <button type="button" id="now" title="Reload this log once now">Refresh now</button>
        <label for="keep">Show newest</label>
        <select id="keep" title="How many lines the page keeps (fewer = lighter on the browser)">
            <option value="100">100 lines</option>
            <option value="250">250 lines</option>
            <option value="500">500 lines</option>
            <option value="1000" selected="selected">1000 lines</option>
            <option value="1500">1500 lines</option>
            <option value="2000">2000 lines</option>
            <option value="3000">3000 lines (most)</option>
        </select>
        <span class="dot" aria-hidden="true"></span>
        <span class="status" id="status" role="status" aria-live="polite">Newest entries at the top.</span>
    </div>
    <pre id="raw"><xsl:for-each select="/mcaster1stats"><xsl:for-each select="log"><xsl:value-of select="."/></xsl:for-each></xsl:for-each></pre>
    <div id="log" aria-label="Log entries, newest first"></div>
    <script type="text/javascript">
    //<![CDATA[
    (function () {
        'use strict';
        var params = new URLSearchParams(location.search);
        var logName = params.get('log') || '';
        var txtUrl = 'showlog.txt?log=' + encodeURIComponent(logName) + (params.get('yp') !== null ? '&yp=' + encodeURIComponent(params.get('yp')) : '');
        var key = 'mc1LiveTail:' + logName;
        var box = document.getElementById('log');
        var btn = document.getElementById('live');
        var bar = document.getElementById('bar');
        var status = document.getElementById('status');
        var timer = null, busy = false, lastTop = {}, lastText = '';
        var keepSel = document.getElementById('keep');
        var keyKeep = 'mc1LogKeep:' + logName;
        try { var k = localStorage.getItem(keyKeep); if (k && keepSel.querySelector('option[value="' + k + '"]')) { keepSel.value = k; } } catch (e) {}
        function keepN() { return Math.min(parseInt(keepSel.value, 10) || 1000, 3000); }   // default 1000, 3000 at most (Dave)

        function isHeader(l) { return /^===== .* =====$/.test(l); }

        // text -> sections [{head, lines(newest first)}]
        function parse(text) {
            var out = [], cur = { head: null, lines: [] };
            text.split(/\r?\n/).forEach(function (l) {
                if (isHeader(l)) {
                    if (cur.head !== null || cur.lines.length) { out.push(cur); }
                    cur = { head: l, lines: [] };
                } else if (l.trim() !== '') {
                    cur.lines.push(l);
                }
            });
            if (cur.head !== null || cur.lines.length) { out.push(cur); }
            var keep = keepN();
            out.forEach(function (s) {
                s.total = s.lines.length;
                if (s.lines.length > keep) { s.lines = s.lines.slice(s.lines.length - keep); }   // newest N only
                s.lines.reverse();
            });
            return out;
        }

        function render(text, mark) {
            var secs = parse(text), frag = document.createDocumentFragment(), added = 0;
            var fromBottom = document.documentElement.scrollHeight - window.scrollY;
            var atTop = window.scrollY < 40;
            secs.forEach(function (s, i) {
                var id = s.head || ('#' + i), prev = lastTop[id];
                if (s.head) { var h = document.createElement('span'); h.className = 'hd'; h.textContent = s.head; frag.appendChild(h); }
                var fresh = mark && prev !== undefined;
                s.lines.forEach(function (l) {
                    if (fresh && l === prev) { fresh = false; }
                    var d = document.createElement('span');
                    d.className = 'ln' + (fresh ? ' new' : '');
                    d.textContent = l;
                    if (fresh) { added++; }
                    frag.appendChild(d);
                });
                lastTop[id] = s.lines.length ? s.lines[0] : prev;
                if (s.total > s.lines.length) {
                    var m = document.createElement('span'); m.className = 'ln';
                    m.style.color = '#94a3b8';
                    m.textContent = '... ' + (s.total - s.lines.length) + ' older line(s) not shown (change "Show newest" to see more)';
                    frag.appendChild(m);
                }
            });
            if (!secs.length) { var e = document.createElement('span'); e.className = 'ln'; e.textContent = '(this log is empty)'; frag.appendChild(e); }
            box.textContent = '';
            box.appendChild(frag);
            if (!atTop) { window.scrollTo(0, document.documentElement.scrollHeight - fromBottom); }   // keep the reader's place
            setTimeout(function () { box.querySelectorAll('.new').forEach(function (n) { n.className = 'ln old'; }); }, 1500);
            return added;
        }

        function hiddenTab() {
            try { return window.frameElement && window.frameElement.offsetParent === null; } catch (e) { return false; }
        }

        function load(manual) {
            if (busy || (!manual && (document.hidden || hiddenTab()))) { return; }
            busy = true;
            // the server sends only that many lines (3000 at most)
            fetch(txtUrl + '&lines=' + keepN(), { credentials: 'same-origin', cache: 'no-store' }).then(function (r) {
                if (!r.ok) { throw new Error('HTTP ' + r.status); }
                return r.text();
            }).then(function (t) {
                lastText = t;
                var n = render(t, true);
                status.className = 'status';
                status.textContent = 'Updated ' + new Date().toLocaleTimeString() + (n ? ' - ' + n + ' new line' + (n === 1 ? '' : 's') : ' - no new lines') + '. Newest at the top.';
            }).catch(function (e) {
                status.className = 'status err';
                status.textContent = 'Could not reload the log (' + e.message + '). Trying again.';
            }).then(function () { busy = false; });
        }

        function setLive(on) {
            btn.setAttribute('aria-pressed', on ? 'true' : 'false');
            btn.textContent = on ? 'Live tail: ON' : 'Live tail: off';
            bar.classList.toggle('live', on);
            try { localStorage.setItem(key, on ? '1' : '0'); } catch (e) {}
            if (timer) { clearInterval(timer); timer = null; }
            if (on) { load(true); timer = setInterval(function () { load(false); }, 3000); }
        }

        btn.addEventListener('click', function () { setLive(btn.getAttribute('aria-pressed') !== 'true'); });
        document.getElementById('now').addEventListener('click', function () { load(true); });

        var raw = document.getElementById('raw');
        lastText = raw.textContent;
        raw.parentNode.removeChild(raw);          // drop the hidden full copy
        render(lastText, false);
        keepSel.addEventListener('change', function () {
            try { localStorage.setItem(keyKeep, keepSel.value); } catch (e) {}
            render(lastText, false);
        });
        var saved = null;
        try { saved = localStorage.getItem(key); } catch (e) {}
        if (saved === '1') { setLive(true); }
    }());
    //]]>
    </script>
</body>
</html>
</xsl:template>
</xsl:stylesheet>
