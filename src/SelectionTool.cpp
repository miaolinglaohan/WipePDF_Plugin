#include "SelectionTool.h"
#include "WatermarkService.h"

#include <vector>
#include <string>
#include <cmath>
#include <algorithm>

namespace {

struct HighlightState {
    bool active = false;
    PDDoc pddoc = NULL;
    ASInt32 hitPageIndex = -1;
    ASFixedRect hitBBox = {0, 0, 0, 0};
    std::vector<wipepdf::WatermarkCandidate> candidates;
};

static HighlightState g_State;
static AVPageViewDrawProc g_DrawProc = NULL;

static void ClearHighlight(AVPageView pageView = NULL) {
    g_State.active = false;
    g_State.candidates.clear();
    g_State.pddoc = NULL;
    g_State.hitPageIndex = -1;

    if (pageView) {
        AVPageViewInvalidateRect(pageView, NULL);
        AVPageViewDrawNow(pageView);
    } else {
        AVDoc avDoc = AVAppGetActiveDoc();
        if (avDoc) {
            AVPageView pv = AVDocGetPageView(avDoc);
            if (pv) {
                AVPageViewInvalidateRect(pv, NULL);
                AVPageViewDrawNow(pv);
            }
        }
    }
}

static void ACCB1 MyPageViewDrawProc(AVPageView pageView, AVDevRect* updateRect, void* data) {
    if (!g_State.active || g_State.candidates.empty()) return;
    
    ASInt32 pageNum = AVPageViewGetPageNum(pageView);

    // Native Acrobat outline color: Pure Red (1.0, 0, 0)
    PDColorValueRec acroColor;
    acroColor.space = PDDeviceRGB;
    acroColor.value[0] = fixedOne;
    acroColor.value[1] = 0;
    acroColor.value[2] = 0;
    AVPageViewSetColor(pageView, &acroColor);

    // Draw all watermark candidates on the currently displayed page (supports multi-page browsing)
    for (size_t i = 0; i < g_State.candidates.size(); ++i) {
        const auto& cand = g_State.candidates[i];
        if (cand.pageIndex != pageNum) continue;

        ASFixedRect bbox = cand.bbox;
        AVDevRect devRect;
        AVPageViewRectToDevice(pageView, &bbox, &devRect);

        // Normalize device rectangle coordinates (left < right, top < bottom)
        int left   = (std::min)((int)devRect.left, (int)devRect.right);
        int right  = (std::max)((int)devRect.left, (int)devRect.right);
        int top    = (std::min)((int)devRect.top, (int)devRect.bottom);
        int bottom = (std::max)((int)devRect.top, (int)devRect.bottom);

        // Ensure minimum 4x4 px size so thin lines don't disappear
        if (right <= left) right = left + 4;
        if (bottom <= top) bottom = top + 4;

        AVDevRect drawRect;
        drawRect.left = (ASInt16)left;
        drawRect.right = (ASInt16)right;
        drawRect.top = (ASInt16)top;
        drawRect.bottom = (ASInt16)bottom;

        // Directly clicked target on primary page gets 3px border, other pages get 2px
        bool isHitTarget = (cand.pageIndex == g_State.hitPageIndex &&
                            std::fabs(ASFixedToFloat(cand.bbox.left) - ASFixedToFloat(g_State.hitBBox.left)) < 3.0f &&
                            std::fabs(ASFixedToFloat(cand.bbox.bottom) - ASFixedToFloat(g_State.hitBBox.bottom)) < 3.0f);

        AVPageViewDrawRectOutline(pageView, &drawRect, isHitTarget ? 3 : 2, NULL, 0);
    }
}

} // anonymous namespace

#include <string>
#include <cstdio>

