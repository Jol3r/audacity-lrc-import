/*
 * lrc.test.js — 解析器单元测试（Node.js，无依赖）
 * 运行：node tests/lrc.test.js
 */
"use strict";
const assert = require("assert");
const path = require("path");
const { parseLrc, isCreditLine, fracToMs } = require(path.join(__dirname, "..", "lrc.js"));

let passed = 0, failed = 0;
function test(name, fn) {
    try { fn(); passed++; console.log("  ok  " + name); }
    catch (e) { failed++; console.log("FAIL  " + name + "\n      " + String(e.message || e).split("\n")[0]); }
}

console.log("== 基本解析 ==");
test("单行时间戳与文字", () => {
    const r = parseLrc("[00:12.34]你好世界");
    assert.strictEqual(r.labels.length, 1);
    assert.strictEqual(r.labels[0].start, 12.34);
    assert.strictEqual(r.labels[0].text, "你好世界");
});
test("小数位 1/2/3 位都按毫秒正确换算", () => {
    assert.strictEqual(fracToMs("3"), 300);
    assert.strictEqual(fracToMs("34"), 340);
    assert.strictEqual(fracToMs("345"), 345);
    const r = parseLrc("[00:01.5]a\n[00:02.25]b\n[00:03.125]c");
    assert.deepStrictEqual(r.labels.map(l => l.start), [1.5, 2.25, 3.125]);
});
test("区域标签：end = 下一行时间戳（含空时间戳行）", () => {
    const r = parseLrc("[00:10.00]一\n[00:15.00]二\n[00:20.00]");
    assert.strictEqual(r.labels.length, 2);
    assert.strictEqual(r.labels[0].end, 15);
    assert.strictEqual(r.labels[1].end, 20);
    assert.strictEqual(r.labels[1].estimatedEnd, false);
});
test("最后一句无后续时间戳 → 按上一句时长估算并标记 estimatedEnd", () => {
    const r = parseLrc("[00:10.00]一\n[00:15.00]二");
    assert.strictEqual(r.labels[1].end, 20);
    assert.strictEqual(r.labels[1].estimatedEnd, true);
    assert.strictEqual(r.labels[0].estimatedEnd, false);
});
test("maxEndMs 限制估算结束时间不超过工程长度", () => {
    const r = parseLrc("[00:10.00]一\n[00:15.00]二", { maxEndMs: 17000 });
    assert.strictEqual(r.labels[1].end, 17);
    assert.strictEqual(r.labels[1].estimatedEnd, true);
});
test("CRLF / LF / 无结尾换行 结果一致", () => {
    const a = parseLrc("[00:01.00]甲\r\n[00:02.00]乙\r\n");
    const b = parseLrc("[00:01.00]甲\n[00:02.00]乙");
    assert.deepStrictEqual(a.labels, b.labels);
});
test("UTF-8 BOM 被忽略", () => {
    const r = parseLrc("\uFEFF[00:01.00]甲");
    assert.strictEqual(r.labels[0].text, "甲");
});

console.log("== 署名行与空行 ==");
test("开头带冒号的短行视为署名，默认不写入标签", () => {
    const r = parseLrc("[00:00.000] 作词 : 某人\n[00:01.000]作曲：某人\n[00:02.000]编曲：某人\n[00:05.000]第一句歌词");
    assert.strictEqual(r.labels.length, 1);
    assert.strictEqual(r.labels[0].text, "第一句歌词");
    assert.strictEqual(r.labels[0].start, 5);
    assert.strictEqual(r.credits.length, 3);
});
test("署名之后的带冒号行不算署名（保留为歌词）", () => {
    const r = parseLrc("[00:00.00]作词：甲\n[00:05.00]第一句\n[00:10.00]他说：你好");
    assert.strictEqual(r.labels.length, 2);
    assert.strictEqual(r.labels[1].text, "他说：你好");
});
test("includeCredits: true 时署名也写成标签", () => {
    const r = parseLrc("[00:00.00]作词：甲\n[00:05.00]第一句", { includeCredits: true });
    assert.strictEqual(r.labels.length, 2);
});
test("空时间戳只用于收尾，不单独成标签", () => {
    const r = parseLrc("[00:10.00]一\n[00:12.00]\n[00:20.00]二\n[00:25.00]");
    assert.strictEqual(r.labels.length, 2);
    assert.strictEqual(r.labels[0].end, 12);
    assert.strictEqual(r.labels[1].end, 25);
});
test("isCreditLine 判定", () => {
    assert.strictEqual(isCreditLine("作词 : 甲"), true);
    assert.strictEqual(isCreditLine("编曲：乙"), true);
    assert.strictEqual(isCreditLine("这一行是正文"), false);
    assert.strictEqual(isCreditLine(""), false);
});

