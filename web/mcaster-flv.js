/* mcaster-flv.js: live FLV (H.264 + AAC) playback in the browser for Mcaster1DNAS (2026-12-10).
 *
 * Browsers cannot play FLV. This reads the mount with fetch(), cuts it into FLV tags and
 * repackages them as fragmented MP4 for Media Source Extensions (one SourceBuffer per track).
 * No third-party code. Usage:
 *   var p = Mc1Flv.play(videoElement, '/mount', { onError: fn, onState: fn });
 *   p.stop();
 */
(function (root) {
    'use strict';

    var MS = root.ManagedMediaSource || root.MediaSource;

    /* ---------- MP4 box writer ---------- */
    function u32(n) { return [(n >>> 24) & 255, (n >>> 16) & 255, (n >>> 8) & 255, n & 255]; }
    function u16(n) { return [(n >>> 8) & 255, n & 255]; }
    function str(s) { var a = []; for (var i = 0; i < s.length; i++) a.push(s.charCodeAt(i)); return a; }
    function cat(parts) {
        var len = 0, i, o = 0, out;
        for (i = 0; i < parts.length; i++) len += parts[i].length;
        out = new Uint8Array(len);
        for (i = 0; i < parts.length; i++) { out.set(parts[i], o); o += parts[i].length; }
        return out;
    }
    function box(type) {
        var parts = [], i;
        for (i = 1; i < arguments.length; i++) {
            var p = arguments[i];
            parts.push(p instanceof Uint8Array ? p : new Uint8Array(p));
        }
        var body = cat(parts);
        return cat([new Uint8Array(u32(body.length + 8).concat(str(type))), body]);
    }
    function full(type, version, flags) {
        var args = [type, [version].concat(u32(flags).slice(1))];
        for (var i = 3; i < arguments.length; i++) args.push(arguments[i]);
        return box.apply(null, args);
    }
    var MATRIX = [].concat(u32(0x10000), u32(0), u32(0), u32(0), u32(0x10000), u32(0), u32(0), u32(0), u32(0x40000000));

    /* Picture size from the H.264 SPS inside avcC (2026-12-10): Firefox refuses a video track whose
     * tkhd says 0x0 ("Failed to open media"); Chrome ignored it. */
    function spsSize(avcc) {
        try {
            if (!avcc || avcc.length < 8 || (avcc[5] & 31) < 1) return null;
            var len = (avcc[6] << 8) | avcc[7], raw = avcc.subarray(8, 8 + len), b = [], i, z = 0;
            for (i = 1; i < raw.length; i++) {                        /* skip NAL header, drop 00 00 03 */
                if (z >= 2 && raw[i] === 3) { z = 0; continue; }
                b.push(raw[i]); z = raw[i] === 0 ? z + 1 : 0;
            }
            var pos = 0;
            function bit() { var v = (b[pos >> 3] >> (7 - (pos & 7))) & 1; pos++; return v; }
            function bits(n) { var v = 0; while (n--) v = v * 2 + bit(); return v; }
            function ue() { var zeros = 0; while (bit() === 0 && zeros < 32) zeros++; return (Math.pow(2, zeros) - 1) + bits(zeros); }
            function se() { var v = ue(); return (v & 1) ? (v + 1) / 2 : -v / 2; }
            var profile = bits(8); bits(16); ue();
            var chroma = 1;
            if ([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135].indexOf(profile) >= 0) {
                chroma = ue(); if (chroma === 3) bit();
                ue(); ue(); bit();
                if (bit()) {
                    for (i = 0; i < (chroma !== 3 ? 8 : 12); i++) {
                        if (!bit()) continue;
                        var last = 8, next = 8, size = i < 6 ? 16 : 64;
                        for (var j = 0; j < size; j++) { if (next !== 0) next = (last + se() + 256) % 256; last = next === 0 ? last : next; }
                    }
                }
            }
            ue();
            var poc = ue();
            if (poc === 0) ue();
            else if (poc === 1) { bit(); se(); se(); var n = ue(); for (i = 0; i < n; i++) se(); }
            ue(); bit();
            var wmb = ue() + 1, hmu = ue() + 1, frameMbsOnly = bit();
            if (!frameMbsOnly) bit();
            bit();
            var cl = 0, cr = 0, ct = 0, cb = 0;
            if (bit()) { cl = ue(); cr = ue(); ct = ue(); cb = ue(); }
            var cx = chroma === 0 ? 1 : (chroma === 3 ? 1 : 2);
            var cy = (chroma === 0 ? 1 : (chroma === 1 ? 2 : 1)) * (2 - frameMbsOnly);
            var w = wmb * 16 - cx * (cl + cr), h = (2 - frameMbsOnly) * hmu * 16 - cy * (ct + cb);
            return (w > 0 && h > 0 && w <= 8192 && h <= 8192) ? [w, h] : null;
        } catch (e) { return null; }
    }

    function initSegment(t) {
        var video = t.kind === 'video';
        var ftyp = box('ftyp', str('isom'), u32(0x200), str('isom'), str('iso6'), str('avc1'), str('mp41'));
        var mvhd = full('mvhd', 0, 0, u32(0), u32(0), u32(1000), u32(0), u32(0x10000), u16(0x100), u16(0),
            u32(0), u32(0), MATRIX, new Array(24).fill(0), u32(2));
        var tkhd = full('tkhd', 0, 3, u32(0), u32(0), u32(1), u32(0), u32(0), u32(0), u32(0), u16(0), u16(0),
            u16(video ? 0 : 0x100), u16(0), MATRIX, u32((t.width || 0) << 16), u32((t.height || 0) << 16));
        var mdhd = full('mdhd', 0, 0, u32(0), u32(0), u32(t.timescale), u32(0), u16(0x55c4), u16(0));
        var hdlr = full('hdlr', 0, 0, u32(0), str(video ? 'vide' : 'soun'), u32(0), u32(0), u32(0),
            str(video ? 'VideoHandler' : 'SoundHandler'), [0]);
        var xmhd = video ? full('vmhd', 0, 1, u16(0), u16(0), u16(0), u16(0)) : full('smhd', 0, 0, u16(0), u16(0));
        var dinf = box('dinf', full('dref', 0, 0, u32(1), full('url ', 0, 1)));
        var entry;
        if (video) {
            entry = box('avc1', new Array(6).fill(0), u16(1), u16(0), u16(0), new Array(12).fill(0),
                u16(t.width || 1280), u16(t.height || 720), u32(0x480000), u32(0x480000), u32(0), u16(1),
                new Array(32).fill(0), u16(0x18), u16(0xffff), box('avcC', t.config));
        } else {
            var asc = Array.prototype.slice.call(t.config);
            var dcd = [0x04, 13 + 2 + asc.length, 0x40, 0x15, 0, 0, 0].concat(u32(0), u32(0), [0x05, asc.length], asc);
            var es = [0x03, 3 + dcd.length + 3].concat(u16(1), [0], dcd, [0x06, 0x01, 0x02]);
            entry = box('mp4a', new Array(6).fill(0), u16(1), u32(0), u32(0), u16(t.channels || 2), u16(16),
                u16(0), u16(0), u32((t.samplerate || 44100) << 16), full('esds', 0, 0, es));
        }
        var stbl = box('stbl', full('stsd', 0, 0, u32(1), entry), full('stts', 0, 0, u32(0)),
            full('stsc', 0, 0, u32(0)), full('stsz', 0, 0, u32(0), u32(0)), full('stco', 0, 0, u32(0)));
        var trak = box('trak', tkhd, box('mdia', mdhd, hdlr, box('minf', xmhd, dinf, stbl)));
        var mvex = box('mvex', full('trex', 0, 0, u32(1), u32(1), u32(0), u32(0), u32(0)));
        return cat([ftyp, box('moov', mvhd, trak, mvex)]);
    }

    function fragment(t, samples, seq) {
        var n = samples.length, i, entries = [], size = 0;
        for (i = 0; i < n; i++) {
            var s = samples[i];
            entries = entries.concat(u32(s.dur), u32(s.data.length),
                u32(s.key ? 0x02000000 : 0x01010000), u32(s.cto || 0));
            size += s.data.length;
        }
        var build = function (off) {
            return box('moof', full('mfhd', 0, 0, u32(seq)),
                box('traf', full('tfhd', 0, 0x020000, u32(1)),
                    full('tfdt', 1, 0, u32(Math.floor(samples[0].dts / 4294967296)), u32(samples[0].dts >>> 0)),
                    full('trun', 0, 0xf01, u32(n), u32(off), entries)));
        };
        var moof = build(0);
        moof = build(moof.length + 8);
        var mdat = new Uint8Array(8 + size), o = 8;
        mdat.set(u32(8 + size).concat(str('mdat')), 0);
        for (i = 0; i < n; i++) { mdat.set(samples[i].data, o); o += samples[i].data.length; }
        return cat([moof, mdat]);
    }

    /* ---------- player ---------- */
    function play(video, url, opts) {
        opts = opts || {};
        var stopped = false, ctrl = root.AbortController ? new AbortController() : null;
        var ms = new MS(), tracks = {}, sbReady = false, seq = 1, buf = new Uint8Array(0), gotHeader = false;
        var pendingTags = [];
        var autoStarted = false;
        if (root.ManagedMediaSource && MS === root.ManagedMediaSource) video.disableRemotePlayback = true;
        video.src = URL.createObjectURL(ms);

        function state(s) { if (opts.onState) opts.onState(s); }
        /* Only the FIRST failure is reported (2026-12-10): after the browser drops the media source every
         * later call fails with InvalidStateError, which hid the real cause. The player then stops. */
        var failed = false;
        function fail(msg) {
            if (stopped || failed) return;
            failed = true;
            try { console.warn('Mc1Flv first error:', msg); } catch (e) {}
            stop();
            if (opts.onError) opts.onError(msg);
        }

        function track(kind) {
            if (!tracks[kind]) tracks[kind] = { kind: kind, queue: [], pending: null, out: [], sb: null, config: null };
            return tracks[kind];
        }
        function pump(t) {
            if (!t.sb || t.sb.updating || !t.out.length) return;
            try { t.sb.appendBuffer(t.out.shift()); }
            catch (e) {
                if (e.name === 'QuotaExceededError') trim(true); else fail('append (' + t.kind + '): ' + e.name + ' ' + e.message);
            }
        }
        function trim(force) {
            var now = video.currentTime;
            Object.keys(tracks).forEach(function (k) {
                var sb = tracks[k].sb;
                if (!sb || sb.updating || !sb.buffered.length) return;
                var start = sb.buffered.start(0);
                if (now - start > (force ? 5 : 40)) { try { sb.remove(start, now - (force ? 3 : 20)); } catch (e) {} }
            });
        }
        function setupBuffers() {
            var kinds = Object.keys(tracks).filter(function (k) { return tracks[k].config; });
            if (!kinds.length || ms.readyState !== 'open') return false;
            for (var i = 0; i < kinds.length; i++) {
                var t = tracks[kinds[i]], mime;
                if (t.kind === 'video') {
                    var c = t.config;
                    var wh = spsSize(c) || [1280, 720];
                    t.width = wh[0]; t.height = wh[1];
                    mime = 'video/mp4; codecs="avc1.' + [c[1], c[2], c[3]].map(function (b) { return ('0' + b.toString(16)).slice(-2); }).join('') + '"';
                    t.timescale = 1000;
                } else {
                    var a = t.config, ot = a[0] >> 3, sri = ((a[0] & 7) << 1) | (a[1] >> 7);
                    var rates = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350];
                    t.samplerate = rates[sri] || 44100; t.channels = (a[1] >> 3) & 15;
                    mime = 'audio/mp4; codecs="mp4a.40.' + (ot === 5 || ot === 29 ? ot : 2) + '"';
                    t.timescale = 1000;
                }
                if (!MS.isTypeSupported(mime)) { fail('This browser cannot play ' + mime); return false; }
                t.sb = ms.addSourceBuffer(mime);
                t.sb.addEventListener('updateend', (function (tt) { return function () { pump(tt); }; })(t));
                t.out.push(initSegment(t));
            }
            sbReady = true;
            return true;
        }
        function sample(kind, dts, data, key, cto) {
            var t = track(kind);
            if (kind === 'video' && !t.started) { if (!key) return; t.started = true; }
            var s = { dts: dts, data: data, key: key, cto: cto };
            if (t.pending) {
                t.pending.dur = Math.max(1, dts - t.pending.dts);
                if (dts < t.pending.dts || dts - t.pending.dts > 5000) t.pending.dur = t.lastDur || (kind === 'video' ? 33 : 23);
                t.lastDur = t.pending.dur;
                t.queue.push(t.pending);
            }
            t.pending = s;
        }
        function flush() {
            Object.keys(tracks).forEach(function (k) {
                var t = tracks[k];
                if (!t.sb || !t.queue.length) return;
                t.out.push(fragment(t, t.queue, seq++));
                t.queue = [];
                pump(t);
            });
            if (sbReady && video.buffered.length) {
                var end = video.buffered.end(video.buffered.length - 1);
                if (video.currentTime < video.buffered.start(0) || end - video.currentTime > 8) video.currentTime = Math.max(video.buffered.start(0), end - 1.5);
                if (!autoStarted && video.paused && !stopped) {     /* start once; a later pause is the listener's */
                    autoStarted = true;
                    var pr = video.play(); if (pr && pr.catch) pr.catch(function () {});
                }
            }
            trim(false);
        }
        function tag(type, ts, d) {
            if (type === 9 && d.length > 5) {
                if ((d[0] & 15) !== 7) return;                       /* AVC only */
                var key = (d[0] >> 4) === 1, pt = d[1];
                var cto = ((d[2] << 16) | (d[3] << 8) | d[4]); if (cto & 0x800000) cto -= 0x1000000;
                if (pt === 0) { track('video').config = d.subarray(5); return; }
                if (pt === 1) sample('video', ts, d.subarray(5), key, Math.max(0, cto));
            } else if (type === 8 && d.length > 2) {
                if ((d[0] >> 4) !== 10) return;                      /* AAC only */
                if (d[1] === 0) { track('audio').config = d.subarray(2); return; }
                sample('audio', ts, d.subarray(2), true, 0);
            }
        }
        function parse() {
            var o = 0;
            if (!gotHeader) {
                if (buf.length < 13) return;
                if (buf[0] !== 0x46 || buf[1] !== 0x4c || buf[2] !== 0x56) { fail('Not an FLV stream'); stop(); return; }
                o = 13; gotHeader = true;
            }
            while (buf.length - o >= 15) {
                var type = buf[o] & 0x1f, size = (buf[o + 1] << 16) | (buf[o + 2] << 8) | buf[o + 3];
                var ts = ((buf[o + 7] << 24) | (buf[o + 4] << 16) | (buf[o + 5] << 8) | buf[o + 6]) >>> 0;
                if (buf.length - o < 11 + size + 4) break;
                var d = buf.slice(o + 11, o + 11 + size);
                if (!sbReady && (type === 8 || type === 9)) pendingTags.push([type, ts, d]); else tag(type, ts, d);
                o += 11 + size + 4;
            }
            buf = buf.slice(o);
            if (!sbReady && pendingTags.length) {
                /* configs come first (server sends them in the stream header); set up once a media sample shows */
                var sawMedia = false;
                for (var i = 0; i < pendingTags.length; i++) {
                    var p = pendingTags[i];
                    if (p[0] === 9 && p[2][1] === 0) track('video').config = p[2].subarray(5);
                    else if (p[0] === 8 && p[2][1] === 0) track('audio').config = p[2].subarray(2);
                    else sawMedia = true;
                }
                if (sawMedia && setupBuffers()) {
                    pendingTags.forEach(function (p) { tag(p[0], p[1], p[2]); });
                    pendingTags = [];
                }
            }
            if (sbReady) flush();
        }
        function read() {
            state('connecting');
            fetch(url, { cache: 'no-store', signal: ctrl ? ctrl.signal : undefined }).then(function (r) {
                if (!r.ok || !r.body) throw new Error('HTTP ' + r.status);
                state('playing');
                var reader = r.body.getReader();
                function next() {
                    if (stopped) { try { reader.cancel(); } catch (e) {} return; }
                    reader.read().then(function (res) {
                        if (stopped) return;
                        if (res.done) { fail('The stream ended'); return; }
                        var nb = new Uint8Array(buf.length + res.value.length);
                        nb.set(buf, 0); nb.set(res.value, buf.length); buf = nb;
                        try { parse(); }
                        catch (e) { fail('processing: ' + (e.name || '') + ' ' + (e.message || e) + (e.stack ? ' @ ' + String(e.stack).split('\n')[1] : '')); return; }
                        next();
                    }).catch(function (e) { if (!stopped) fail('read: ' + (e.name || '') + ' ' + (e.message || 'error')); });
                }
                next();
            }).catch(function (e) { if (!stopped) fail(e.message || 'connect error'); });
        }
        function stop() {
            stopped = true;
            if (ctrl) try { ctrl.abort(); } catch (e) {}
            video.removeEventListener('error', onMediaError);
            try { if (ms.readyState === 'open') ms.endOfStream(); } catch (e) {}
            try { video.pause(); video.removeAttribute('src'); video.load(); } catch (e) {}
        }
        /* 2026-12-10: report WHY the browser gave up (decode error, closed source) instead of a bare retry */
        function onMediaError() {
            var e = video.error;
            if (e && !stopped) fail('video error ' + e.code + (e.message ? ': ' + e.message : ''));
        }
        video.addEventListener('error', onMediaError);
        ms.addEventListener('sourceclose', function () { if (!stopped) fail('media source closed by the browser'); });
        ms.addEventListener('sourceopen', read, { once: true });
        return { stop: stop };
    }

    root.Mc1Flv = { play: play, supported: !!MS };
})(window);
