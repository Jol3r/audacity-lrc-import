/*
 * LRC 歌词导入 — Audacity 4 扩展入口
 *
 * 菜单：工具(T) → 导入 LRC 歌词…
 * 也可把 .lrc 文件直接拖进工程窗口（v1.0.2：同一份 lrc_import.dll 也是 Audacity 4.0.2 原生模块，
 * 启动时 ModuleDispatch(ModuleInitialize) 装好 OLE 拖放拦截——不用先按快捷键/先用菜单。
 *
 * 流程：
 *   1. 原生辅助 DLL（native/lrc_import.c → platform/windows/x86_64/lrc_import.dll）
 *      弹出系统“打开文件”对话框，读取用户选择的 .lrc 文本。
 *      —— 或：DLL 的 OLE 拖放拦截把拖入的 .lrc 路径放进待处理队列，这里直接取用（不弹对话框）。
 *   2. lrc.js 把 LRC 解析成 [{start, end, text}, …]。
 *   3. 通过 Audacity 4 官方扩展 API `Audacity.Project`：
 *        edit = Project.beginEdit("导入 LRC 歌词")
 *        track = edit.createLabelTrack(轨道名)
 *        track.addLabel(start, end, text)  × N
 *        edit.commit()
 *      创建一条新的标签轨道并写入全部歌词标签；一次 commit，整个操作可一步撤销。
 *   4. 4.0.2 的 commit 不通知轨道面板刷新（已实测确认），所以调用 DLL 的 refreshUi：
 *      异步地「撤销 → 重做」刚提交的这一步触发界面 reload，完成后显示结果提示。
 *
 * 只读文件、只往当前工程加标签轨道，不改音频、不改工程里的其他轨道。
 */

