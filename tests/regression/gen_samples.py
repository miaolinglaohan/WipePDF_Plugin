# -*- coding: utf-8 -*-
"""
WipePDF 一键清除回归样本生成器（以 111.pdf 前 3 页为底稿）。

用法:
    python -I gen_samples.py <底稿111.pdf> <输出目录>

每个样本 = 111.pdf 第 1~3 页（自带原始水印：第 1 页为单内容流，第 2、3 页为多内容流）
         + 一种“注入元素”。注入元素带唯一标记字符串（如 www.t02-small.org），
           核对脚本 check_results.py 按标记判断它是否被删除。

所有样本的期望结果写在 expected.json 中（基于 v1.10.2 规则推导）。
"""
import json
import os
import sys

import pymupdf as fitz


# ---------------------------------------------------------------------------
# 低层工具
# ---------------------------------------------------------------------------

def new_obj(doc, obj_src, stream=None):
    xref = doc.get_new_xref()
    doc.update_object(xref, obj_src)
    if stream is not None:
        doc.update_stream(xref, stream, compress=False)
    return xref


def add_page_resources(doc, page, fonts):
    """给页面 /Resources 注入测试用字体与 ExtGState（字典内联在页面上）。"""
    for name, xref in fonts["Font"].items():
        doc.xref_set_key(page.xref, f"Resources/Font/{name}", f"{xref} 0 R")
    for name, xref in fonts["ExtGState"].items():
        doc.xref_set_key(page.xref, f"Resources/ExtGState/{name}", f"{xref} 0 R")
    for name, xref in fonts.get("XObject", {}).items():
        doc.xref_set_key(page.xref, f"Resources/XObject/{name}", f"{xref} 0 R")


def append_stream_to_page(doc, page, data: bytes):
    """在页面 /Contents 数组末尾追加一条独立内容流（模拟“独立水印流”）。"""
    kind, val = doc.xref_get_key(page.xref, "Contents")
    xref = new_obj(doc, "<<>>", data)
    if kind == "array":
        new_val = val.rstrip("]") + f" {xref} 0 R]"
    else:
        new_val = f"[{val} {xref} 0 R]"
    doc.xref_set_key(page.xref, "Contents", new_val)


def append_into_single_stream(doc, page, data: bytes):
    """把内容追加进第 1 页唯一的内容流内部（模拟“与正文同一条流”，走 PDE 逐段判定）。"""
    kind, val = doc.xref_get_key(page.xref, "Contents")
    assert kind == "xref", "第 1 页应为单内容流"
    xref = int(val.split()[0])
    old = doc.xref_stream(xref)
    doc.update_stream(xref, old + b"\n" + data + b"\n")


def ucs2(s: str) -> bytes:
    return ("<" + s.encode("utf-16-be").hex().upper() + ">").encode("ascii")


def text_stream(marker_parts, size, x, y, gs=None, render=0, font="WPHelv", wrap_q=True):
    """生成一条只含文字的内容流。marker_parts: [(bytes字符串操作数), ...] 每项一个 Tj。"""
    lines = []
    if wrap_q:
        lines.append(b"q")
    if gs:
        lines.append(f"/{gs} gs".encode())
    lines.append(f"{render} Tr".encode())
    lines.append(f"/{font} {size} Tf".encode())
    lines.append(b"0 0 0 rg")
    lines.append(b"BT")
    lines.append(f"1 0 0 1 {x} {y} Tm".encode())
    for i, part in enumerate(marker_parts):
        if i > 0:
            lines.append(f"0 {-size * 1.3:.1f} Td".encode())
        lines.append(part + b" Tj")
    lines.append(b"ET")
    if wrap_q:
        lines.append(b"Q")
    return b"\n".join(lines)


def lit(s: str) -> bytes:
    return b"(" + s.encode("latin-1") + b")"


# ---------------------------------------------------------------------------
# 样本定义
# ---------------------------------------------------------------------------

def make_base(src):
    doc = fitz.open(src)
    doc.select([0, 1, 2])
    res = {}
    res["helv"] = new_obj(doc, "<</Type/Font/Subtype/Type1/BaseFont/Helvetica/Encoding/WinAnsiEncoding>>")
    desc = new_obj(doc, "<</Type/FontDescriptor/FontName/STSong-Light/Flags 6/FontBBox[-25 -254 1000 880]"
                        "/ItalicAngle 0/Ascent 880/Descent -120/CapHeight 880/StemV 93>>")
    cid = new_obj(doc, "<</Type/Font/Subtype/CIDFontType0/BaseFont/STSong-Light"
                       "/CIDSystemInfo<</Registry(Adobe)/Ordering(GB1)/Supplement 2>>"
                       f"/FontDescriptor {desc} 0 R/DW 1000>>")
    res["song"] = new_obj(doc, "<</Type/Font/Subtype/Type0/BaseFont/STSong-Light/Encoding/UniGB-UCS2-H"
                               f"/DescendantFonts[{cid} 0 R]>>")
    res["gs0"] = new_obj(doc, "<</Type/ExtGState/ca 0/CA 0>>")
    fonts = {"Font": {"WPHelv": res["helv"], "WPSong": res["song"]}, "ExtGState": {"WPgs0": res["gs0"]}}
    for page in doc:
        add_page_resources(doc, page, fonts)
    return doc, res


