#pragma once
#include "PluginInit.h"
#include <set>
#include <string>
#include <vector>

namespace wipepdf {

// Convert a UTF-8 byte string (keywords, PDF text runs) into a wide string
// for display. Widening byte-by-byte garbles any non-ASCII content.
inline std::wstring Utf8ToWString(const std::string &s) {
    if (s.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    std::wstring out(len > 0 ? len : 0, L'\0');
    if (len > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], len);
    return out;
}

struct TargetFingerprint {
    bool active = false;
    ASInt32 type = -1; // kPDEImage, kPDEText, kPDEPath

    // Element's center position relative to the page (0.0 ~ 1.0).
    // Used to avoid matching full-page background images (scanned pages)
    // when the user clicked a small watermark element.
    float relX = 0.5f;
    float relY = 0.5f;
    float relW = 0.0f; // element width as fraction of page width
    float relH = 0.0f; // element height as fraction of page height

    // When the picked element lives inside a Form XObject, this records the
    // Form's page transform so position matching can be done in page space.
    bool inForm = false;
    ASFixedMatrix formMatrix = { fixedOne, fixedZero, fixedZero, fixedOne, fixedZero, fixedZero };

    // True when the picked element is a marked-content Container tagged as a
    // PDF standard watermark (/Artifact /Subtype /Watermark). Deletion then
    // removes such containers directly instead of matching by geometry.
    bool isWatermarkMarked = false;
    
    // For Image
    float width = 0;      // displayed width in points
    float height = 0;     // displayed height in points
    ASInt32 pixelWidth = 0;  // native pixel width (PDEImageGetAttrs)
    ASInt32 pixelHeight = 0; // native pixel height
    
    // For Path
    float bboxWidth = 0;
    float bboxHeight = 0;
    bool isPattern = false;
    
    // For Text
    std::string textContent;   // 字体内部编码的原始字节，用于比对，不能直接显示
    std::wstring displayText;  // v1.10.7: 按字体编码表还原出的可读文字，仅用于提示框显示；空表示无法还原
};

struct CleanOptions {
    // Default rules: CONSERVATIVE for one-click clean - only highly reliable,
    // content-safe heuristics are on. Riskier geometry heuristics (bottom
    // strips, pattern fills), link annotations and transparent text default
    // OFF so real content is never removed; the manual point-and-click flow
    // is the precise, human-verified path.
    bool removeTransparentText = false; // RenderMode=3 / Opacity=0 (risky to OCR, OFF)
    bool removeLinks = false;          // ALL Link annots incl. TOC/cross-refs (OFF)
    bool removeKeywordText = true;     // URL/brand keyword text w/ size guard
    bool removeWatermarkPatterns = true; // Tiling Patterns containing decoded watermark keyword text (safe, ON)
    bool removeBottomStrip = false;    // bottom-edge strips - OFF (risky)
    bool removePatternFills = false;   // ALL pattern fills blindly - OFF (risky)
    // v1.10.6: 只删“全文反复出现的外部网站链接”（同一网址 >=3 页且超过半数页、无可见边框）；
    // 目录/页内跳转和偶尔出现的正文链接不受影响。removeLinks 为全部链接开关，两者独立。
    bool removeRepeatedUriLinks = true;

    // For manual point-and-click target
    TargetFingerprint targetFingerprint;
    
    // URL / scanner-brand keywords that strongly indicate a watermark even at
    // small size (matched with a font-size guard inside isWatermarkText).
    std::vector<std::string> watermarkKeywords = {
        "http://", "https://", "www.", ".com", ".cn", ".net", ".org",
        "扫描全能王", "CamScanner", "免费注册", "biaozhun"
    };
    
    // Promotion/drainage words that are unlikely to appear in normal body
    // text. Keep this list narrow: every entry here can remove the whole
    // matching text run anywhere in the document.
    std::vector<std::string> customKeywords = {
        "淘宝", "微信", "加群", "公众号", // 推广引流
        "盗版",                          // 版权提示
    };

