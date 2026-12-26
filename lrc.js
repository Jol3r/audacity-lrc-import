/*
 * lrc.js — LRC 歌词解析器（纯 JavaScript，无依赖）
 *
 * 供「LRC 歌词导入」Audacity 扩展（main.js）使用；也可在 Node.js 里单独 require 做测试。
 *
 * 解析规则
 * --------
 *   [mm:ss.xx] 文字          一行一句歌词；小数部分 1~3 位都接受（.3 → 300ms，.34 → 340ms）
 *   [mm:ss.xx][mm:ss.xx]文字 同一句歌词有多个时间戳时，每个时间戳各生成一条标签
 *   [ti:..] [ar:..] [offset:..] …   元数据标签；offset 单位为毫秒，正值让全部歌词提前（时间 -= offset）
 *   <mm:ss.xx>               增强型 LRC 的逐字时间标签，解析时去掉，只保留文字
 *   [00:12.00]（空文字）      不生成标签，只作为上一句歌词的结束时间
 *   开头连续带冒号的短行（作词/作曲/编曲/演唱…）视为署名，默认不写入标签（options.includeCredits = true 可保留）
 *
 * 输出
 * ----
 *   每句歌词一个“区域标签”：start = 本句时间戳，end = 下一行（任意一行）的时间戳；
 *   最后一句后面没有时间戳时：end = start + 上一句的时长（估算，estimatedEnd = true）。
 *   传入 options.maxEndMs（工程总时长）时，估算出的结束时间不会超过工程长度。
 */
(function () {
    "use strict";

    var TIME_RE = /^\[(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?\]/;
    var META_RE = /^\[([a-zA-Z][a-zA-Z0-9_-]*):(.*)\]$/;
    var WORD_RE = /<\d{1,3}:\d{1,2}(?:[.:]\d{1,3})?>/g;
    var CREDIT_MAX_LEN = 40;

    function trim(s) {
        return s.replace(/^\s+|\s+$/g, "");
    }

    /* 小数部分 → 毫秒：右侧补零到 3 位 */
    function fracToMs(frac) {
        if (!frac) { return 0; }
        if (frac.length === 1) { return parseInt(frac, 10) * 100; }
        if (frac.length === 2) { return parseInt(frac, 10) * 10; }
        return parseInt(frac, 10);
    }

    /* 开头署名行的判定：短、且带冒号（全角或半角） */
    function isCreditLine(text) {
        if (typeof text !== "string") { return false; }
        if (text.length > CREDIT_MAX_LEN) { return false; }
        return /[:：]/.test(text);
    }

    function parseLrc(text, options) {
        options = options || {};
        if (typeof text !== "string") {
            throw new Error("LRC 内容不是文本");
        }
        if (text.length && text.charCodeAt(0) === 0xFEFF) {
            text = text.slice(1);
        }
        var lines = text.replace(/\r\n?/g, "\n").split("\n");
        var meta = {};
        var raw = [];
        var stat = { lines: lines.length, metadata: 0, blank: 0, untimed: 0, timed: 0 };
        var seq = 0;
        var i, line, mm, rest, times, tm, ms, body, t;

        for (i = 0; i < lines.length; i++) {
            line = trim(lines[i]);
            if (!line) { stat.blank++; continue; }

            mm = META_RE.exec(line);
            if (mm) {
                meta[mm[1].toLowerCase()] = trim(mm[2]);
                stat.metadata++;
                continue;
            }

            /* 一行可以带多个时间戳：[00:12.00][01:20.00]副歌 */
            rest = line;
            times = [];
            while ((tm = TIME_RE.exec(rest)) !== null) {
                ms = (parseInt(tm[1], 10) * 60 + parseInt(tm[2], 10)) * 1000 + fracToMs(tm[3] || "");
                times.push(ms);
                rest = rest.slice(tm[0].length);
            }
            if (!times.length) { stat.untimed++; continue; }

            /* 去掉增强型 LRC 的逐字时间标签 <mm:ss.xx>，只留文字；制表符换成空格 */
            body = trim(rest.replace(WORD_RE, "").replace(/\t/g, " "));

            for (t = 0; t < times.length; t++) {
                raw.push({ ms: times[t], text: body, seq: seq++, line: i + 1 });
            }
            stat.timed++;
        }

        /* [offset:毫秒]：正值让歌词整体提前 */
        var offsetMs = 0;
        if (meta.offset !== undefined) {
            var ov = parseInt(trim(meta.offset), 10);
            if (!isNaN(ov)) { offsetMs = ov; }
        }
        if (offsetMs !== 0) {
            for (i = 0; i < raw.length; i++) {
                raw[i].ms = Math.max(0, raw[i].ms - offsetMs);
            }
        }

        /* 按时间排序（同一毫秒保持原始顺序） */
        raw.sort(function (a, b) { return (a.ms - b.ms) || (a.seq - b.seq); });
        var entries = raw;

        /* 开头连续的署名行 */
        var credits = [];
        var headerOpen = true;
        var emptyCount = 0;
        for (i = 0; i < entries.length; i++) {
            var e = entries[i];
            if (!e.text) { emptyCount++; continue; }
            if (headerOpen && isCreditLine(e.text)) { credits.push(e); continue; }
            headerOpen = false;
        }

        /* 正文条目（或保留署名时的全部非空条目） */
        var lyricEntries = [];
        for (i = 0; i < entries.length; i++) {
            e = entries[i];
            if (!e.text) { continue; }
            if (!options.includeCredits && credits.indexOf(e) >= 0) { continue; }
            lyricEntries.push(e);
        }

        var labels = [];
        for (i = 0; i < lyricEntries.length; i++) {
            e = lyricEntries[i];
            var idx = entries.indexOf(e);
            var endMs, estimated = false;
            if (idx + 1 < entries.length) {
                endMs = entries[idx + 1].ms;
            } else {
                var gap = idx > 0 ? (e.ms - entries[idx - 1].ms) : 0;
                if (!(gap > 0)) { gap = 5000; }
                endMs = e.ms + gap;
                estimated = true;
            }
            if (options.maxEndMs !== undefined && options.maxEndMs !== null &&
                isFinite(options.maxEndMs) && endMs > options.maxEndMs && options.maxEndMs > e.ms) {
                endMs = options.maxEndMs;
                estimated = true;
            }
            labels.push({
                start: e.ms / 1000,
                end: endMs / 1000,
                startMs: e.ms,
                endMs: endMs,
                text: e.text,
                estimatedEnd: estimated
            });
        }

        var creditList = [];
        for (i = 0; i < credits.length; i++) {
            creditList.push({ ms: credits[i].ms, text: credits[i].text });
        }

        var warnings = [];
        if (!entries.length) {
            warnings.push("文件里没有找到任何 [mm:ss] 形式的时间戳。");
        } else if (!labels.length) {
            warnings.push("文件里只有署名行或空时间戳，没有可导入的歌词正文。");
        }

        return {
            meta: meta,
            offsetMs: offsetMs,
            labels: labels,
            credits: creditList,
            counts: {
                lines: stat.lines,
                timedEntries: entries.length,
                lyrics: labels.length,
                credits: credits.length,
                empty: emptyCount,
                metadata: stat.metadata,
                untimed: stat.untimed,
                blank: stat.blank
            },
            warnings: warnings
        };
    }

    exports.parseLrc = parseLrc;
    exports.isCreditLine = isCreditLine;
    exports.fracToMs = fracToMs;
    exports.version = "1.0.0";
}());