SAMPLES = []


def sample(code, title, expect, note=""):
    def deco(fn):
        SAMPLES.append({"code": code, "title": title, "expect": expect, "note": note, "fn": fn})
        return fn
    return deco


# expect: {标记: "removed" | "kept"}；所有样本还隐含：原始水印 www.biaozhun.org 应被删除、正文与链接不变。

@sample("T01", "原样底稿（111.pdf 前 3 页）", {})
def t01(doc, res):
    pass


@sample("T02", "隐形网址（透明度 0）但字号小（10pt），独立流", {"www.t02-small.org": "kept"},
        "字号守卫：小于 15.5pt 的网址不删")
def t02(doc, res):
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], text_stream([lit("www.t02-small.org")], 10, 300, 200, gs="WPgs0"))


@sample("T03", "渲染模式 3 的大号网址（OCR 惯用隐藏方式），独立流", {"www.t03-ocr.org": "kept"},
        "渲染模式 3 一律保护")
def t03(doc, res):
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], text_stream([lit("www.t03-ocr.org")], 30, 100, 300, render=3))


@sample("T04", "隐形大号网址与正文混在同一条流", {"www.t04-mix.org": "kept", "Chapter Four General Rules": "kept"},
        "纯度检查：流里有非水印文字就整条保留")
def t04(doc, res):
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], text_stream(
            [lit("www.t04-mix.org"), lit("Chapter Four General Rules")], 30, 100, 400, gs="WPgs0"))


@sample("T05", "可见小字号正文网址（10pt），独立流", {"see www.t05-body.org": "kept"},
        "正文脚注类网址不删")
def t05(doc, res):
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], text_stream([lit("see www.t05-body.org")], 10, 80, 120))


@sample("T06", "可见大号网址（30pt），独立流", {"www.t06-big.org": "removed"},
        "典型可见网址水印")
def t06(doc, res):
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], text_stream([lit("www.t06-big.org")], 30, 150, 500))


@sample("T07", "大标题里的网址（18pt，“Welcome to www.t07-title.cn”），独立流",
        {"Welcome to www.t07-title.cn": "kept"},
        "v1.10.3 起：网址前后混有普通单词，视为标题正文保留（第 1 页在正文流内，第 2、3 页为独立流）")
def t07(doc, res):
    append_into_single_stream(doc, doc[0], text_stream([lit("Welcome to www.t07-title.cn")], 18, 100, 650))
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], text_stream([lit("Welcome to www.t07-title.cn")], 18, 100, 650))


@sample("T08", "仿 OCR 文字层：渲染模式 3 的多行正文，其中一行含网址，独立流",
        {"www.t08-ocr.cn": "kept", "Scanned page text line one": "kept"},
        "OCR 层保护")
def t08(doc, res):
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], text_stream(
            [lit("Scanned page text line one"), lit("visit www.t08-ocr.cn for details"),
             lit("Scanned page text line three")], 12, 80, 450, render=3))


@sample("T09", "正文中出现中文推广词“关注微信公众号”（10pt 可见）",
        {"关注微信公众号": "kept"},
        "v1.10.3 起：中文推广词也要求字号 >= 15.5pt，正文小字保留（第 1 页在正文流内，第 2、3 页为独立流）")
def t09(doc, res):
    blk = text_stream([ucs2("关注微信公众号")], 10, 80, 160, font="WPSong")
    append_into_single_stream(doc, doc[0], blk)
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], blk)


@sample("T10", "网址水印放在 Form XObject 里，由“q … Do Q”包装流调用", {"www.t10-form.org": "removed"},
        "包装流 + 纯水印 Form")
def t10(doc, res):
    form = new_obj(doc, "<</Type/XObject/Subtype/Form/BBox[0 0 595 842]"
                        f"/Resources<</Font<</WPHelv {res['helv']} 0 R>>/ExtGState<</WPgs0 {res['gs0']} 0 R>>>>>>",
                   text_stream([lit("www.t10-form.org")], 35, 120, 380, gs="WPgs0"))
    for p in (1, 2):
        doc.xref_set_key(doc[p].xref, "Resources/XObject/WPFm", f"{form} 0 R")
        append_stream_to_page(doc, doc[p], b"q\n1 0 0 1 0 0 cm\n/WPFm Do\nQ")