function main() {
    var Interactive = null;
    try {
        Interactive = require("MuseApi.Interactive");
    } catch (e) {
        Interactive = null;
    }
    if (!Interactive) {
        Interactive = api.interactive;
    }
    var Log = null;
    try { Log = require("MuseApi.Log"); } catch (e) { Log = api.log; }

    function info(text) {
        try { Interactive.info("LRC 歌词导入", text); } catch (e) {}
    }
    function error(text) {
        try { Interactive.error("LRC 歌词导入", text); } catch (e) {
            try { Log.error("lrc-import", text); } catch (e2) {}
        }
    }

    /* ---- 1. 原生库：文件对话框 / 拖放 / 读文件 ---- */
    var Native = null;
    try { Native = require("MuseApi.Native"); } catch (e) { Native = null; }
    var lib = Native ? Native.open("lrc_import") : null;
    if (!lib) {
        error("找不到原生组件 lrc_import.dll。\n\n请确认扩展完整解压（platform/windows/x86_64/lrc_import.dll 与 manifest.json 在一起），" +
              "并且当前是 64 位 Windows 上的 Audacity 4.0.x。");
        return;
    }

    /* 启动时原生模块已装好拖放拦截；这里只是一次幂等的确认/兜底（模块没被启用时也还能靠本动作启用）。
     * 装好后把 .lrc 拖进工程窗口就会触发本动作（DLL 用快捷键过桥）。失败也不影响菜单导入。 */
    try { lib.dispatch("installDropSupport", []); } catch (e) {}

    /* ---- 2. 取路径：拖放队列优先，否则弹文件选择对话框 ---- */
    var paths = [];
    var fromDrop = false;
    var dropped = "";
    try { dropped = String(lib.dispatch("takeDroppedPaths", [])); } catch (e) { dropped = ""; }
    if (dropped) {
        var parts = dropped.split("\n");
        for (var pi = 0; pi < parts.length; pi++) {
            if (parts[pi]) { paths.push(parts[pi]); }
        }
        fromDrop = paths.length > 0;
    }
    if (!fromDrop) {
        var path = "";
        try {
            path = lib.dispatch("pickFile", [lastDir || ""]);
        } catch (e) {
            error("打开文件对话框失败：\n" + String(e));
            return;
        }
        if (!path) {
            return; /* 用户取消 */
        }
        paths.push(path);
    }
    lastDir = paths[paths.length - 1].replace(/[\\/][^\\/]*$/, "");

    /* ---- 3. 逐个读文件 + 解析 ---- */
    var parser = require("lrc.js");
    var jobs = [];          /* {path, trackName, parsed} */
    var skipped = [];       /* 读不了或没有歌词的文件名 */
    for (var fi = 0; fi < paths.length; fi++) {
        var p = paths[fi];
        var baseName = p.replace(/^.*[\\/]/, "").replace(/\.[^.]+$/, "");
        var text = "";
        try {
            text = lib.dispatch("readText", [p]);
        } catch (e) {
            skipped.push(baseName + "（读取失败）");
            continue;
        }
        var parsed;
        try {
            parsed = parser.parseLrc(text, {});
        } catch (e) {
            skipped.push(baseName + "（解析失败）");
            continue;
        }
        if (!parsed.labels.length) {
            skipped.push(baseName + "（没有可导入的歌词）");
            continue;
        }
        jobs.push({ path: p, trackName: baseName || "LRC 歌词", parsed: parsed });
    }
    if (!jobs.length) {
        error("没有可导入的歌词。\n\n" +
              (skipped.length ? skipped.join("\n") : "没有找到 [mm:ss.xx] 时间戳。"));
        return;
    }

    /* ---- 4. 写入当前工程的标签轨道（一个 edit，一次 commit） ---- */
    var Project = require("Audacity.Project");
    var totalSeconds = NaN;
    try { totalSeconds = Project.totalTime(); } catch (e) { totalSeconds = NaN; }
    var maxEndMs = (isFinite(totalSeconds) && totalSeconds > 0) ? totalSeconds * 1000 : null;

    var edit = null;
    var added = 0;
    try {
        edit = Project.beginEdit("导入 LRC 歌词");
        if (!edit) {
            error("无法开始工程编辑（可能正在录音）。请停止录音后再试。");
            return;
        }
        for (var ji = 0; ji < jobs.length; ji++) {
            var job = jobs[ji];
            var track = edit.createLabelTrack(job.trackName);
            var labels = job.parsed.labels;
            for (var i = 0; i < labels.length; i++) {
                var lab = labels[i];
                var end = lab.end;
                if (maxEndMs !== null && end * 1000 > maxEndMs && maxEndMs > lab.startMs) {
                    end = maxEndMs / 1000;
                }
                if (!(end >= lab.start)) { end = lab.start; }
                var ok = track.addLabel(lab.start, end, lab.text);
                if (!ok) { throw new Error("第 " + (ji + 1) + " 个文件的第 " + (i + 1) + " 条标签被拒绝：" + lab.text); }
                added++;
            }
        }
        edit.commit();
        edit = null;
    } catch (e) {
        try { if (edit) { edit.abort(); } } catch (e2) {}
        error("写入标签轨道失败：\n" + String(e));
        return;
    }

    /* ---- 4.5 刷新轨道面板 + 结果提示 ----
     * Audacity 4.0.2 的 Audacity.Project commit() 只写入工程文档，没有通知轨道面板的列表模型，
     * 新轨道要等一次「撤销→重做」才会出现在画面上（保存后重开也正常）。
     * refreshUi 异步做：撤销 → 重做刚提交的这一步（触发 UndoManager 的变更检测重载界面），
     * 然后在定时器回调里用系统消息框显示 msg。
     * 此时撤销栈顶就是「导入 LRC 歌词」，所以不会影响之前的历史。
     * 注意：这一步必须在任何模态对话框之前发起；对话框一开，撤销会被静默吞掉。
     */
    var msg;
    if (jobs.length === 1) {
        var only = jobs[0];
        msg = "已导入 " + added + " 条歌词标签，轨道名：“" + only.trackName + "”。\n\n" +
              "• 歌词标签是“区域标签”：每条从该句时间戳到下一句时间戳。\n" +
              "• 可用 Ctrl+Z 一步撤销这次导入。\n" +
              "• 如果标签时间与音频错位：标签用的是 LRC 里的歌曲时间轴；若工程里的音频被裁剪或移动过，需要在标签编辑器里对齐。";
        var est1 = 0;
        for (var k = 0; k < only.parsed.labels.length; k++) { if (only.parsed.labels[k].estimatedEnd) { est1++; } }
        if (est1 > 0) { msg += "\n• 最后一句的结束时间是按上一句时长估算的，可自行微调。"; }
        if (only.parsed.credits.length) {
            msg += "\n• 已忽略开头 " + only.parsed.credits.length + " 行署名（作词/作曲/演唱等）。";
        }
    } else {
        msg = "已导入 " + jobs.length + " 个 LRC 文件，共 " + added + " 条歌词标签：\n";
        var estimated = 0, credits = 0;
        for (var jj = 0; jj < jobs.length; jj++) {
            msg += "• " + jobs[jj].trackName + "（" + jobs[jj].parsed.labels.length + " 条）\n";
            for (var kk = 0; kk < jobs[jj].parsed.labels.length; kk++) {
                if (jobs[jj].parsed.labels[kk].estimatedEnd) { estimated++; }
            }
            credits += jobs[jj].parsed.credits.length;
        }
        msg += "\n• 每个文件一条新标签轨道；Ctrl+Z 一步撤销整次导入。\n" +
               "• 歌词标签是“区域标签”：每条从该句时间戳到下一句时间戳。";
        if (estimated > 0) { msg += "\n• 各文件最后一句的结束时间按上一句时长估算。"; }
        if (credits > 0) { msg += "\n• 已忽略共 " + credits + " 行署名。"; }
    }
    if (skipped.length) {
        msg += "\n\n以下文件没有导入：\n" + skipped.join("\n");
    }

    var refreshResult = "";
    try {
        refreshResult = String(lib.dispatch("refreshUi", [msg]));
    } catch (e) { refreshResult = "exception"; }

    if (refreshResult === "scheduled") {
        return;   /* 由 DLL 的定时器在刷新完成后弹出 msg */
    }
    /* 回退：刷新没能发起（例如 Audacity 不在前台），直接提示。
     * 数据已写入工程：按一次 Ctrl+Z 再按 Ctrl+Shift+Z，或保存后重新打开工程，轨道就会出现。 */
    info(msg + "\n\n⚠ 轨道列表可能还没刷新：请按一次 Ctrl+Z 再按 Ctrl+Shift+Z，或保存后重新打开工程。");
}

/* 上一次选择文件所在目录（仅本次 Audacity 运行期间有效） */
var lastDir = "";