namespace wipepdf {

// Diagnostics: append a line to %TEMP%\WipePDF_Plugin.log.
static void DiagLog(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    char tempPath[512];
    DWORD len = GetTempPathA(sizeof(tempPath), tempPath);
    if (len > 0) {
        char fullPath[600];
        snprintf(fullPath, sizeof(fullPath), "%sWipePDF_Plugin.log", tempPath);
        FILE *fp = NULL;
        if (fopen_s(&fp, fullPath, "a") == 0 && fp) {
            fprintf(fp, "[SelectionTool] %s\n", line);
            fclose(fp);
        }
    }
}

AVTool SelectionTool::gSelectionTool = NULL;
AVTool SelectionTool::gPreviousTool = NULL;

void SelectionTool::RegisterTool() {
    gSelectionTool = (AVTool)ASmalloc(sizeof(AVToolRec));
    memset(gSelectionTool, 0, sizeof(AVToolRec));

    gSelectionTool->size = sizeof(AVToolRec);
    gSelectionTool->cursorID = CROSSHAIR_CURSOR;
    gSelectionTool->ComputeEnabled = ASCallbackCreateProto(AVComputeEnabledProc, &SelectionTool::ComputeEnabledProc);
    gSelectionTool->Activate = ASCallbackCreateProto(ActivateProcType, &SelectionTool::ActivateProc);
    gSelectionTool->Deactivate = ASCallbackCreateProto(DeactivateProcType, &SelectionTool::DeactivateProc);
    gSelectionTool->GetType = ASCallbackCreateProto(GetTypeProcType, &SelectionTool::GetTypeProc);
    gSelectionTool->DoClick = ASCallbackCreateProto(DoClickProcType, &SelectionTool::DoClickProc);
    gSelectionTool->AdjustCursor = ASCallbackCreateProto(AdjustCursorProcType, &SelectionTool::AdjustCursorProc);

    // A tool must be registered with the viewer before it can be activated.
    // After this call the structure is owned by Acrobat and must not be freed.
    AVAppRegisterTool(gSelectionTool);

    // Register drawing callback once globally so it is always active in the viewer render loop
    if (!g_DrawProc) {
        g_DrawProc = ASCallbackCreateProto(AVPageViewDrawProc, MyPageViewDrawProc);
        AVAppRegisterForPageViewDrawing(g_DrawProc, NULL);
    }
}

void SelectionTool::UnregisterTool() {
    if (g_DrawProc) {
        AVAppUnregisterForPageViewDrawingEx(g_DrawProc, NULL);
        g_DrawProc = NULL;
    }
    // The registered tool structure is owned by Acrobat; do not free it here.
    gSelectionTool = NULL;
}

void SelectionTool::ActivateTool(AVTool prevTool) {
    AVDoc avDoc = AVAppGetActiveDoc();
    if (!avDoc) return;

    gPreviousTool = prevTool ? prevTool : AVDocGetActiveTool(avDoc);
    if (!gPreviousTool) gPreviousTool = AVAppGetDefaultTool();

    AVDocSetActiveTool(avDoc, gSelectionTool, true);
    AVAppSetActiveTool(gSelectionTool, true);
}

ASBool ACCB1 SelectionTool::ComputeEnabledProc(void *data) {
    return true; 
}

void ACCB1 SelectionTool::ActivateProc(AVTool tool, ASBool persistent) {
}

void ACCB1 SelectionTool::DeactivateProc(AVTool tool) {
    ClearHighlight();
}

ASAtom ACCB1 SelectionTool::GetTypeProc(AVTool tool) {
    return ASAtomFromString("WipePDF:SelectionTool");
}

ASBool ACCB1 SelectionTool::AdjustCursorProc(AVTool tool, AVPageView pageView, AVDevCoord x, AVDevCoord y) {
    AVSysSetCursor(AVSysGetStandardCursor(CROSSHAIR_CURSOR));
    return true; // Return true: we handled the cursor shape, DO NOT allow underlying layers (e.g. Acrobat auto-URL hot spots) to override cursor or clicks
}


// v1.10.7: 一次点选/框选流程（含确认框、备份保存、执行删除、结果框）进行期间，Acrobat 仍会把
// 新的鼠标点击交给本工具处理（备份保存和提示框都会处理窗口消息）。以前这些点击会嵌套启动新的
// 点选流程，与正在进行的删除互相干扰（实测可导致某页漏删）。现在流程未结束时一律忽略新的点击。
static bool g_PickBusy = false;

ASBool ACCB1 SelectionTool::DoClickProc(AVTool tool, AVPageView pageView, ASInt16 x, ASInt16 y, ASInt16 flags, ASInt16 clickNo) {
    if (!pageView) return true;
    if (g_PickBusy) {
        DiagLog("DoClickProc: click ignored, previous pick/clean still in progress");
        MessageBeep(MB_OK);
        return true;
    }
    g_PickBusy = true;

    // Acrobat native marquee drag routine:
    // Tracks dragging with a live marquee rectangle while left mouse button is pressed.
    AVDevRect dragRect;
    memset(&dragRect, 0, sizeof(dragRect));
    AVPageViewDragOutNewRect(pageView, x, y, &dragRect);

    int dragW = std::abs((int)dragRect.right - (int)dragRect.left);
    int dragH = std::abs((int)dragRect.bottom - (int)dragRect.top);

    volatile bool confirmed = false;
    DURING
        if (dragW >= 5 && dragH >= 5) {
            // User dragged out a rubberband box -> Option D (Box Selection) & Option A (Whiteout Patch)
            confirmed = HandleBoxDrag(pageView, dragRect);
        } else {
            // User single-clicked at (x, y) -> Point-and-click hit testing
            confirmed = HandleClick(pageView, x, y);
        }
    HANDLER
        // 流程中出现未预料的异常：清掉红框并解除忙碌状态，避免工具从此失灵。
        DiagLog("DoClickProc: pick flow raised err=%d", (int)ERRORCODE);
        ClearHighlight(pageView);
        confirmed = false;
    END_HANDLER
    g_PickBusy = false;

    // Restore the previously active tool after the pick-and-confirm flow.
    // This keeps the tool one-shot, matching the "点选同款删除" interaction.
    if (confirmed) {
        AVTool restore = gPreviousTool ? gPreviousTool : AVAppGetDefaultTool();
        AVDoc avDoc = AVPageViewGetAVDoc(pageView);
        if (avDoc && restore) {
            AVDocSetActiveTool(avDoc, restore, false);
        }
    }
    return true;
}

// Extract a fingerprint from a hit Form/Container. The container's own
// page-space bbox is authoritative for size/position (Acrobat computed it).
// Pixel/text attributes come from the first pickable child in its content.
bool SelectionTool::ExtractContainerFingerprint(PDEElement container, const ASFixedRect &pageBBox,
                                                TargetFingerprint &fp) {
    ASInt32 ctype = PDEObjectGetType((PDEObject)container);
    PDEContent inner = NULL;
    if (ctype == kPDEForm) {
        inner = PDEFormGetContent((PDEForm)container);
    } else if (ctype == kPDEGroup) {
        inner = PDEGroupGetContent((PDEGroup)container);
    } else if (ctype == kPDEContainer) {
        inner = PDEContainerGetContent((PDEContainer)container);
        // Mark the fingerprint so deletion uses the PDF-standard watermark
        // signal instead of geometry heuristics.
        if (WatermarkService::isWatermarkMarkedContainer(container)) {
            fp.isWatermarkMarked = true;
        }
    }
    if (!inner) return false;

    ASInt32 numElems = PDEContentGetNumElems(inner);
    for (ASInt32 i = numElems - 1; i >= 0; --i) {
        PDEElement elem = PDEContentGetElem(inner, i);
        if (!elem) continue;
        ASInt32 type = PDEObjectGetType((PDEObject)elem);

        // Recurse into nested containers/forms/groups to find a pickable child.
        if (type == kPDEForm || type == kPDEContainer || type == kPDEGroup) {
            if (ExtractContainerFingerprint(elem, pageBBox, fp)) {
                return true;
            }
            continue;
        }

        if (type == kPDEImage) {
            fp.active = true;
            fp.type = kPDEImage;
            fp.width = ASFixedToFloat(pageBBox.right - pageBBox.left);
            fp.height = ASFixedToFloat(pageBBox.top - pageBBox.bottom);
            PDEImageAttrs attrs;
            memset(&attrs, 0, sizeof(attrs));
            PDEImageGetAttrs((PDEImage)elem, &attrs, sizeof(attrs));
            fp.pixelWidth = attrs.width;
            fp.pixelHeight = attrs.height;
            return true;
        } else if (type == kPDEPath) {
            fp.active = true;
            fp.type = kPDEPath;
            fp.bboxWidth = ASFixedToFloat(pageBBox.right - pageBBox.left);
            fp.bboxHeight = ASFixedToFloat(pageBBox.top - pageBBox.bottom);
            PDEGraphicState gState;
            memset(&gState, 0, sizeof(gState));
            PDEElementGetGState(elem, &gState, sizeof(gState));
            if (gState.fillColorSpec.space != NULL) {
                ASAtom spName = PDEColorSpaceGetName(gState.fillColorSpec.space);
                if (spName == ASAtomFromString("Pattern")) {
                    fp.isPattern = true;
                }
            }
            return true;
        } else if (type == kPDEText) {
            ASInt32 numRuns = PDETextGetNumRuns((PDEText)elem);
            for (ASInt32 r = 0; r < numRuns; ++r) {
                ASInt32 len = PDETextGetText((PDEText)elem, kPDETextRun, r, NULL);
                if (len > 0) {
                    std::string buf(len, '\0');
                    PDETextGetText((PDEText)elem, kPDETextRun, r, (ASUns8*)&buf[0]);
                    if (!buf.empty()) {
                        fp.active = true;
                        fp.type = kPDEText;
                        fp.textContent = buf;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool SelectionTool::HandleBoxDrag(AVPageView pageView, const AVDevRect &dragRect) {
    if (!pageView) return false;
    PDPage page = AVPageViewGetPage(pageView);
    if (!page) return false;
    AVDoc avDoc = AVAppGetActiveDoc();
    PDDoc pdDoc = avDoc ? AVDocGetPDDoc(avDoc) : NULL;
    if (!pdDoc) return false;

    ASInt32 pageNum = AVPageViewGetPageNum(pageView);
    ASFixedRect cropBox;
    PDPageGetCropBox(page, &cropBox);

    float pageW = ASFixedToFloat(cropBox.right - cropBox.left);
    float pageH = ASFixedToFloat(cropBox.top - cropBox.bottom);
    if (pageW <= 0.0f || pageH <= 0.0f) return false;

    // Normalize device rect
    AVDevRect normDev;
    normDev.left = (std::min)(dragRect.left, dragRect.right);
    normDev.right = (std::max)(dragRect.left, dragRect.right);
    normDev.top = (std::min)(dragRect.top, dragRect.bottom);
    normDev.bottom = (std::max)(dragRect.top, dragRect.bottom);

    // Convert to page coordinates
    ASFixedRect pageRect;
    AVPageViewDeviceRectToPage(pageView, &normDev, &pageRect);
    if (pageRect.left > pageRect.right) std::swap(pageRect.left, pageRect.right);
    if (pageRect.bottom > pageRect.top) std::swap(pageRect.bottom, pageRect.top);

    float bw = ASFixedToFloat(pageRect.right - pageRect.left);
    float bh = ASFixedToFloat(pageRect.top - pageRect.bottom);
    float cx = ASFixedToFloat((pageRect.left + pageRect.right) / 2);
    float cy = ASFixedToFloat((pageRect.bottom + pageRect.top) / 2);

    float relX = (cx - ASFixedToFloat(cropBox.left)) / pageW;
    float relY = (cy - ASFixedToFloat(cropBox.bottom)) / pageH;
    float relW = bw / pageW;
    float relH = bh / pageH;

    DiagLog("HandleBoxDrag: dev=(%d,%d)-(%d,%d) page=(%.1f,%.1f)-(%.1f,%.1f) rel=(%.2f,%.2f)",
            normDev.left, normDev.top, normDev.right, normDev.bottom,
            ASFixedToFloat(pageRect.left), ASFixedToFloat(pageRect.bottom),
            ASFixedToFloat(pageRect.right), ASFixedToFloat(pageRect.top),
            relX, relY);

    // Set up highlight candidates for all pages so user can verify on screen
    g_State.candidates.clear();
    ASInt32 totalDocPages = PDDocGetNumPages(pdDoc);
    for (ASInt32 p = 0; p < totalDocPages; ++p) {
        wipepdf::WatermarkCandidate c;
        c.pageIndex = p;
        if (p == pageNum) {
            c.bbox = pageRect;
        } else {
            PDPage otherPage = PDDocAcquirePage(pdDoc, p);
            if (otherPage) {
                ASFixedRect otherCrop;
                PDPageGetCropBox(otherPage, &otherCrop);
                PDPageRelease(otherPage);
                float oW = ASFixedToFloat(otherCrop.right - otherCrop.left);
                float oH = ASFixedToFloat(otherCrop.top - otherCrop.bottom);
                c.bbox.left = otherCrop.left + FloatToASFixed((relX - relW / 2.0f) * oW);
                c.bbox.right = otherCrop.left + FloatToASFixed((relX + relW / 2.0f) * oW);
                c.bbox.bottom = otherCrop.bottom + FloatToASFixed((relY - relH / 2.0f) * oH);
                c.bbox.top = otherCrop.bottom + FloatToASFixed((relY + relH / 2.0f) * oH);
            } else {
                c.bbox = pageRect;
            }
        }
        c.selected = true;
        c.matchType = "WhiteoutBox";
        g_State.candidates.push_back(c);
    }

    g_State.active = true;
    g_State.pddoc = pdDoc;
    g_State.hitPageIndex = pageNum;
    g_State.hitBBox = pageRect;

    // Immediately draw red highlight outline
    AVPageViewInvalidateRect(pageView, NULL);
    AVPageViewDrawNow(pageView);

    // Build user prompt
    std::wstring msg = L"【已框选目标区域（无损纯白遮罩模式）】\n\n";
    msg += L"  - 框选尺寸：" + std::to_wstring((int)bw) + L" x " + std::to_wstring((int)bh) + L" pt\n";
    msg += L"  - 相对位置：水平 " + std::to_wstring((int)(relX * 100)) + L"%，垂直 " + std::to_wstring((int)(relY * 100)) + L"%\n\n";
    msg += L"💡 适用场景：消除底图融合水印（如边角网址、作者名、印章等）。\n";
    msg += L"此模式将在框选区域覆盖一层无损纯白矢量遮罩，彻底消除底图融合水印，\n";
    msg += L"原文档扫描底图和正文画质 100% 保持无损无衰减！\n\n";
    msg += L"请选择遮盖应用范围：\n";
    msg += L"【是 (Yes)】    —— 应用到【全篇文档所有页面】该位置（自动创建备份）\n";
    msg += L"【否 (No)】     —— 仅应用到【当前页面】该位置\n";
    msg += L"【取消 (Cancel)】 —— 误选，放弃修改退出\n";

    int choice = MessageBoxW(NULL, msg.c_str(), L"WipePDF 区域涂白遮盖确认", MB_YESNOCANCEL | MB_ICONQUESTION);

    if (choice == IDCANCEL) {
        ClearHighlight(pageView);
        return false;
    }

    bool applyAll = (choice == IDYES);
    wipepdf::WhiteoutResult result = wipepdf::WatermarkService::applyWhiteoutPatch(pdDoc, pageRect, pageNum, applyAll);

    // Clear highlights and force redraw
    ClearHighlight(pageView);
    AVPageViewInvalidateRect(pageView, NULL);
    AVPageViewDrawNow(pageView);

    if (result.backupFailed) {
        MessageBoxW(NULL,
            L"安全备份创建失败，为保护您的文档，本次没有做任何修改。\n"
            L"请检查磁盘空间或临时目录（%TEMP%）是否可写后重试。",
            L"WipePDF 备份失败", MB_OK | MB_ICONERROR);
        return false;
    } else if (result.success) {
        std::wstring fin = L"区域涂白遮盖完成！\n\n";
        fin += L"已在 " + std::to_wstring(result.pagesPatched) + L" 个页面成功覆盖无损纯白遮罩。\n";
        if (result.skippedPages > 0) {
            fin += L"有 " + std::to_wstring(result.skippedPages) +
                   L" 页内容写法不规范、Acrobat 无法处理，未加遮盖（原样保留）。\n";
        }
        fin += L"水印已消除，页面底图画质 100% 保持无损无衰减。\n\n";
        if (!result.backupPath.empty()) {
            fin += L"⚠️ 安全备份提示：\n  - 操作前已自动备份原文档至：\n    " + result.backupPath + L"\n    如误遮可用该文件恢复。\n\n";
        }
        fin += L"⚠️ 重要提示：\n  - 修改会直接影响当前文档，如需保留请立即按 Ctrl+S 保存。";
        MessageBoxW(NULL, fin.c_str(), L"WipePDF 涂白遮盖成功", MB_OK | MB_ICONINFORMATION);
        return true;
    } else {
        MessageBoxW(NULL, L"涂白遮罩应用失败，请检查文档是否被加密或只读保护。", L"WipePDF 错误", MB_OK | MB_ICONERROR);
        return false;
    }
}

// v1.10.7: 把一段文字的原始字节按其字体的编码表还原成可读文字（仅供提示框显示）。
// 还原失败或结果含控制字符时返回空串，由调用方显示占位说明。
static std::wstring DecodeRunForDisplay(PDEText text, ASInt32 run, const std::string &raw) {
    if (raw.empty()) return std::wstring();
    ASUns8 * volatile out = NULL;
    volatile ASInt32 outLen = 0;
    ASUns8 *in = (ASUns8 *)ASmalloc((os_size_t)raw.size());
    if (!in) return std::wstring();
    memcpy(in, raw.data(), raw.size());
    ASInt32 inLen = (ASInt32)raw.size();
    DURING
        PDEFont pdeFont = PDETextGetFont(text, kPDETextRun, run);
        if (pdeFont) {
            CosObj fontCos;
            PDEFontGetCosObj(pdeFont, &fontCos);
            PDFont font = PDFontFromCosObj(fontCos);
            if (font) {
                ASInt32 need = PDFontXlateToUCS(font, in, inLen, NULL, 0);
                if (need > 0 && need < 64 * 1024) {
                    out = (ASUns8 *)ASmalloc((os_size_t)need + 2);
                    if (out) outLen = PDFontXlateToUCS(font, in, inLen, out, need);
                }
            }
        }
    HANDLER
        outLen = 0;
    END_HANDLER
    ASfree(in);

    std::wstring result;
    if (out && outLen >= 2) {
        ASInt32 i = 0;
        if (out[0] == 0xFE && out[1] == 0xFF) i = 2; // 跳过 UTF-16BE 字节序标记
        for (; i + 1 < outLen; i += 2) {
            wchar_t ch = (wchar_t)((out[i] << 8) | out[i + 1]);
            if (ch == 0) continue;
            if (ch < 0x20 || ch == 0xFFFD) { result.clear(); break; } // 含控制字符：视为还原失败
            result.push_back(ch);
        }
    }
    if (out) ASfree(out);
    return result;
}

// v1.10.7: 提示框里显示的文字内容。优先用还原出的可读文字；否则原始字节是合法 UTF-8 且
// 不含控制字符时直接显示；都不行就显示占位说明（避免乱码，也避免中途的 0 字节截断整条消息）。
static std::wstring TextForDisplay(const TargetFingerprint &fp) {
    std::wstring w = fp.displayText;
    if (w.empty() && !fp.textContent.empty()) {
        bool clean = true;
        for (unsigned char c : fp.textContent) {
            if (c < 0x20) { clean = false; break; }
        }
        if (clean && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, fp.textContent.c_str(),
                                         (int)fp.textContent.size(), NULL, 0) > 0) {
            w = Utf8ToWString(fp.textContent);
        }
    }
    if (w.empty()) return L"（该字体使用内部编码，无法直接显示文字）";
    if (w.size() > 60) w = w.substr(0, 60) + L"…";
    return w;
}

// v1.10.6: 点选外部网站链接。点击位置落在“打开网址”类链接上时，找出全文指向同一网址的链接，
// 红框标出链接范围（即实际删除范围），确认后只删除这些链接本身，页面文字和图片不动。
// 返回 -1：点击处没有这类链接（交给原流程）；0：已处理但未删除；1：已删除。
static int TryHandleLinkPick(AVPageView pageView, PDPage page, const ASFixedPoint &pagePt) {
    std::string uri;
    ASFixedRect hitRect = {0, 0, 0, 0};
    ASInt32 n = PDPageGetNumAnnots(page);
    for (ASInt32 a = n - 1; a >= 0; --a) {
        PDAnnot annot = PDPageGetAnnot(page, a);
        std::string u = WatermarkService::getLinkUri(annot);
        if (u.empty()) continue;
        ASFixedRect r;
        PDAnnotGetRect(annot, &r);
        if (r.left > r.right) std::swap(r.left, r.right);
        if (r.bottom > r.top) std::swap(r.bottom, r.top);
        if (pagePt.h >= r.left && pagePt.h <= r.right && pagePt.v >= r.bottom && pagePt.v <= r.top) {
            uri = u;
            hitRect = r;
            break;
        }
    }
    if (uri.empty()) return -1;

    AVDoc avDoc = AVAppGetActiveDoc();
    PDDoc pdDoc = avDoc ? AVDocGetPDDoc(avDoc) : NULL;
    if (!pdDoc) return 0;
    ASInt32 pageIndex = AVPageViewGetPageNum(pageView);
    DiagLog("HandleClick: link hit uri=%s", uri.c_str());

    std::vector<WatermarkCandidate> cands = WatermarkService::findLinksByUri(pdDoc, uri);
    std::vector<ASInt32> pages;
    for (const auto &c : cands) {
        if (std::find(pages.begin(), pages.end(), c.pageIndex) == pages.end()) pages.push_back(c.pageIndex);
    }

    g_State.active = true;
    g_State.pddoc = pdDoc;
    g_State.hitPageIndex = pageIndex;
    g_State.hitBBox = hitRect;
    g_State.candidates = cands;
    AVPageViewInvalidateRect(pageView, NULL);
    AVPageViewDrawNow(pageView);

    std::wstring msg = L"【已在页面上用红色矩形框标出选中的链接】\n\n";
    msg += L"  - 目标类型：网页链接（点击后会打开网站）\n";
    msg += L"  - 指向网址：" + Utf8ToWString(uri) + L"\n";
    msg += L"\n全篇文档共有 " + std::to_wstring(cands.size()) + L" 处链接指向这个网址（分布在 " +
           std::to_wstring(pages.size()) + L" 页）。\n";
    msg += L"只删除链接本身（点击跳转的功能），页面上的文字和图片不受影响。\n\n";
    msg += L"【是】—— 删除所有红框标出的同网址链接（自动创建备份）\n";
    msg += L"【否】—— 误选/取消，清除红框标记退出";

    int choice = MessageBoxW(NULL, msg.c_str(), L"WipePDF 链接删除确认", MB_YESNO | MB_ICONQUESTION);
    if (choice != IDYES) {
        ClearHighlight(pageView);
        return 0;
    }

    std::wstring backupPath = WatermarkService::BackupDocumentToTemp(pdDoc);
    if (backupPath.empty()) {
        ClearHighlight(pageView);
        MessageBoxW(NULL,
            L"安全备份创建失败，为保护您的文档，本次没有做任何修改。\n"
            L"请检查磁盘空间或临时目录（%TEMP%）是否可写后重试。",
            L"WipePDF 备份失败", MB_OK | MB_ICONERROR);
        return 0;
    }

    int removed = WatermarkService::removeLinksByUri(pdDoc, uri);
    ClearHighlight(pageView);

    std::wstring fin = L"链接删除完成！\n\n共删除 " + std::to_wstring(removed) + L" 处指向该网址的链接。\n\n⚠️ 重要提示：\n";
    fin += L"  - 操作前已自动备份原文档到：\n    " + backupPath + L"\n    如误删可用该文件恢复。\n";
    fin += L"  - 删除会直接修改当前文档，如需保留请按 Ctrl+S 保存。";
    MessageBoxW(NULL, fin.c_str(), L"WipePDF 链接删除成功", MB_OK | MB_ICONINFORMATION);
    return removed > 0 ? 1 : 0;
}

bool SelectionTool::HandleClick(AVPageView pageView, ASInt16 x, ASInt16 y) {
    PDPage page = AVPageViewGetPage(pageView);
    if (!page) return false;

    ASFixedPoint pagePt;
    AVPageViewDevicePointToPage(pageView, x, y, &pagePt);
    DiagLog("HandleClick: device(%d,%d) page=(%.2f,%.2f)", x, y,
            ASFixedToFloat(pagePt.h), ASFixedToFloat(pagePt.v));
    
    // v1.10.5: 本页内容格式不规范时 Acrobat 会报错 16，这里拦下异常并给出提示，不再弹出 Acrobat 的读取错误。
    PDEContent volatile acquired = NULL;
    volatile bool parseFailed = false;
    DURING
        acquired = PDPageAcquirePDEContent(page, gExtensionID);
    HANDLER
        parseFailed = true;
        acquired = NULL;
    END_HANDLER
    PDEContent content = acquired;
    if (parseFailed) {
        DiagLog("HandleClick: page content cannot be parsed by Acrobat");
        int linkRes = TryHandleLinkPick(pageView, page, pagePt); // 链接不依赖页面内容解析
        if (linkRes >= 0) return linkRes == 1;
        MessageBoxW(NULL,
            L"这一页的内容写法不规范，Acrobat 无法逐项解析，因此不能在这一页上点选水印。\n"
            L"本次没有做任何修改。\n\n"
            L"建议：\n"
            L"  - 到其他页面上点选同款水印；或\n"
            L"  - 使用“一键清除当前文档水印”（会对这类页面采用备用方式清理）；或\n"
            L"  - 按住鼠标左键拖动拉框，使用“框选涂白遮盖”。",
            L"WipePDF 提示", MB_OK | MB_ICONINFORMATION);
        return false;
    }
    if (!content) {
        DiagLog("HandleClick: PDPageAcquirePDEContent failed");
        return false;
    }

    // Page geometry for normalizing element positions (avoid false matches
    // against full-page scanned backgrounds).
    ASFixedRect cropBox;
    PDPageGetCropBox(page, &cropBox);
    float pageW = ASFixedToFloat(cropBox.right - cropBox.left);
    float pageH = ASFixedToFloat(cropBox.top - cropBox.bottom);
    DiagLog("HandleClick: page=(%.2f x %.2f) numElems=%d", pageW, pageH,
            PDEContentGetNumElems(content));
    if (pageW <= 0.0f || pageH <= 0.0f) {
        PDPageReleasePDEContent(page, gExtensionID);
        return false;
    }

    ASInt32 numElems = PDEContentGetNumElems(content);
    PDEElement clickedElem = NULL;
    ASInt32 clickedType = -1;
    ASFixedRect hitPageBBox = {0, 0, 0, 0};
    ASFixedRect hitElemBBox = {0, 0, 0, 0};
    
    TargetFingerprint fp;

    struct HitCandidate {
        PDEElement elem = NULL;
        ASInt32 type = -1;
        ASFixedRect bbox = {0, 0, 0, 0};
        ASFixedRect elemBBox = {0, 0, 0, 0}; // v1.10.4: 文字命中时为所属文字对象外框
        TargetFingerprint fp;
        int priority = 0;
    };
    std::vector<HitCandidate> hits;

    for (ASInt32 i = numElems - 1; i >= 0; --i) {
        PDEElement elem = PDEContentGetElem(content, i);
        if (!elem) continue;

        ASFixedRect bbox;
        PDEElementGetBBox(elem, &bbox);

        if (pagePt.h >= bbox.left && pagePt.h <= bbox.right &&
            pagePt.v >= bbox.bottom && pagePt.v <= bbox.top) {

            ASInt32 elemType = PDEObjectGetType((PDEObject)elem);
            HitCandidate hit;
            hit.elem = elem;
            hit.type = elemType;
            hit.bbox = bbox;

            float bw = ASFixedToFloat(bbox.right - bbox.left);
            float bh = ASFixedToFloat(bbox.top - bbox.bottom);
            float cx = ASFixedToFloat((bbox.left + bbox.right) / 2);
            float cy = ASFixedToFloat((bbox.bottom + bbox.top) / 2);

            hit.fp.relX = cx / pageW;
            hit.fp.relY = cy / pageH;
            hit.fp.relW = bw / pageW;
            hit.fp.relH = bh / pageH;

            DiagLog("  hit test elem[%d] type=%d bbox=(%.1f,%.1f)-(%.1f,%.1f)",
                    i, elemType, ASFixedToFloat(bbox.left), ASFixedToFloat(bbox.bottom),
                    ASFixedToFloat(bbox.right), ASFixedToFloat(bbox.top));

            if (elemType == kPDEForm || elemType == kPDEContainer || elemType == kPDEGroup) {
                TargetFingerprint nestedFp;
                if (ExtractContainerFingerprint((PDEElement)elem, bbox, nestedFp)) {
                    hit.fp = nestedFp;
                    hit.fp.inForm = true;
                    hit.fp.relX = cx / pageW;
                    hit.fp.relY = cy / pageH;
                    hit.fp.relW = bw / pageW;
                    hit.fp.relH = bh / pageH;
                    hit.priority = 40; // Form/Container containing pickable content (highest priority)
                    hits.push_back(hit);
                    continue;
                }
            } else if (elemType == kPDEImage) {
                hit.fp.active = true;
                hit.fp.type = kPDEImage;
                hit.fp.width = bw;
                hit.fp.height = bh;

                PDEImageAttrs attrs;
                memset(&attrs, 0, sizeof(attrs));
                PDEImageGetAttrs((PDEImage)elem, &attrs, sizeof(attrs));
                hit.fp.pixelWidth = attrs.width;
                hit.fp.pixelHeight = attrs.height;

                bool isFullPageBg = (bw >= pageW * 0.85f && bh >= pageH * 0.85f);
                hit.priority = isFullPageBg ? 5 : 30; // Watermark image: 30; Full-page scanned background: 5
                hits.push_back(hit);
            } else if (elemType == kPDEPath) {
                hit.fp.active = true;
                hit.fp.type = kPDEPath;
                hit.fp.bboxWidth = bw;
                hit.fp.bboxHeight = bh;

                PDEGraphicState gState;
                memset(&gState, 0, sizeof(gState));
                PDEElementGetGState(elem, &gState, sizeof(gState));
                if (gState.fillColorSpec.space != NULL) {
                    ASAtom spName = PDEColorSpaceGetName(gState.fillColorSpec.space);
                    if (spName == ASAtomFromString("Pattern")) {
                        hit.fp.isPattern = true;
                    }
                }
                bool isFullPagePath = (bw >= pageW * 0.85f && bh >= pageH * 0.85f);
                hit.priority = isFullPagePath ? 15 : 30; // Let text/small elements win over full-page pattern overlays
                hits.push_back(hit);
            } else if (elemType == kPDEText) {
                // v1.10.4: 一个文字对象可能含多段文字(run)，分散在页面各处（如 111.pdf 第 1 页
                // 3 个隐形网址同在一个文字块，对象外框几乎占满整页）。只认鼠标真正落在其中的那一段：
                // 取包含点击点的最小 run，用它的内容做指纹、用它的外框做高亮与位置。
                ASInt32 numRuns = PDETextGetNumRuns((PDEText)elem);
                ASInt32 hitRun = -1;
                float hitRunArea = 0.0f;
                ASFixedRect runBBox = {0, 0, 0, 0};
                for (ASInt32 r = 0; r < numRuns; ++r) {
                    ASFixedRect rb;
                    memset(&rb, 0, sizeof(rb));
                    PDETextGetBBox((PDEText)elem, kPDETextRun, r, &rb);
                    if (pagePt.h >= rb.left && pagePt.h <= rb.right &&
                        pagePt.v >= rb.bottom && pagePt.v <= rb.top) {
                        float area = ASFixedToFloat(rb.right - rb.left) * ASFixedToFloat(rb.top - rb.bottom);
                        if (hitRun < 0 || area < hitRunArea) {
                            hitRun = r;
                            hitRunArea = area;
                            runBBox = rb;
                        }
                    }
                }
                if (hitRun < 0) continue; // 点在文字对象外框内，但不在任何一段文字上

                // T3: 读不到文字内容时视为不可点选，不加入 hits，避免产生空指纹。
                ASInt32 len = PDETextGetText((PDEText)elem, kPDETextRun, hitRun, NULL);
                if (len <= 0) continue;

                std::string buf(len, '\0');
                PDETextGetText((PDEText)elem, kPDETextRun, hitRun, (ASUns8*)&buf[0]);
                hit.fp.active = true;
                hit.fp.type = kPDEText;
                hit.fp.textContent = buf;
                hit.fp.displayText = DecodeRunForDisplay((PDEText)elem, hitRun, buf);

                hit.elemBBox = bbox;
                hit.bbox = runBBox;
                float rw = ASFixedToFloat(runBBox.right - runBBox.left);
                float rh = ASFixedToFloat(runBBox.top - runBBox.bottom);
                hit.fp.relX = ASFixedToFloat((runBBox.left + runBBox.right) / 2) / pageW;
                hit.fp.relY = ASFixedToFloat((runBBox.bottom + runBBox.top) / 2) / pageH;
                hit.fp.relW = rw / pageW;
                hit.fp.relH = rh / pageH;
                DiagLog("  text hit run=%d/%d runBBox=(%.1f,%.1f)-(%.1f,%.1f)", hitRun, numRuns,
                        ASFixedToFloat(runBBox.left), ASFixedToFloat(runBBox.bottom),
                        ASFixedToFloat(runBBox.right), ASFixedToFloat(runBBox.top));

                PDETextState tState;
                memset(&tState, 0, sizeof(tState));
                PDETextGetTextState((PDEText)elem, kPDETextRun, hitRun, &tState, sizeof(tState));
                bool isRenderMode3 = (tState.renderMode == 3);
                hit.priority = isRenderMode3 ? 10 : 30; // Visible text: 30; Invisible OCR text: 10
                hits.push_back(hit);
            }
        }
    }

    if (!hits.empty()) {
        std::stable_sort(hits.begin(), hits.end(), [](const HitCandidate &a, const HitCandidate &b) {
            return a.priority > b.priority;
        });
        clickedElem = hits[0].elem;
        clickedType = hits[0].type;
        hitPageBBox = hits[0].bbox;
        hitElemBBox = hits[0].elemBBox;
        fp = hits[0].fp;
        DiagLog("  Selected best hit: type=%d priority=%d bbox=(%.1f,%.1f)-(%.1f,%.1f)",
                clickedType, hits[0].priority,
                ASFixedToFloat(hitPageBBox.left), ASFixedToFloat(hitPageBBox.bottom),
                ASFixedToFloat(hitPageBBox.right), ASFixedToFloat(hitPageBBox.top));
    }

    PDPageReleasePDEContent(page, gExtensionID);

    // v1.10.6: 点中的只是整页底图、整页图形或隐形文字（优先级 < 30）时，若该处有外部网站链接，
    // 优先处理链接；点中可见的普通文字/图片/图形时仍按原流程处理页面元素。
    int bestPriority = hits.empty() ? 0 : hits[0].priority;
    if (bestPriority < 30) {
        int linkRes = TryHandleLinkPick(pageView, page, pagePt);
        if (linkRes >= 0) return linkRes == 1;
    }

    DiagLog("HandleClick final: fp.active=%d type=%d", fp.active ? 1 : 0, fp.type);

    if (fp.active) {
        AVDoc avDoc = AVAppGetActiveDoc();
        PDDoc pdDoc = avDoc ? AVDocGetPDDoc(avDoc) : NULL;
        if (!pdDoc) return false;

        ASInt32 pageIndex = AVPageViewGetPageNum(pageView);

        CleanOptions opts;
        opts.targetFingerprint = fp;
        opts.removeTransparentText = false;
        opts.removePatternFills = false;
        opts.removeWatermarkPatterns = (fp.type == kPDEText);
        opts.removeKeywordText = false;
        opts.removeLinks = false;
        opts.removeBottomStrip = false;

        // Scan document for all matching candidate elements
        int scanSkippedPages = 0;
        std::vector<wipepdf::WatermarkCandidate> candidates = WatermarkService::scanDocument(pdDoc, opts, &scanSkippedPages);

        // Ensure the clicked element itself is in the candidates list
        bool hitIncluded = false;
        for (const auto& c : candidates) {
            if (c.pageIndex == pageIndex &&
                std::fabs(ASFixedToFloat(c.bbox.left) - ASFixedToFloat(hitPageBBox.left)) < 5.0f &&
                std::fabs(ASFixedToFloat(c.bbox.bottom) - ASFixedToFloat(hitPageBBox.bottom)) < 5.0f) {
                hitIncluded = true;
                break;
            }
        }
        if (!hitIncluded) {
            // T1-3: 点中组合对象（Form/Container/Group）且扫描未能精确定位到具体子元素时，
            // 严禁补 DirectHit（否则会高亮或误删整个组合对象），改为提示用户改用框选涂白。
            if (clickedType == kPDEForm || clickedType == kPDEContainer || clickedType == kPDEGroup) {
                ClearHighlight(pageView);
                MessageBoxW(NULL,
                    L"未能精确定位您点击的水印元素（它位于一个组合对象内部），为避免误删，本次没有做任何修改。\n"
                    L"建议：按住鼠标左键拖动拉框，使用“框选涂白遮盖”处理该区域。",
                    L"WipePDF 提示", MB_OK | MB_ICONINFORMATION);
                return false;
            }
            wipepdf::WatermarkCandidate cHit;
            cHit.pageIndex = pageIndex;
            cHit.bbox = hitPageBBox;
            cHit.elemBBox = hitElemBBox;
            cHit.selected = true;
            cHit.matchType = "DirectHit";
            cHit.elemType = clickedType;
            candidates.insert(candidates.begin(), cHit);
        }

        // Deduplicate overlapping candidate boxes on the same page ONLY when they
        // share the same elemType (never let a full-page Pattern kPDEPath drop an
        // overlapping kPDEText watermark whose union bbox happens to share the center).
        std::vector<wipepdf::WatermarkCandidate> uniqueCands;
        for (const auto& c : candidates) {
            bool isDup = false;
            for (const auto& u : uniqueCands) {
                if (c.pageIndex == u.pageIndex && c.elemType == u.elemType) {
                    float cx1 = ASFixedToFloat((c.bbox.left + c.bbox.right) / 2);
                    float cy1 = ASFixedToFloat((c.bbox.bottom + c.bbox.top) / 2);
                    float cx2 = ASFixedToFloat((u.bbox.left + u.bbox.right) / 2);
                    float cy2 = ASFixedToFloat((u.bbox.bottom + u.bbox.top) / 2);
                    if (std::fabs(cx1 - cx2) < 15.0f && std::fabs(cy1 - cy2) < 15.0f) {
                        isDup = true;
                        break;
                    }
                }
            }
            if (!isDup) uniqueCands.push_back(c);
        }
        candidates = uniqueCands;

        // Set highlight state and activate drawing proc
        g_State.active = true;
        g_State.pddoc = pdDoc;
        g_State.hitPageIndex = pageIndex;
        g_State.hitBBox = hitPageBBox;
        g_State.candidates = candidates;

        // 1. Invalidate Acrobat viewer and force immediate redraw
        AVPageViewInvalidateRect(pageView, NULL);
        AVPageViewDrawNow(pageView);

        // Build detailed information message
        std::wstring msg = L"【已在页面上用红色矩形框标出选中的水印】\n\n";
        if (fp.type == kPDEImage) {
            msg += L"  - 目标类型：图片\n  - 尺寸：" + std::to_wstring(fp.width) + L" x " + std::to_wstring(fp.height) + L" pt";
            if (fp.pixelWidth > 0 && fp.pixelHeight > 0)
                msg += L"（像素 " + std::to_wstring(fp.pixelWidth) + L" x " + std::to_wstring(fp.pixelHeight) + L"）";
            msg += L"\n";
        } else if (fp.type == kPDEPath) {
            msg += L"  - 目标类型：矢量图形\n  - 尺寸：" + std::to_wstring(fp.bboxWidth) + L" x " + std::to_wstring(fp.bboxHeight) + L"\n";
            if (fp.isPattern) msg += L"  - 填充：图案填充\n";
        } else if (fp.type == kPDEText) {
            std::wstring wcontent = TextForDisplay(fp);
            msg += L"  - 目标类型：文本\n  - 内容：" + wcontent + L"\n";
        }

        msg += L"  - 占页位置：水平 " + std::to_wstring((int)(fp.relX * 100)) + L"%，垂直 " + std::to_wstring((int)(fp.relY * 100)) + L"%\n";
        msg += L"  - 占页宽度：" + std::to_wstring((int)(fp.relW * 100)) + L"%，占页高度：" + std::to_wstring((int)(fp.relH * 100)) + L"%\n";

        // T1-4: 整页高危警告覆盖所有元素类型（不限于图片），防止大范围对象被误删。
        bool fullPageRisk = (fp.relW > 0.6f && fp.relH > 0.6f);
        if (fullPageRisk) {
            if (fp.type == kPDEImage) {
                msg += L"\n⚠️ 注意：该元素是整页扫描底图/背景图片（底图融合水印）。\n"
                       L"若直接删除该底图会导致页面正文内容全部丢失！\n"
                       L"💡 推荐方案：请使用当前工具，按住鼠标左键【拖动拉框】框选水印区域进行纯白遮盖。\n";
            } else {
                msg += L"\n⚠️ 注意：该目标覆盖了页面大部分区域，删除可能导致大面积内容丢失！\n"
                       L"💡 推荐方案：请使用当前工具，按住鼠标左键【拖动拉框】框选水印区域进行纯白遮盖。\n";
            }
        }

        msg += L"\n全篇文档共匹配到 " + std::to_wstring(candidates.size()) + L" 处同款水印元素。\n";
        if (scanSkippedPages > 0) {
            msg += L"（另有 " + std::to_wstring(scanSkippedPages) +
                   L" 页内容写法不规范，Acrobat 无法逐项解析，这些页不在本次处理范围内。）\n";
        }
        msg += L"\n";
        msg += L"请直接核对页面上红框圈出的标记：\n";
        msg += L"【是】—— 确认清除所有红框标出的同款水印（自动创建备份）\n";
        msg += L"【否】—— 误选/取消，清除红框标记退出";

        int choice = MessageBoxW(NULL, msg.c_str(), L"WipePDF 水印清除确认", MB_YESNO | MB_ICONQUESTION);

        if (choice == IDYES) {
            if (fullPageRisk) {
                int again = MessageBoxW(NULL,
                    L"⚠️ 严重警告：该目标覆盖了页面大部分区域！\n\n"
                    L"直接删除该目标可能导致页面大面积正文内容丢失！\n\n"
                    L"💡 推荐操作：\n"
                    L"点击【否】返回，然后用鼠标【按住左键拖动拉框】直接框选水印区域，\n"
                    L"系统会自动进行【全文档无损纯白遮盖】（绝对不伤害正文内容）！\n\n"
                    L"您是否仍要强制删除该目标？",
                    L"WipePDF 高危删除二次确认", MB_YESNO | MB_ICONWARNING);
                if (again != IDYES) {
                    ClearHighlight(pageView);
                    return false;
                }
            }

            // Safety backup (T5: 备份失败即停止修改，不调用 executePlan)
            std::wstring backupPath = wipepdf::WatermarkService::BackupDocumentToTemp(pdDoc);
            if (backupPath.empty()) {
                ClearHighlight(pageView);
                MessageBoxW(NULL,
                    L"安全备份创建失败，为保护您的文档，本次没有做任何修改。\n"
                    L"请检查磁盘空间或临时目录（%TEMP%）是否可写后重试。",
                    L"WipePDF 备份失败", MB_OK | MB_ICONERROR);
                return false;
            }

            // Execute removal plan
            // v1.10.7: 用计划的副本执行，红框状态在执行期间被清除也不影响删除范围。
            std::vector<wipepdf::WatermarkCandidate> plan = g_State.candidates;
            wipepdf::CleanResult cleanRes = wipepdf::WatermarkService::executePlan(pdDoc, plan, opts);

            // Clear highlights and force refresh
            ClearHighlight(pageView);

            std::wstring finishMsg = L"水印清理完成！\n\n共成功清除 " + std::to_wstring(cleanRes.totalRemoved) + L" 处同款水印元素。\n页面已即时刷新。\n";
            if (cleanRes.skippedPages > 0) {
                finishMsg += L"有 " + std::to_wstring(cleanRes.skippedPages) +
                             L" 页内容写法不规范、Acrobat 无法处理，已跳过（原样保留）。\n";
            }
            finishMsg += L"\n⚠️ 重要提示：\n";
            if (!backupPath.empty()) {
                finishMsg += L"  - 操作前已自动备份原文档到：\n    " + backupPath + L"\n    如误删可用该文件恢复。\n";
            }
            finishMsg += L"  - 删除会直接修改当前文档，Acrobat 可能在关闭时自动保存覆盖原文件。\n    如需保留，请立即按 Ctrl+S 另存，或先另存一份副本。";
            MessageBoxW(NULL, finishMsg.c_str(), L"WipePDF 水印清理成功", MB_OK | MB_ICONINFORMATION);
            return true;
        } else {
            // Cancelled: clear highlight and restore clean page
            ClearHighlight(pageView);
            return false;
        }
    } else {
        MessageBoxW(NULL, L"未找到有效的水印元素。\n请确认点击的 PDF 元素存在且未被删除。", L"WipePDF 提示", MB_OK | MB_ICONWARNING);
    }
    return false;
}

} // namespace wipepdf