console.log("== 元数据 / 扩展语法 ==");
test("[ti:]/[ar:] 等元数据行不产生标签", () => {
    const r = parseLrc("[ti:歌名]\n[ar:歌手]\n[al:专辑]\n[by:某人]\n[00:01.00]歌词");
    assert.strictEqual(r.labels.length, 1);
    assert.strictEqual(r.meta.ti, "歌名");
    assert.strictEqual(r.meta.ar, "歌手");
    assert.strictEqual(r.counts.metadata, 4);
});
test("[offset:500] 正值让歌词提前 0.5 秒；负值延后", () => {
    const a = parseLrc("[offset:500]\n[00:10.00]一");
    assert.strictEqual(a.labels[0].start, 9.5);
    const b = parseLrc("[offset:-500]\n[00:10.00]一");
    assert.strictEqual(b.labels[0].start, 10.5);
    const c = parseLrc("[offset:0]\n[00:10.00]一");
    assert.strictEqual(c.labels[0].start, 10);
});
test("多时间戳一行：[00:10.00][01:10.00]副歌 → 两条标签", () => {
    const r = parseLrc("[00:10.00][01:10.00]副歌\n[00:20.00]下一句");
    assert.strictEqual(r.labels.length, 3);
    // 最后一条（70s 的副歌）没有下一时间戳：结束 = 开始 + 上一句时长（70-20=50s）→ 120s
    assert.deepStrictEqual(r.labels.map(l => [l.start, l.end, l.text]), [
        [10, 20, "副歌"], [20, 70, "下一句"], [70, 120, "副歌"],
    ]);
    assert.strictEqual(r.labels[2].estimatedEnd, true);
});
test("乱序时间戳被按时间排序", () => {
    const r = parseLrc("[00:20.00]乙\n[00:10.00]甲");
    assert.deepStrictEqual(r.labels.map(l => l.text), ["甲", "乙"]);
});
test("增强型 LRC 的逐字时间标签 <mm:ss.xx> 被去掉，只留文字", () => {
    const r = parseLrc("[00:10.00]<00:10.00>你<00:10.50>好<00:11.00>呀");
    assert.strictEqual(r.labels[0].text, "你好呀");
});
test("制表符替换为空格（不破坏标签文件的三列结构）", () => {
    const r = parseLrc("[00:10.00]你\t好");
    assert.strictEqual(r.labels[0].text, "你 好");
});
test("文字首尾空白被裁剪", () => {
    const r = parseLrc("[00:10.00]   你好   ");
    assert.strictEqual(r.labels[0].text, "你好");
});

console.log("== 异常 / 空输入 ==");
test("没有时间戳的文件 → 0 条标签并有警告", () => {
    const r = parseLrc("这是一段纯文本歌词\n没有时间戳");
    assert.strictEqual(r.labels.length, 0);
    assert.ok(r.warnings.length > 0);
});
test("只有署名行 → 0 条标签并有警告", () => {
    const r = parseLrc("[00:00.00]作词：甲\n[00:01.00]作曲：乙");
    assert.strictEqual(r.labels.length, 0);
    assert.ok(r.warnings.length > 0);
});
test("空字符串不抛异常", () => {
    const r = parseLrc("");
    assert.strictEqual(r.labels.length, 0);
});
test("非字符串抛异常", () => {
    assert.throws(() => parseLrc(null));
});
test("所有标签 end >= start，且不重叠", () => {
    const r = parseLrc("[00:00.00]作词：甲\n[00:05.00]一\n[00:08.00]\n[00:10.00]二\n[00:12.00]三");
    for (const l of r.labels) assert.ok(l.end >= l.start);
    for (let i = 0; i + 1 < r.labels.length; i++) assert.ok(r.labels[i].end <= r.labels[i + 1].start + 1e-9);
});

console.log("\n结果: " + passed + " 通过, " + failed + " 失败");
process.exit(failed ? 1 : 0);