@sample("T11", "包装流调用的是图片，且图片像素数据里恰好含“www.t11.cn”字节", {"IMAGE:WPIm": "kept"},
        "旧版会误删整条图片流；新版只认 Form，图片一律保留")
def t11(doc, res):
    w, h = 16, 4
    pix = (b"www.t11.cn" * 7)[: w * h]
    img = new_obj(doc, f"<</Type/XObject/Subtype/Image/Width {w}/Height {h}/ColorSpace/DeviceGray"
                       f"/BitsPerComponent 8/Length {len(pix)}>>", pix)
    for p in (1, 2):
        doc.xref_set_key(doc[p].xref, "Resources/XObject/WPIm", f"{img} 0 R")
        append_stream_to_page(doc, doc[p], b"q\n80 0 0 20 400 60 cm\n/WPIm Do\nQ")


@sample("T12", "第 1 页正文流内（逐段判定路径）注入 4 种网址",
        {"www.t12-body.org": "kept", "www.t12-inv.org": "kept",
         "www.t12-ocr.org": "kept", "www.t12-wm.org": "removed"},
        "可见小字→保留；透明 10pt→保留；渲染模式3 大字→保留；透明 30pt→删除")
def t12(doc, res):
    p0 = doc[0]
    append_into_single_stream(doc, p0, text_stream([lit("www.t12-body.org")], 10, 80, 200))
    append_into_single_stream(doc, p0, text_stream([lit("www.t12-inv.org")], 10, 80, 230, gs="WPgs0"))
    append_into_single_stream(doc, p0, text_stream([lit("www.t12-ocr.org")], 30, 80, 260, render=3))
    append_into_single_stream(doc, p0, text_stream([lit("www.t12-wm.org")], 30, 80, 300, gs="WPgs0"))


@sample("T13", "Form XObject 里既有网址也有正文，由包装流调用",
        {"www.t13-form.org": "kept", "Form Body Paragraph": "kept"},
        "Form 也要过纯度检查")
def t13(doc, res):
    form = new_obj(doc, "<</Type/XObject/Subtype/Form/BBox[0 0 595 842]"
                        f"/Resources<</Font<</WPHelv {res['helv']} 0 R>>>>>>",
                   text_stream([lit("www.t13-form.org"), lit("Form Body Paragraph")], 30, 120, 560))
    for p in (1, 2):
        doc.xref_set_key(doc[p].xref, "Resources/XObject/WPFm2", f"{form} 0 R")
        append_stream_to_page(doc, doc[p], b"q\n/WPFm2 Do\nQ")


@sample("T14", "大号中文推广词“加群领取资料”（30pt 可见）",
        {"加群领取资料": "removed"},
        "反向验证：大字号中文推广水印仍能删除（第 1 页在正文流内，第 2、3 页为独立流）")
def t14(doc, res):
    blk = text_stream([ucs2("加群领取资料")], 30, 120, 420, font="WPSong")
    append_into_single_stream(doc, doc[0], blk)
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], blk)


@sample("T15", "只有网址的 18pt 文字“(www.t15-wm.cn)”",
        {"www.t15-wm.cn": "removed"},
        "反向验证：纯网址（带括号标点）仍按水印删除（第 1 页在正文流内，第 2、3 页为独立流）")
def t15(doc, res):
    blk = text_stream([lit("(www.t15-wm.cn)")], 18, 300, 700)
    append_into_single_stream(doc, doc[0], blk)
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], blk)


@sample("T16", "单词与网址粘连“Visitwww.t16-glue.cn”（18pt）",
        {"Visitwww.t16-glue.cn": "kept"},
        "\"www.\" 前粘着普通单词，视为正文保留（第 1 页在正文流内，第 2、3 页为独立流）")
def t16(doc, res):
    blk = text_stream([lit("Visitwww.t16-glue.cn")], 18, 100, 720)
    append_into_single_stream(doc, doc[0], blk)
    for p in (1, 2):
        append_stream_to_page(doc, doc[p], blk)


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    src, outdir = sys.argv[1], sys.argv[2]
    os.makedirs(outdir, exist_ok=True)
    expected = {}
    for s in SAMPLES:
        doc, res = make_base(src)
        s["fn"](doc, res)
        name = f"{s['code']}.pdf"
        doc.save(os.path.join(outdir, name), garbage=1, deflate=False)
        doc.close()
        expected[name] = {"title": s["title"], "note": s["note"], "expect": s["expect"]}
        print("生成", name, "-", s["title"])
    with open(os.path.join(outdir, "expected.json"), "w", encoding="utf-8") as f:
        json.dump(expected, f, ensure_ascii=False, indent=2)


if __name__ == "__main__":
    main()