    // 方案B(v1.10.11): 一键清除前，对全文做一次预扫描，收集“作为文字出现、且跨多页在
    // 反复出现的网址”（同一网址 >=3 页且 >= 页数的 1/3）。这类网址几乎只可能是水印/推广，
    // 正文里的网址不会跨这么多页反复出现。命中此集合的文字网址（及其所在的短水印流/同 run）
    // 一律清除，不再受 15.5pt 字号守卫与浅色守卫限制，可清掉小字号、深色、中英混排的链接水印。
    // 由 cleanDocument 预扫描填充；点选同款模式不使用（保持为空）。
    std::set<std::string> watermarkTextUrls;
};

// v1.10.6: 点选同款链接时，候选的 elemType 取此值（不是页面内容元素，而是链接注释）。
static const ASInt32 kWmLinkAnnotCandidate = -2;

struct WatermarkCandidate {
    ASInt32 pageIndex = 0;
    ASFixedRect bbox = {0,0,0,0};      // Page-space bbox for view highlight
    ASFixedRect localBBox = {0,0,0,0}; // Container-local bbox for precise deletion
    // v1.10.4: 顶层文字候选按“文字段(run)”给出高亮框 bbox；删除时用所属文字对象的外框 elemBBox 定位。
    // 全 0 表示未设置，此时删除定位沿用 bbox。
    ASFixedRect elemBBox = {0,0,0,0};
    bool selected = true;
    std::string matchType;
    std::string matchKeyword;
    ASInt32 elemType = -1;
};

struct PageInspectResult {
    int totalElements = 0;
    int textElements = 0;
    int transparentTextCount = 0;
    int keywordWatermarkCount = 0;
    int pathElements = 0;
    int patternFillCount = 0;
    int imageElements = 0;
    int linkAnnotations = 0;
    std::vector<std::string> detectedKeywords;
    bool parseFailed = false; // v1.10.5: Acrobat 无法逐项解析本页内容
};

struct CleanResult {
    int totalRemoved = 0;
    int removedLinks = 0;
    int removedTransparentText = 0;
    int removedKeywordText = 0;
    int removedOverlays = 0;      // full-page / large-light overlay text
    int removedPatternPaths = 0;
    int removedBottomStrips = 0;
    int removedImages = 0;
    int removedTargetFingers = 0;
    int removedStdWatermarks = 0; // v1.10.5: PDF 标准水印标记块（/Artifact /Subtype /Watermark），一键清除时计入
    // v1.10.5: 内容格式不规范、Acrobat 无法逐项解析的页面数。
    // fallbackPages：改用“直接删除水印调用”的备用方式处理的页；skippedPages：完全未能处理、原样保留的页。
    int fallbackPages = 0;
    int skippedPages = 0;

    // Path of the pre-modification backup copy in %TEMP% (empty when the
    // backup could not be created). Informational; add() does not merge it.
    std::wstring backupPath;
    // T5: 备份失败标志（add() 不合并），为 true 时说明未对文档做任何修改。
    bool backupFailed = false;

    void add(const CleanResult& other) {
        totalRemoved += other.totalRemoved;
        removedLinks += other.removedLinks;
        removedTransparentText += other.removedTransparentText;
        removedKeywordText += other.removedKeywordText;
        removedOverlays += other.removedOverlays;
        removedPatternPaths += other.removedPatternPaths;
        removedBottomStrips += other.removedBottomStrips;
        removedImages += other.removedImages;
        removedTargetFingers += other.removedTargetFingers;
        removedStdWatermarks += other.removedStdWatermarks;
        fallbackPages += other.fallbackPages;
        skippedPages += other.skippedPages;
    }
};

struct WhiteoutResult {
    int pagesPatched = 0;
    int skippedPages = 0; // v1.10.5: 内容格式不规范、无法追加遮盖的页
    std::wstring backupPath;
    bool success = false;
    bool backupFailed = false;
};

class WatermarkService {
public:
    // Save a full copy of the document to %TEMP%\WipePDF_backup_<tick>.pdf.
    // Returns the backup path, or an empty string when the backup could not
    // be created (path resolution or save failure).
    static std::wstring BackupDocumentToTemp(PDDoc pddoc);

