# -*- coding: utf-8 -*-
"""
WipePDF 回归结果核对脚本。

用法:
    python -I check_results.py <输入目录(含 expected.json)> <输出目录(插件处理后的同名文件)> [报告.md]

对每个样本逐页检查：
  1. 原始水印 www.biaozhun.org 文字是否已删除；页面是否仍引用图案(Pattern)填充；
  2. 注入标记是否符合期望（removed / kept）；
  3. 正文是否完整：去掉水印与标记后的文字行，处理前后必须完全一致；
  4. 链接数量、图片数量处理前后一致。
"""
import json
import os
import re
import sys
from collections import Counter

import pymupdf as fitz

WM = "www.biaozhun.org"


def page_text(page):
    # MuPDF 默认会提取隐形文字（渲染模式 3、透明度 0），正好用来检查 OCR 层和隐形水印
    return page.get_text("text")


def pattern_refs(doc, page):
    n = 0
    for cx in page.get_contents():
        n += len(re.findall(rb"/[^\s/]+\s+scn", doc.xref_stream(cx) or b""))
    return n


def body_lines(text, markers):
    out = []
    for line in text.splitlines():
        s = line.strip()
        if not s or WM in s:
            continue
        if any(m in s for m in markers):
            continue
        out.append(s)
    return Counter(out)


def image_count(page):
    return len(page.get_image_info())


def check_one(name, spec, in_path, out_path):
    rows = []
    ok = True
    din, dout = fitz.open(in_path), fitz.open(out_path)
    markers = [m for m in spec["expect"] if not m.startswith("IMAGE:")]
    if din.page_count != dout.page_count:
        return False, [f"页数不一致：处理前 {din.page_count}，处理后 {dout.page_count}"]
    for i in range(din.page_count):
        pi, po = din[i], dout[i]
        ti, to = page_text(pi), page_text(po)
        pg = f"第{i + 1}页"
        # 1. 原始水印
        if WM in to:
            ok = False
            rows.append(f"{pg} ✗ 原始网址水印仍在（{to.count(WM)} 处）")
        pr_in, pr_out = pattern_refs(din, pi), pattern_refs(dout, po)
        if pr_out > 0:
            ok = False
            rows.append(f"{pg} ✗ 仍引用图案填充 {pr_out} 处（处理前 {pr_in}）")
        # 2. 注入标记
        for m, exp in spec["expect"].items():
            if m.startswith("IMAGE:"):
                continue
            if m not in ti:
                continue  # 该页未注入此标记
            present = m in to
            good = (exp == "kept" and present) or (exp == "removed" and not present)
            if not good:
                ok = False
            state = "保留" if present else "删除"
            want = "保留" if exp == "kept" else "删除"
            rows.append(f"{pg} {'✓' if good else '✗'} 「{m}」实际{state}，期望{want}")
        # 3. 正文完整
        bi, bo = body_lines(ti, markers), body_lines(to, markers)
        lost, extra = bi - bo, bo - bi
        if lost:
            ok = False
            sample = "；".join(list(lost.elements())[:5])
            rows.append(f"{pg} ✗ 正文丢失 {sum(lost.values())} 行，例如：{sample}")
        if extra:
            rows.append(f"{pg} ⚠ 处理后多出 {sum(extra.values())} 行文字（可能是文字重新分行，需人工确认）："
                        + "；".join(list(extra.elements())[:3]))
        # 4. 链接与图片
        li, lo = len(pi.get_links()), len(po.get_links())
        if li != lo:
            ok = False
            rows.append(f"{pg} ✗ 链接数量变化：{li} → {lo}")
        ii, io = image_count(pi), image_count(po)
        if ii != io:
            ok = False
            rows.append(f"{pg} ✗ 图片数量变化：{ii} → {io}")
    if not rows:
        rows.append("全部检查项符合期望")
    return ok, rows


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    indir, outdir = sys.argv[1], sys.argv[2]
    report = sys.argv[3] if len(sys.argv) > 3 else None
    with open(os.path.join(indir, "expected.json"), encoding="utf-8") as f:
        expected = json.load(f)
    lines = ["# WipePDF 一键清除回归结果", ""]
    summary = []
    for name, spec in expected.items():
        out_path = os.path.join(outdir, name)
        if not os.path.exists(out_path):
            summary.append((name, "缺少输出文件"))
            continue
        ok, rows = check_one(name, spec, os.path.join(indir, name), out_path)
        summary.append((name, "通过" if ok else "不通过"))
        lines.append(f"## {name} {spec['title']} —— {'通过' if ok else '不通过'}")
        if spec.get("note"):
            lines.append(f"> {spec['note']}")
        lines += [f"- {r}" for r in rows]
        lines.append("")
    head = ["| 样本 | 结果 |", "|---|---|"] + [f"| {n} | {r} |" for n, r in summary] + [""]
    text = "\n".join(lines[:2] + head + lines[2:])
    print(text)
    if report:
        with open(report, "w", encoding="utf-8") as f:
            f.write(text)


if __name__ == "__main__":
    main()