    static CleanResult cleanActiveDocument(const CleanOptions &opts = CleanOptions());
    static CleanResult cleanDocument(PDDoc pddoc, const CleanOptions &opts = CleanOptions());
    // outSkippedPages（可选）：返回因内容格式不规范而无法扫描的页数。
    static std::vector<WatermarkCandidate> scanDocument(PDDoc pddoc, const CleanOptions &opts = CleanOptions(), int *outSkippedPages = nullptr);
    static CleanResult executePlan(PDDoc pddoc, const std::vector<WatermarkCandidate>& plan, const CleanOptions &opts = CleanOptions());
    // Option A: Lossless vector whiteout patch applied over fused watermarks
    static WhiteoutResult applyWhiteoutPatch(PDDoc pddoc, const ASFixedRect& targetPageRect, ASInt32 refPageIndex, bool applyAllPages);
    static PageInspectResult inspectPage(PDDoc pddoc, ASInt32 pageIndex, const CleanOptions &opts = CleanOptions());
    // True if the element is a marked-content Container tagged as a PDF
    // standard watermark (/Artifact + /Subtype /Watermark).
    static bool isWatermarkMarkedContainer(PDEElement elem);

    // v1.10.6: 链接注释相关。getLinkUri 返回规范化后的外部网址（小写、去掉末尾 /），
    // 不是“打开网址”类链接时返回空串；outInvisibleBorder（可选）返回该链接是否没有可见边框。
    static std::string getLinkUri(PDAnnot annot, bool *outInvisibleBorder = nullptr);
    // 找出全文指向同一网址的全部链接（候选 elemType = kWmLinkAnnotCandidate，bbox 为链接范围）。
    static std::vector<WatermarkCandidate> findLinksByUri(PDDoc pddoc, const std::string &normUri);
    // 删除全文指向同一网址的全部链接，返回删除数量。
    static int removeLinksByUri(PDDoc pddoc, const std::string &normUri);

private:
    // v1.10.5: 单页 PDE 清理（带异常隔离）。返回 false 表示 Acrobat 无法解析/写回本页内容。
    static bool tryCleanPagePDE(PDPage page, const CleanOptions &opts, const ASFixedRect &cropBox,
                                const std::set<std::string> &wmPatNames, CleanResult &outRes);
    static CleanResult cleanPageContent(PDPage page, PDEContent content, const CleanOptions &opts, const ASFixedRect &cropBox);
    static CleanResult cleanContainer(PDEElement container, const CleanOptions &opts, const ASFixedRect &cropBox);
    static void scanContainer(ASInt32 pageIndex, PDEElement container, const CleanOptions &opts, const ASFixedRect &cropBox, std::vector<WatermarkCandidate>& outCandidates);
    static void inspectContainer(PDEElement container, const CleanOptions &opts, const ASFixedRect &cropBox, PageInspectResult &res);
    static CleanResult executeContainerPlan(ASInt32 pageIndex, PDEElement container, const std::vector<WatermarkCandidate>& plan, const CleanOptions &opts, const ASFixedRect &cropBox);

    static std::vector<ASInt32> getWatermarkTextRuns(PDEText text, const CleanOptions &opts, const ASFixedRect &cropBox, std::string &outMatchedType, std::string &outMatchedKeyword);
    static bool isWatermarkPath(PDEPath path, const CleanOptions &opts, const ASFixedRect &cropBox, std::string &outMatchedType);
    static bool isWatermarkImage(PDEImage img, const CleanOptions &opts, const ASFixedRect &cropBox, std::string &outMatchedType);
    // Shared position guard used by all matchers.
    static bool fingerprintPositionMatches(const TargetFingerprint &fp, const ASFixedRect &bbox, const ASFixedRect &cropBox);
};

} // namespace wipepdf
