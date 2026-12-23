#include "WatermarkService.h"
#include "BackupService.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace wipepdf {

// Diagnostics: append a line to %TEMP%\WipePDF_Plugin.log (mirrors SelectionTool::DiagLog).
static void WmDiagLog(const char *fmt, ...) {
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
            fprintf(fp, "[WatermarkService] %s\n", line);
            fclose(fp);
        }
    }
}

static bool float_eq(float a, float b) {
    return std::fabs(a - b) < 2.0f; // 2 pt tolerance
}

// Transform a candidate element bbox into page space when the fingerprint was
// picked inside a Form XObject (candidate bbox is in Form-local coordinates).
// Returns false if no transformation applies (top-level element).
static bool PageSpaceBBox(const TargetFingerprint &fp, const ASFixedRect &bbox, ASFixedRect &out) {
    if (!fp.inForm) return false;
    ASFixedPoint tl = { bbox.left, bbox.top };
    ASFixedPoint br = { bbox.right, bbox.bottom };
    ASFixedPoint tl2, br2;
    ASFixedMatrixTransform(&tl2, (ASFixedMatrixP)&fp.formMatrix, (ASFixedPointP)&tl);
    ASFixedMatrixTransform(&br2, (ASFixedMatrixP)&fp.formMatrix, (ASFixedPointP)&br);
    out.left   = (tl2.h < br2.h) ? tl2.h : br2.h;
    out.right  = (tl2.h > br2.h) ? tl2.h : br2.h;
    out.bottom = (tl2.v < br2.v) ? tl2.v : br2.v;
    out.top    = (tl2.v > br2.v) ? tl2.v : br2.v;
    return true;
}

// Minimal GBK -> Unicode (CJK + common symbols) table covering the Chinese
// keywords this plugin searches for. Each entry is the GBK lead+trail byte
// pair and the corresponding Unicode code point.
struct GbkEntry { unsigned short gbk; unsigned short uni; };
static const GbkEntry kGbkTable[] = {
    // 淘宝 微信 加群 公众号
    {0xCCD4, 0x6DD8}, {0xB1A6, 0x5B9D},
    {0xCEA2, 0x5FAE}, {0xD0C5, 0x4FE1},
    {0xBCD3, 0x52A0}, {0xC8BA, 0x7FA4},
    {0xB9AB, 0x516C}, {0xD6DA, 0x4F17}, {0xBAC5, 0x53F7},
    // 水印 盗版 暴力 破解
    {0xCBAE, 0x6C34}, {0xD3A1, 0x5370},
    {0xB5C1, 0x76D7}, {0xB0E6, 0x7248},
    {0xB1A9, 0x66B4}, {0xC1A6, 0x529B},
    {0xC6C6, 0x7834}, {0xBDE2, 0x89E3},
    // 扫描 备注
    {0xC9A8, 0x626B}, {0xC3E8, 0x63CF},
    {0xB1B8, 0x5907}, {0xD7A2, 0x6CE8},
    // 全能王 (CamScanner footer)
    {0xC8AB, 0x5168}, {0xC4DC, 0x80FD}, {0xCDF5, 0x738B},
    // 链接 广告
    {0xC1B4, 0x94FE}, {0xBDD3, 0x63A5},
    {0xB9E3, 0x5E7F}, {0xB8E6, 0x544A},
    // 二维码 验证 电话 手机
    {0xB6FE, 0x4E8C}, {0xCEAC, 0x7EF4}, {0xC2EB, 0x7801},
    {0xD1E9, 0x9A8C}, {0xD6A4, 0x8BC1},
    {0xB5E7, 0x7535}, {0xBBB0, 0x8BDD},
    {0xCAD6, 0x624B}, {0xBBFA, 0x673A},
};
// Reverse lookup: Unicode code point -> GBK byte pair (from kGbkTable).
static unsigned short UniToGbk(unsigned short uni) {
    for (const auto &e : kGbkTable) {
        if (e.uni == uni) return e.gbk;
    }
    return 0;
}

// Decode a UTF-8 string into UTF-16 code units (native endianness).
static std::vector<unsigned short> Utf8ToUtf16(const std::string &s) {
    std::vector<unsigned short> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        unsigned int cp;
        if (c < 0x80) { cp = c; i += 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F); i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6)
                 | ((unsigned char)s[i + 2] & 0x3F); i += 3;
        } else { cp = 0xFFFD; i += 1; }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back((unsigned short)(0xD800 | (cp >> 10)));
            out.push_back((unsigned short)(0xDC00 | (cp & 0x3FF)));
        } else {
            out.push_back((unsigned short)cp);
        }
    }
    return out;
}

// Encode a keyword (UTF-8) into a byte pattern for the given target encoding
// and search for it inside the raw text-run bytes. Returns true on a hit.
static bool KeywordHitEncoded(const std::string &raw, const std::string &utf8Keyword,
                              bool utf16, bool bigEndian) {
    std::vector<unsigned short> units = Utf8ToUtf16(utf8Keyword);
    std::string pat;
    if (!utf16) {
        for (unsigned short u : units) {
            unsigned short gbk = UniToGbk(u);
            if (gbk == 0) return false; // char not in table, cannot encode
            pat.push_back((char)(gbk >> 8));
            pat.push_back((char)(gbk & 0xFF));
        }
    } else {
        for (unsigned short u : units) {
            if (bigEndian) { pat.push_back((char)(u >> 8)); pat.push_back((char)(u & 0xFF)); }
            else           { pat.push_back((char)(u & 0xFF)); pat.push_back((char)(u >> 8)); }
        }
    }
    return raw.find(pat) != std::string::npos;
}

// Helper: true when every byte is printable ASCII (0x20..0x7E).
// (Note: std::string::find_first_not_of(" -~") does NOT support regex ranges —
// it only checked the 3 literal chars ' ', '-', '~', breaking all ASCII keywords!)
static bool IsAsciiString(const std::string &s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

// Helper: case-insensitive substring search
static bool ContainsSubstrCaseInsensitive(const std::string &str, const std::string &sub) {
    if (sub.empty() || str.size() < sub.size()) return false;
    auto it = std::search(
        str.begin(), str.end(),
        sub.begin(), sub.end(),
        [](char ch1, char ch2) { return std::tolower((unsigned char)ch1) == std::tolower((unsigned char)ch2); }
    );
    return it != str.end();
}

// v1.10.3: 网址类水印的“纯网址”检查。
// 按空白拆词，去掉词首尾标点后，每个词都必须含 ASCII 水印关键词（网址片段）；
// 含 "www." 的词，"www." 前面只能是空或以 "://" 结尾（防止 "Welcometowww.x.cn" 这类粘连正文）。
// 只要混有一个普通单词（如标题 "Welcome to www.x.cn"），就视为正文/标题，不当水印。
static bool IsPureUrlText(const std::string &text, const std::vector<std::string> &keywords) {
    bool hasUrlToken = false;
    size_t i = 0, n = text.size();
    while (i < n) {
        while (i < n && std::isspace((unsigned char)text[i])) ++i;
        size_t start = i;
        while (i < n && !std::isspace((unsigned char)text[i])) ++i;
        if (start == i) break;
        std::string tok = text.substr(start, i - start);
        // 去掉词首尾的 ASCII 标点（括号、引号、逗号等）；非 ASCII 字节保留，视为文字
        size_t b = 0, e = tok.size();
        while (b < e && (unsigned char)tok[b] < 0x80 && std::ispunct((unsigned char)tok[b])) ++b;
        while (e > b && (unsigned char)tok[e - 1] < 0x80 && std::ispunct((unsigned char)tok[e - 1])) --e;
        if (b >= e) continue; // 纯标点
        tok = tok.substr(b, e - b);

        bool isUrl = false;
        for (const auto &kw : keywords) {
            if (kw.empty() || !IsAsciiString(kw)) continue;
            if (ContainsSubstrCaseInsensitive(tok, kw)) { isUrl = true; break; }
        }
        if (!isUrl) return false;

        std::string lower = tok;
        for (auto &c : lower) c = (char)std::tolower((unsigned char)c);
        size_t w = lower.find("www.");
        if (w != std::string::npos && w > 0) {
            if (w < 3 || lower.compare(w - 3, 3, "://") != 0) return false;
        }
        hasUrlToken = true;
    }
    return hasUrlToken;
}

// v1.10.8 改进1: 判断一段文字里是否“确实含有一个网址”（www.x.y 或 label.顶级域）。
// 只按 ASCII 的域名结构识别：CID/子集字体返回的高位字节不会凑出 "www." 或 ".com"，
// 所以即便 run 文字是中英文混排甚至含乱码也不会误中；"图3.9""GB/T 1.1""5.3.2" 也不会命中。
static bool ContainsWebAddress(const std::string &text) {
    std::string low = text;
    for (auto &c : low) c = (char)std::tolower((unsigned char)c);
    if (low.find("://") != std::string::npos) return true;
    size_t w = 0;
    while ((w = low.find("www.", w)) != std::string::npos) {
        size_t after = w + 4;
        if (after < low.size() && std::isalnum((unsigned char)low[after])) return true;
        w = after;
    }
    static const char *tlds[] = {"com","cn","net","org","cc","co","vip","top","xyz",
                                 "info","site","online","club","biz","pro","gov","edu","io"};
    for (const char *tld : tlds) {
        std::string dot = std::string(".") + tld;
        size_t pos = 0;
        while ((pos = low.find(dot, pos)) != std::string::npos) {
            size_t e = pos + dot.size();
            bool endOk = (e >= low.size()) || !std::isalnum((unsigned char)low[e]);
            bool labelOk = (pos > 0) &&
                           (std::isalnum((unsigned char)low[pos - 1]) || low[pos - 1] == '-');
            bool hasAlpha = false;
            long k = (long)pos - 1;
            while (k >= 0 && (std::isalnum((unsigned char)low[k]) || low[k] == '-')) {
                if (std::isalpha((unsigned char)low[k])) hasAlpha = true;
                --k;
            }
            if (endOk && labelOk && hasAlpha) return true;
            pos = e;
        }
    }
    return false;
}

// v1.10.8 改进1: 文字填充色是否为“浅灰/白”等水印惯用的浅色；黑色或深色正文返回 false。
static bool IsLightFillColor(const PDEGraphicState &gs) {
    if (gs.fillColorSpec.space == NULL) return false;
    ASAtom nm = PDEColorSpaceGetName(gs.fillColorSpec.space);
    const ASFixed *c = gs.fillColorSpec.value.color;
    auto F = [](ASFixed v) { return ASFixedToFloat(v); };
    if (nm == ASAtomFromString("DeviceGray") || nm == ASAtomFromString("G")) {
        return F(c[0]) >= 0.30f;
    }
    if (nm == ASAtomFromString("DeviceRGB") || nm == ASAtomFromString("RGB")) {
        return 0.30f * F(c[0]) + 0.59f * F(c[1]) + 0.11f * F(c[2]) >= 0.30f;
    }
    if (nm == ASAtomFromString("DeviceCMYK") || nm == ASAtomFromString("CMYK")) {
        float k = F(c[3]);
        float r = (1 - F(c[0])) * (1 - k), g = (1 - F(c[1])) * (1 - k), b = (1 - F(c[2])) * (1 - k);
        return 0.30f * r + 0.59f * g + 0.11f * b >= 0.30f;
    }
    return false; // 其他色彩空间保守按非浅色，避免误删
}

// 方案B(v1.10.11): 判断网址在其文本片段里是否“裸露”——即去掉该网址后，周围没有成词的
// 英文字母串（≥3 个连续 ASCII 字母算一个词）。水印里的网址旁边通常只有中文推广字或别的
// 网址（去掉后几乎没有英文词），而正文/标题里的网址往往嵌在英文句子中（如
// "Welcome to www.xxx.cn" 去掉网址后剩 "Welcometo"）。用它把“跨页重复的水印网址”和
// “正文里偶然重复出现、含网址的英文标题/句子”区分开，避免误删正文。
static bool IsBareUrlContext(const std::string &text, const std::string &url) {
    std::string t = text;
    // 去掉 url（大小写不敏感，去掉全部出现）
    if (!url.empty()) {
        std::string lowT, lowU;
        lowT.reserve(t.size());
        for (char c : t) lowT += (char)tolower((unsigned char)c);
        for (char c : url) lowU += (char)tolower((unsigned char)c);
        size_t pos;
        while ((pos = lowT.find(lowU)) != std::string::npos) {
            t.erase(pos, lowU.size());
            lowT.erase(pos, lowU.size());
        }
    }
    // 统计剩余文本里最长的连续 ASCII 字母串
    int run = 0, maxRun = 0;
    for (unsigned char c : t) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            if (++run > maxRun) maxRun = run;
        } else {
            run = 0;
        }
    }
    return maxRun <= 2; // 剩余英文词不超过 2 个字母 => 认为网址是裸露的（水印）
}

// 方案B(v1.10.11): 取出内容流 stmData 中位置 at 处字节所在的 PDF 字符串字面量 (...) 的内容，
// 用于对该网址所在的 Tj 文本做“裸网址”判别。找不到配对括号时回退为 at 附近 ±60 字节窗口。
static std::string GetEnclosingParenString(const std::string &stmData, size_t at) {
    size_t n = stmData.size();
    if (at >= n) return std::string();
    size_t lo = at;
    while (lo > 0) {
        if (stmData[lo] == '(' && (lo == 0 || stmData[lo - 1] != '\\')) break;
        if (stmData[lo] == ')' && lo != at) { lo = std::string::npos; break; }
        lo--;
    }
    if (lo != std::string::npos && lo < n && stmData[lo] == '(') {
        size_t hi = at;
        while (hi < n) {
            if (stmData[hi] == ')' && stmData[hi - 1] != '\\') break;
            hi++;
        }
        if (hi < n) return stmData.substr(lo + 1, hi - lo - 1);
    }
    size_t s = (at > 60) ? at - 60 : 0;
    size_t e = (at + 60 < n) ? at + 60 : n;
    return stmData.substr(s, e - s);
}

// Match a keyword against a PDF text-run's raw bytes. Keywords come in as
// standard UTF-8; the run bytes can be WinAnsi/Latin-1, GBK, UTF-16BE or
// UTF-16LE depending on how the producer embedded the text. ASCII/URL
// keywords match case-insensitively on raw bytes (and UTF-16 fallback);
// Chinese keywords are searched as their GBK and UTF-16 byte patterns.
static bool KeywordInRun(const std::string &raw, const std::string &utf8Keyword) {
    if (IsAsciiString(utf8Keyword))
        return ContainsSubstrCaseInsensitive(raw, utf8Keyword) ||
               KeywordHitEncoded(raw, utf8Keyword, true, true) ||
               KeywordHitEncoded(raw, utf8Keyword, true, false);
    return KeywordHitEncoded(raw, utf8Keyword, false, false) ||
           KeywordHitEncoded(raw, utf8Keyword, true, true) ||
           KeywordHitEncoded(raw, utf8Keyword, true, false);
}

// T3: 严格逐字节指纹比对。同一文档同款水印原始字节必然相同；
// 去除旧的 UTF-16 两字节归一化，避免奇数长度丢弃末字节导致“A”==“B”或空指纹全匹配。
static bool FingerprintExactMatch(const std::string &raw, const std::string &fpRaw) {
    if (fpRaw.empty()) return false;
    return raw == fpRaw;
}

// Save a full, independent copy of the current document state to %TEMP%\WipePDF_Backups\.
// Callers treat the returned path as a restore point BEFORE modifying the
// document. Returns an empty string when the backup cannot be created.
std::wstring WatermarkService::BackupDocumentToTemp(PDDoc pddoc) {
    return BackupService::CreateBackup(pddoc);
}

// Safely read up to maxRead bytes of decoded data from a CosStream.
// v1.10.5: outComplete（可选）为 true 表示整条流都已读完、没有被截断，也没有读取出错；
// 只有完整读到的流才允许被改写。
static std::string ReadCosStreamTextEx(CosObj stmObj, ASTCount maxRead, bool *outComplete) {
    if (outComplete) *outComplete = false;
    if (CosObjGetType(stmObj) != CosStream) return std::string();

    char * volatile rawBuf = NULL;
    volatile ASTCount totalBytes = 0;
    volatile bool complete = false;

    DURING
        ASStm stm = CosStreamOpenStm(stmObj, cosOpenFiltered);
        if (stm) {
            rawBuf = (char*)ASmalloc(maxRead + 1);
            if (rawBuf) {
                ASTCount bytesRead = 0;
                ASTCount got = 0;
                while (got < maxRead &&
                      (bytesRead = ASStmRead(rawBuf + got, 1, maxRead - got, stm)) > 0) {
                    got += bytesRead;
                }
                rawBuf[got] = '\0';
                totalBytes = got;
                if (got < maxRead) {
                    complete = true;
                } else {
                    char extra;
                    complete = (ASStmRead(&extra, 1, 1, stm) == 0);
                }
            }
            ASStmClose(stm);
        }
    HANDLER
        if (rawBuf) {
            ASfree(rawBuf);
            rawBuf = NULL;
        }
        totalBytes = 0;
        complete = false;
    END_HANDLER

    std::string result;
    if (rawBuf && totalBytes > 0) {
        result.assign(rawBuf, totalBytes);
        ASfree(rawBuf);
    } else if (rawBuf) {
        ASfree(rawBuf);
    }
    if (outComplete) *outComplete = complete;
    return result;
}

// Safely read up to 64KB of decoded text from a CosStream
static std::string ReadCosStreamText(CosObj stmObj) {
    return ReadCosStreamTextEx(stmObj, 65536, nullptr);
}

// ============================================================================
// Lightweight /ToUnicode CMap decoder & Tiling Pattern Watermark Analyzer
// ============================================================================

struct ToUnicodeMap {
    std::map<uint32_t, std::string> cidToUtf8;
    bool hasTwoByteKeys = false;
};

static void AppendUtf8CodePoint(std::string &out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

static int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static uint32_t ParseHexUInt(const std::string &hex) {
    uint32_t v = 0;
    for (char c : hex) {
        int d = HexVal(c);
        if (d >= 0) v = (v << 4) | (uint32_t)d;
    }
    return v;
}

static std::string HexUtf16BeToUtf8(const std::string &hex) {
    std::vector<uint8_t> bytes;
    int hi = -1;
    for (char c : hex) {
        int d = HexVal(c);
        if (d < 0) continue;
        if (hi < 0) hi = d;
        else { bytes.push_back((uint8_t)((hi << 4) | d)); hi = -1; }
    }
    if (hi >= 0) bytes.push_back((uint8_t)(hi << 4));

    std::string out;
    if (bytes.size() == 1) {
        AppendUtf8CodePoint(out, bytes[0]);
        return out;
    }
    for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
        uint32_t u = ((uint32_t)bytes[i] << 8) | bytes[i + 1];
        if (u >= 0xD800 && u <= 0xDBFF && i + 3 < bytes.size()) {
            uint32_t lo = ((uint32_t)bytes[i + 2] << 8) | bytes[i + 3];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                uint32_t cp = 0x10000 + (((u - 0xD800) << 10) | (lo - 0xDC00));
                AppendUtf8CodePoint(out, cp);
                i += 2;
                continue;
            }
        }
        AppendUtf8CodePoint(out, u);
    }
    return out;
}

static bool ReadNextHexToken(const std::string &s, size_t &pos, size_t endPos, std::string &outHex) {
    size_t lt = s.find('<', pos);
    if (lt == std::string::npos || lt >= endPos) return false;
    size_t gt = s.find('>', lt + 1);
    if (gt == std::string::npos || gt >= endPos) return false;
    outHex = s.substr(lt + 1, gt - lt - 1);
    pos = gt + 1;
    return true;
}

static void ParseToUnicodeCMap(const std::string &cmap, ToUnicodeMap &outMap) {
    // 1. beginbfchar ... endbfchar
    size_t p = 0;
    while ((p = cmap.find("beginbfchar", p)) != std::string::npos) {
        p += 11;
        size_t endBlock = cmap.find("endbfchar", p);
        if (endBlock == std::string::npos) break;
        std::string srcHex, dstHex;
        while (ReadNextHexToken(cmap, p, endBlock, srcHex) &&
               ReadNextHexToken(cmap, p, endBlock, dstHex)) {
            uint32_t cid = ParseHexUInt(srcHex);
            if (srcHex.size() > 2) outMap.hasTwoByteKeys = true;
            outMap.cidToUtf8[cid] = HexUtf16BeToUtf8(dstHex);
        }
        p = endBlock + 9;
    }

    // 2. beginbfrange ... endbfrange
    p = 0;
    while ((p = cmap.find("beginbfrange", p)) != std::string::npos) {
        p += 12;
        size_t endBlock = cmap.find("endbfrange", p);
        if (endBlock == std::string::npos) break;
        std::string startHex, endHex;
        while (ReadNextHexToken(cmap, p, endBlock, startHex) &&
               ReadNextHexToken(cmap, p, endBlock, endHex)) {
            uint32_t startCid = ParseHexUInt(startHex);
            uint32_t endCid = ParseHexUInt(endHex);
            if (startHex.size() > 2 || endHex.size() > 2) outMap.hasTwoByteKeys = true;

            while (p < endBlock && std::isspace((unsigned char)cmap[p])) ++p;
            if (p >= endBlock) break;

            if (cmap[p] == '[') {
                size_t closeBr = cmap.find(']', p + 1);
                if (closeBr == std::string::npos || closeBr > endBlock) break;
                size_t arrPos = p + 1;
                uint32_t cur = startCid;
                std::string dstHex;
                while (cur <= endCid && ReadNextHexToken(cmap, arrPos, closeBr, dstHex)) {
                    outMap.cidToUtf8[cur] = HexUtf16BeToUtf8(dstHex);
                    if (cur == endCid) break;
                    ++cur;
                }
                p = closeBr + 1;
            } else {
                std::string dstHex;
                if (!ReadNextHexToken(cmap, p, endBlock, dstHex)) break;
                uint32_t span = (endCid >= startCid) ? (endCid - startCid) : 0;
                if (span > 4096) span = 4096; // safety cap
                uint32_t baseCode = ParseHexUInt(dstHex);
                for (uint32_t offset = 0; offset <= span; ++offset) {
                    std::string utf8;
                    AppendUtf8CodePoint(utf8, baseCode + offset);
                    outMap.cidToUtf8[startCid + offset] = utf8;
                }
            }
        }
        p = endBlock + 10;
    }
}

static bool IsPdfDelimOrSpace(char c) {
    return std::isspace((unsigned char)c) ||
           c == '(' || c == ')' || c == '<' || c == '>' ||
           c == '[' || c == ']' || c == '{' || c == '}' ||
           c == '/' || c == '%';
}

// Check if a PDF content stream contains a specific standalone operator token
// (ignoring comments and literal strings).
static bool StreamHasOperator(const std::string &stm, const std::string &op) {
    size_t n = stm.size();
    size_t i = 0;
    while (i < n) {
        char c = stm[i];
        if (c == '%') {
            while (i < n && stm[i] != '\r' && stm[i] != '\n') ++i;
            continue;
        }
        if (c == '(') {
            int depth = 1;
            ++i;
            while (i < n && depth > 0) {
                if (stm[i] == '\\' && i + 1 < n) { i += 2; continue; }
                if (stm[i] == '(') ++depth;
                else if (stm[i] == ')') --depth;
                ++i;
            }
            continue;
        }
        if (c == '<') {
            if (i + 1 < n && stm[i + 1] == '<') { i += 2; continue; }
            size_t gt = stm.find('>', i + 1);
            i = (gt == std::string::npos) ? n : gt + 1;
            continue;
        }
        if (!IsPdfDelimOrSpace(c)) {
            size_t start = i;
            while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
            if (i - start == op.size() && stm.compare(start, op.size(), op) == 0) {
                return true;
            }
            continue;
        }
        ++i;
    }
    return false;
}

static std::string UnescapePdfLiteralString(const std::string &stm, size_t &i) {
    // Assumes stm[i] == '('
    std::string out;
    size_t n = stm.size();
    int depth = 1;
    ++i;
    while (i < n && depth > 0) {
        char c = stm[i++];
        if (c == '\\' && i < n) {
            char esc = stm[i++];
            if (esc == 'n') out.push_back('\n');
            else if (esc == 'r') out.push_back('\r');
            else if (esc == 't') out.push_back('\t');
            else if (esc == 'b') out.push_back('\b');
            else if (esc == 'f') out.push_back('\f');
            else if (esc == '(' || esc == ')' || esc == '\\') out.push_back(esc);
            else if (esc == '\r') { if (i < n && stm[i] == '\n') ++i; }
            else if (esc == '\n') { /* line continuation */ }
            else if (esc >= '0' && esc <= '7') {
                int val = esc - '0';
                for (int k = 0; k < 2 && i < n && stm[i] >= '0' && stm[i] <= '7'; ++k) {
                    val = (val << 3) | (stm[i++] - '0');
                }
                out.push_back((char)(val & 0xFF));
            } else {
                out.push_back(esc);
            }
        } else if (c == '(') {
            ++depth;
            out.push_back(c);
        } else if (c == ')') {
            --depth;
            if (depth > 0) out.push_back(c);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

static std::string DecodePdfHexStringBytes(const std::string &stm, size_t &i) {
    // Assumes stm[i] == '<' and not '<<'
    std::string out;
    size_t n = stm.size();
    ++i;
    int hi = -1;
    while (i < n && stm[i] != '>') {
        int d = HexVal(stm[i++]);
        if (d < 0) continue;
        if (hi < 0) hi = d;
        else { out.push_back((char)((hi << 4) | d)); hi = -1; }
    }
    if (hi >= 0) out.push_back((char)(hi << 4));
    if (i < n && stm[i] == '>') ++i;
    return out;
}

static std::string DecodeBytesWithCMap(const std::string &raw, const ToUnicodeMap &cmap) {
    std::string out;
    size_t i = 0;
    while (i < raw.size()) {
        if (i + 1 < raw.size()) {
            uint32_t k2 = ((uint32_t)(unsigned char)raw[i] << 8) | (unsigned char)raw[i + 1];
            auto it2 = cmap.cidToUtf8.find(k2);
            if (it2 != cmap.cidToUtf8.end()) {
                out += it2->second;
                i += 2;
                continue;
            }
        }
        uint32_t k1 = (unsigned char)raw[i];
        auto it1 = cmap.cidToUtf8.find(k1);
        if (it1 != cmap.cidToUtf8.end()) {
            out += it1->second;
            i += 1;
            continue;
        }
        i += (cmap.hasTwoByteKeys && i + 1 < raw.size()) ? 2 : 1;
    }
    return out;
}

struct FontMapCollector {
    std::map<std::string, ToUnicodeMap> fontMaps;
};

static ACCB1 ASBool ACCB2 CollectFontToUnicodeProc(CosObj key, CosObj value, void *clientData) {
    auto *collector = static_cast<FontMapCollector*>(clientData);
    if (CosObjGetType(key) == CosName && CosObjGetType(value) == CosDict) {
        const char *fname = ASAtomGetString(CosNameValue(key));
        if (fname) {
            CosObj tu = CosDictGet(value, ASAtomFromString("ToUnicode"));
            if (CosObjGetType(tu) == CosStream) {
                std::string cmapText = ReadCosStreamText(tu);
                if (!cmapText.empty()) {
                    ToUnicodeMap map;
                    ParseToUnicodeCMap(cmapText, map);
                    if (!map.cidToUtf8.empty()) {
                        collector->fontMaps[fname] = std::move(map);
                    }
                }
            }
        }
    }
    return true;
}

struct LowOpacityCheckCtx {
    bool hasLowOpacity = false;
};

static double GetCosNumberVal(CosObj obj, bool &ok) {
    CosType t = CosObjGetType(obj);
    if (t == CosReal) { ok = true; return (double)CosFloatValue(obj); }
    if (t == CosInteger) { ok = true; return (double)CosIntegerValue(obj); }
    ok = false;
    return 1.0;
}

static bool ExtGStateDictHasLowOpacity(CosObj gsDict) {
    if (CosObjGetType(gsDict) != CosDict) return false;
    bool ok = false;
    double ca = GetCosNumberVal(CosDictGet(gsDict, ASAtomFromString("ca")), ok);
    if (ok && ca <= 0.05) return true;
    double CA = GetCosNumberVal(CosDictGet(gsDict, ASAtomFromString("CA")), ok);
    if (ok && CA <= 0.05) return true;
    return false;
}

static bool ExtGStateNameHasLowOpacity(CosObj resources, const std::string &gsName) {
    if (gsName.empty() || CosObjGetType(resources) != CosDict) return false;
    CosObj egs = CosDictGet(resources, ASAtomFromString("ExtGState"));
    if (CosObjGetType(egs) != CosDict) return false;
    CosObj gsObj = CosDictGet(egs, ASAtomFromString(gsName.c_str()));
    return ExtGStateDictHasLowOpacity(gsObj);
}

static ACCB1 ASBool ACCB2 CheckLowOpacityExtGStateProc(CosObj key, CosObj value, void *clientData) {
    (void)key;
    auto *ctx = static_cast<LowOpacityCheckCtx*>(clientData);
    if (ExtGStateDictHasLowOpacity(value)) {
        ctx->hasLowOpacity = true;
        return false;
    }
    return true;
}

static bool HasLowOpacityExtGState(CosObj patDict) {
    if (CosObjGetType(patDict) != CosDict) return false;
    CosObj res = CosDictGet(patDict, ASAtomFromString("Resources"));
    if (CosObjGetType(res) != CosDict) return false;
    CosObj egs = CosDictGet(res, ASAtomFromString("ExtGState"));
    if (CosObjGetType(egs) != CosDict) return false;

    LowOpacityCheckCtx ctx;
    CosObjEnumProc cb = ASCallbackCreateProto(CosObjEnumProc, &CheckLowOpacityExtGStateProc);
    CosObjEnum(egs, cb, &ctx);
    ASCallbackDestroy(cb);
    return ctx.hasLowOpacity;
}

struct StreamTextSegment {
    std::string rawBytes;
    std::string decodedUtf8;
    double tfSize = 0.0;
    double tmScale = 1.0;
    // v1.10.8 改进1: 该段文字的填充色亮度（0=黑 … 1=白）。PDF 默认填充色为黑，故默认 0.0；
    // -1.0 表示无法判定（Pattern/ICC 等）——保守按非浅色处理。
    double fillLum = 0.0;
};

static bool ParsePdfNumber(const std::string &tok, double &outVal) {
    if (tok.empty()) return false;
    char *endPtr = NULL;
    double v = std::strtod(tok.c_str(), &endPtr);
    if (endPtr == tok.c_str() || *endPtr != '\0') return false;
    if (!std::isfinite(v)) return false;
    outVal = v;
    return true;
}

// Segment-level text extractor shared by Pattern analysis and T2-1 IsPureKeywordTextStream.
// Tracks active font (/ToUnicode), Tf font size, Tm scale, and 3 Tr (outHasInvisible = render mode 3 only).
static void ExtractStreamTextSegments(CosObj resources, const std::string &stm,
                                      std::vector<StreamTextSegment> &outSegments,
                                      bool &outHasTextShow,
                                      bool &outHasInvisible) {
    outSegments.clear();
    outHasTextShow = false;
    outHasInvisible = false;

    FontMapCollector collector;
    if (CosObjGetType(resources) == CosDict) {
        CosObj fonts = CosDictGet(resources, ASAtomFromString("Font"));
        if (CosObjGetType(fonts) == CosDict) {
            CosObjEnumProc cb = ASCallbackCreateProto(CosObjEnumProc, &CollectFontToUnicodeProc);
            CosObjEnum(fonts, cb, &collector);
            ASCallbackDestroy(cb);
        }
    }

    std::string activeFont;
    std::string lastName;
    double curTfSize = 0.0;
    double curTmScale = 1.0;
    double curFillLum = 0.0; // v1.10.8 改进1: 当前填充色亮度（PDF 默认黑=0）
    bool inBT = false;
    bool inArray = false;
    std::string pendingRaw;
    std::string pendingDecoded;
    std::vector<double> numStack;
    numStack.reserve(8);

    auto appendStringOperand = [&](const std::string &raw) {
        if (!inBT) return;
        std::string dec;
        auto it = collector.fontMaps.find(activeFont);
        if (it != collector.fontMaps.end()) {
            dec = DecodeBytesWithCMap(raw, it->second);
        } else {
            dec = raw;
        }
        if (inArray) {
            pendingRaw += raw;
            pendingDecoded += dec;
        } else {
            pendingRaw = raw;
            pendingDecoded = dec;
        }
    };

    size_t n = stm.size();
    size_t i = 0;

    while (i < n) {
        char c = stm[i];
        if (c == '%') {
            while (i < n && stm[i] != '\r' && stm[i] != '\n') ++i;
            continue;
        }
        if (std::isspace((unsigned char)c)) { ++i; continue; }
        if (c == '/') {
            ++i;
            size_t start = i;
            while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
            lastName = stm.substr(start, i - start);
            continue;
        }
        if (c == '(') {
            std::string raw = UnescapePdfLiteralString(stm, i);
            appendStringOperand(raw);
            continue;
        }
        if (c == '<') {
            if (i + 1 < n && stm[i + 1] == '<') { i += 2; continue; }
            std::string raw = DecodePdfHexStringBytes(stm, i);
            appendStringOperand(raw);
            continue;
        }
        if (c == '[') {
            inArray = true;
            pendingRaw.clear();
            pendingDecoded.clear();
            ++i;
            continue;
        }
        if (c == ']') {
            inArray = false;
            ++i;
            continue;
        }
        if (c == '>') { ++i; continue; }

        size_t start = i;
        while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
        std::string tok = stm.substr(start, i - start);

        double numVal = 0.0;
        if (ParsePdfNumber(tok, numVal)) {
            if (numStack.size() >= 8) numStack.erase(numStack.begin());
            numStack.push_back(numVal);
            continue;
        }

        if (tok == "g") {
            // 小写 g/rg/k 设置“填充色”（大写 G/RG/K 是描边色，忽略）。
            if (!numStack.empty()) curFillLum = numStack.back();
        } else if (tok == "rg") {
            if (numStack.size() >= 3) {
                size_t b = numStack.size() - 3;
                curFillLum = 0.30 * numStack[b] + 0.59 * numStack[b + 1] + 0.11 * numStack[b + 2];
            }
        } else if (tok == "k") {
            if (numStack.size() >= 4) {
                size_t b = numStack.size() - 4;
                double kk = numStack[b + 3];
                double r = (1 - numStack[b]) * (1 - kk);
                double gg = (1 - numStack[b + 1]) * (1 - kk);
                double bb = (1 - numStack[b + 2]) * (1 - kk);
                curFillLum = 0.30 * r + 0.59 * gg + 0.11 * bb;
            }
        } else if (tok == "sc" || tok == "scn" || tok == "cs") {
            curFillLum = -1.0; // 未知色彩空间，保守按非浅色
        } else if (tok == "Tf") {
            if (!lastName.empty()) activeFont = lastName;
            if (!numStack.empty()) curTfSize = std::fabs(numStack.back());
        } else if (tok == "Tm") {
            if (numStack.size() >= 6) {
                size_t base = numStack.size() - 6;
                double a = numStack[base + 0];
                double b = numStack[base + 1];
                double cc = numStack[base + 2];
                double d = numStack[base + 3];
                double sx = std::sqrt(a * a + b * b);
                double sy = std::sqrt(cc * cc + d * d);
                curTmScale = (sx > sy) ? sx : sy;
            }
        } else if (tok == "Tr") {
            // v1.10.2: 只有渲染模式 3（OCR 文字层的惯用隐藏方式）才算“需保护的隐形文字”。
            // 透明度为 0 的文字（如 111.pdf 中鼠标悬停会触发链接的隐形网址水印）不在此列，
            // 按普通文字处理：仍须通过“整条流只有水印文字 + 关键词 + 字号 >= 15.5pt”的检查。
            if (!numStack.empty() && (int)std::llround(numStack.back()) == 3) {
                outHasInvisible = true;
            }
        } else if (tok == "BT") {
            inBT = true;
            curTmScale = 1.0;
            inArray = false;
            pendingRaw.clear();
            pendingDecoded.clear();
        } else if (tok == "ET") {
            inBT = false;
            inArray = false;
            pendingRaw.clear();
            pendingDecoded.clear();
        } else if (tok == "Tj" || tok == "TJ" || tok == "'" || tok == "\"") {
            outHasTextShow = true;
            if (!pendingRaw.empty() || !pendingDecoded.empty()) {
                StreamTextSegment seg;
                seg.rawBytes = pendingRaw;
                seg.decodedUtf8 = pendingDecoded;
                seg.tfSize = curTfSize;
                seg.tmScale = curTmScale;
                seg.fillLum = curFillLum;
                outSegments.push_back(std::move(seg));
                pendingRaw.clear();
                pendingDecoded.clear();
            }
        }
        numStack.clear();
    }
}

static void ExtractPatternStreamText(CosObj patDict, const std::string &stm,
                                     std::string &outDecodedUtf8, std::string &outRawBytes) {
    CosObj res = CosNewNull();
    if (CosObjGetType(patDict) == CosDict) {
        res = CosDictGet(patDict, ASAtomFromString("Resources"));
    }
    std::vector<StreamTextSegment> segs;
    bool hasTextShow = false, hasInvisible = false;
    ExtractStreamTextSegments(res, stm, segs, hasTextShow, hasInvisible);
    for (const auto &seg : segs) {
        outRawBytes += seg.rawBytes;
        outDecodedUtf8 += seg.decodedUtf8;
    }
}

static bool MatchesWatermarkKeywords(const std::string &decodedUtf8, const std::string &rawBytes,
                                     const CleanOptions &opts, std::string &outKeyword) {
    if (opts.targetFingerprint.active && opts.targetFingerprint.type == kPDEText && !opts.targetFingerprint.textContent.empty()) {
        const std::string &fp = opts.targetFingerprint.textContent;
        if (ContainsSubstrCaseInsensitive(decodedUtf8, fp) || ContainsSubstrCaseInsensitive(rawBytes, fp)) {
            outKeyword = fp;
            return true;
        }
    }

    auto checkList = [&](const std::vector<std::string> &list) -> bool {
        for (const auto &kw : list) {
            if (kw.empty()) continue;
            bool kwAscii = IsAsciiString(kw);
            if (kwAscii) {
                if (ContainsSubstrCaseInsensitive(decodedUtf8, kw) || ContainsSubstrCaseInsensitive(rawBytes, kw)) {
                    outKeyword = kw;
                    return true;
                }
            } else {
                if (decodedUtf8.find(kw) != std::string::npos || KeywordInRun(rawBytes, kw)) {
                    outKeyword = kw;
                    return true;
                }
            }
        }
        return false;
    };

    if (opts.removeWatermarkPatterns || opts.removeKeywordText) {
        if (checkList(opts.watermarkKeywords)) return true;
        if (checkList(opts.customKeywords)) return true;
    }
    return false;
}

// Precision analyzer for Tiling Pattern (/PatternType 1) watermarks.
// Safety-first guard:
//  1) Only /PatternType 1 (Tiling Pattern) streams are inspected; Shading Patterns are skipped.
//  2) Must contain text operators (BT ... ET) — geometric hatch/grid patterns are NEVER touched.
//  3) Default mode requires decoded text (/ToUnicode CMap + raw) to explicitly match a watermark keyword.
//  4) Stealth low-opacity (/ca <= 0.05) or invisible (3 Tr) text patterns without keywords are
//     only removed when opts.removeTransparentText is explicitly enabled.
static bool IsWatermarkTilingPattern(CosObj patObj, const CleanOptions &opts, std::string &outKeyword) {
    if (CosObjGetType(patObj) != CosStream) return false;
    CosObj patDict = CosStreamDict(patObj);
    if (CosObjGetType(patDict) != CosDict) return false;

    CosObj ptObj = CosDictGet(patDict, ASAtomFromString("PatternType"));
    if (CosObjGetType(ptObj) != CosInteger || CosIntegerValue(ptObj) != 1) return false;

    std::string stmData = ReadCosStreamText(patObj);
    if (stmData.empty()) return false;

    // Mandatory guard: pure geometric patterns without text are never classified as text-pattern watermarks.
    if (!StreamHasOperator(stmData, "BT") || !StreamHasOperator(stmData, "ET")) return false;

    std::string decodedUtf8, rawBytes;
    ExtractPatternStreamText(patDict, stmData, decodedUtf8, rawBytes);

    if (MatchesWatermarkKeywords(decodedUtf8, rawBytes, opts, outKeyword)) {
        return true;
    }

    // Optional stealth check: only active when user explicitly enabled removeTransparentText.
    if (opts.removeTransparentText) {
        if (HasLowOpacityExtGState(patDict) || stmData.find("3 Tr") != std::string::npos) {
            outKeyword = "InvisiblePatternText";
            return true;
        }
    }

    return false;
}

struct PatternCollectorCtx {
    const CleanOptions *opts;
    std::set<std::string> wmPatNames;
    std::vector<std::string> detectedKeywords;
};

static ACCB1 ASBool ACCB2 CollectWatermarkPatternsProc(CosObj key, CosObj value, void *clientData) {
    auto *ctx = static_cast<PatternCollectorCtx*>(clientData);
    if (CosObjGetType(key) == CosName) {
        const char *name = ASAtomGetString(CosNameValue(key));
        if (name) {
            std::string kw;
            if (IsWatermarkTilingPattern(value, *ctx->opts, kw)) {
                ctx->wmPatNames.insert(name);
                if (!kw.empty() &&
                    std::find(ctx->detectedKeywords.begin(), ctx->detectedKeywords.end(), kw) == ctx->detectedKeywords.end()) {
                    ctx->detectedKeywords.push_back(kw);
                }
            }
        }
    }
    return true;
}

static std::set<std::string> CollectPageWatermarkPatterns(PDPage page, const CleanOptions &opts,
                                                          std::vector<std::string> *outKeywords = NULL) {
    std::set<std::string> result;
    if (!page) return result;
    CosObj pageCos = PDPageGetCosObj(page);
    if (CosObjGetType(pageCos) != CosDict) return result;
    CosObj resObj = CosDictGet(pageCos, ASAtomFromString("Resources"));
    if (CosObjGetType(resObj) != CosDict) return result;
    CosObj patDict = CosDictGet(resObj, ASAtomFromString("Pattern"));
    if (CosObjGetType(patDict) != CosDict) return result;

    PatternCollectorCtx ctx;
    ctx.opts = &opts;
    CosObjEnumProc cb = ASCallbackCreateProto(CosObjEnumProc, &CollectWatermarkPatternsProc);
    CosObjEnum(patDict, cb, &ctx);
    ASCallbackDestroy(cb);

    if (outKeywords) {
        for (const auto &kw : ctx.detectedKeywords) {
            if (std::find(outKeywords->begin(), outKeywords->end(), kw) == outKeywords->end()) {
                outKeywords->push_back(kw);
            }
        }
    }
    return ctx.wmPatNames;
}

// Strict stream purity validator for CosArray Pattern stream deletion.
// Returns true ONLY if the stream draws confirmed watermark patterns and contains
// ZERO body-content operators (no text, no images/forms, no vector strokes, no non-watermark patterns).
static bool IsPureWatermarkPatternStream(const std::string &stm, const std::set<std::string> &wmPatNames) {
    if (wmPatNames.empty() || stm.empty() || stm.size() > 4096) return false;

    // Reject if any body-content operator is present.
    static const char *kForbiddenOps[] = {
        "BT", "ET", "Tj", "TJ", "Do", "BI", "ID",
        "m", "l", "c", "v", "y", "S", "s", "B", "b", "B*", "b*", "sh"
    };
    for (const char *op : kForbiddenOps) {
        if (StreamHasOperator(stm, op)) return false;
    }

    // Verify all scn/SCN pattern invocations belong exclusively to wmPatNames.
    bool sawWmPattern = false;
    std::string lastName;
    size_t n = stm.size();
    size_t i = 0;
    while (i < n) {
        char c = stm[i];
        if (c == '%') {
            while (i < n && stm[i] != '\r' && stm[i] != '\n') ++i;
            continue;
        }
        if (std::isspace((unsigned char)c)) { ++i; continue; }
        if (c == '/') {
            ++i;
            size_t start = i;
            while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
            lastName = stm.substr(start, i - start);
            continue;
        }
        if (c == '(') { UnescapePdfLiteralString(stm, i); continue; }
        if (c == '<') {
            if (i + 1 < n && stm[i + 1] == '<') { i += 2; continue; }
            size_t gt = stm.find('>', i + 1);
            i = (gt == std::string::npos) ? n : gt + 1;
            continue;
        }
        if (IsPdfDelimOrSpace(c)) { ++i; continue; }

        size_t start = i;
        while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
        std::string tok = stm.substr(start, i - start);
        if (tok == "scn" || tok == "SCN") {
            if (!lastName.empty()) {
                if (wmPatNames.count(lastName) > 0) {
                    sawWmPattern = true;
                } else {
                    // References a non-watermark pattern -> do NOT delete whole stream!
                    return false;
                }
            }
            lastName.clear();
        }
    }

    return sawWmPattern;
}

struct DictCountCtx {
    int count = 0;
};

static ACCB1 ASBool ACCB2 CountDictEntriesProc(CosObj key, CosObj value, void *clientData) {
    (void)key; (void)value;
    static_cast<DictCountCtx*>(clientData)->count++;
    return true;
}

// Physically remove unreferenced watermark pattern entries from /Resources/Pattern.
// If /Pattern becomes empty, remove /Pattern from /Resources as well.
static void CleanupUnusedWatermarkPatterns(PDPage page, const std::set<std::string> &candidatePatNames) {
    if (!page || candidatePatNames.empty()) return;

    CosObj pageCos = PDPageGetCosObj(page);
    if (CosObjGetType(pageCos) != CosDict) return;
    CosObj resObj = CosDictGet(pageCos, ASAtomFromString("Resources"));
    if (CosObjGetType(resObj) != CosDict) return;
    CosObj patDict = CosDictGet(resObj, ASAtomFromString("Pattern"));
    if (CosObjGetType(patDict) != CosDict) return;

    // Collect remaining content stream bytes on this page to ensure no live reference remains.
    std::string remainingContents;
    CosObj contentsObj = CosDictGet(pageCos, ASAtomFromString("Contents"));
    CosType cType = CosObjGetType(contentsObj);
    if (cType == CosStream) {
        remainingContents = ReadCosStreamText(contentsObj);
    } else if (cType == CosArray) {
        ASInt32 len = CosArrayLength(contentsObj);
        for (ASInt32 i = 0; i < len; ++i) {
            CosObj stm = CosArrayGet(contentsObj, i);
            if (CosObjGetType(stm) == CosStream) {
                remainingContents += ReadCosStreamText(stm);
                remainingContents.push_back('\n');
            }
        }
    }

    bool removedAny = false;
    for (const auto &patName : candidatePatNames) {
        std::string ref = "/" + patName;
        if (remainingContents.find(ref) == std::string::npos) {
            ASAtom keyAtom = ASAtomFromString(patName.c_str());
            if (CosDictKnown(patDict, keyAtom)) {
                CosDictRemove(patDict, keyAtom);
                removedAny = true;
            }
        }
    }

    if (removedAny) {
        DictCountCtx cnt;
        CosObjEnumProc cb = ASCallbackCreateProto(CosObjEnumProc, &CountDictEntriesProc);
        CosObjEnum(patDict, cb, &cnt);
        ASCallbackDestroy(cb);
        if (cnt.count == 0) {
            CosDictRemove(resObj, ASAtomFromString("Pattern"));
        }
    }
}

static bool IsAllWhitespace(const std::string &s) {
    for (unsigned char c : s) {
        if (!std::isspace(c)) return false;
    }
    return true;
}

// T2-1: 判断一段内容流（页面流或 Form XObject 流）是否“只画水印文字”。
// 全部条件满足才返回 true：长度受限、不含非文字绘制算子、含 BT/ET 与文字显示算子、
// 隐形文字受 allowInvisible 守卫、且每一段非空文字都命中关键词（ASCII 受字号守卫）。
static bool IsPureKeywordTextStream(const std::string &stm, CosObj resources,
                                    const std::vector<std::string> &keywords,
                                    bool sizeGuardForAscii,
                                    bool allowInvisible,
                                    bool rawBytesOnly,
                                    size_t maxLen,
                                    std::string &outKeyword) {
    if (keywords.empty() || stm.empty() || stm.size() > maxLen) return false;

    static const char *kForbiddenOps[] = {
        "BI", "ID", "EI", "Do", "sh",
        "S", "s", "f", "F", "f*", "B", "B*", "b", "b*"
    };
    for (const char *op : kForbiddenOps) {
        if (StreamHasOperator(stm, op)) return false;
    }

    if (!StreamHasOperator(stm, "BT") || !StreamHasOperator(stm, "ET")) return false;

    std::vector<StreamTextSegment> segs;
    bool hasTextShow = false;
    bool hasInvisible = false;
    ExtractStreamTextSegments(resources, stm, segs, hasTextShow, hasInvisible);

    if (!hasTextShow || segs.empty()) return false;
    if (hasInvisible && !allowInvisible) return false;

    int nonEmptyCount = 0;
    for (const auto &seg : segs) {
        if (IsAllWhitespace(seg.decodedUtf8) && IsAllWhitespace(seg.rawBytes)) {
            continue;
        }
        nonEmptyCount++;

        double effectiveSize = std::fabs(seg.tfSize) * seg.tmScale;
        bool segMatched = false;

        for (const auto &kw : keywords) {
            if (kw.empty()) continue;
            if (rawBytesOnly) {
                if (seg.rawBytes.find(kw) != std::string::npos) {
                    segMatched = true;
                    if (outKeyword.empty()) outKeyword = kw;
                    break;
                }
            } else {
                bool kwAscii = IsAsciiString(kw);
                if (kwAscii) {
                    if (sizeGuardForAscii && effectiveSize < 15.5) continue;
                    bool inDecoded = ContainsSubstrCaseInsensitive(seg.decodedUtf8, kw);
                    if (inDecoded || ContainsSubstrCaseInsensitive(seg.rawBytes, kw)) {
                        // v1.10.3: 一键模式下网址段必须“只有网址”，混有普通单词（如标题）不算水印
                        if (sizeGuardForAscii &&
                            !IsPureUrlText(inDecoded ? seg.decodedUtf8 : seg.rawBytes, keywords)) {
                            continue;
                        }
                        segMatched = true;
                        if (outKeyword.empty()) outKeyword = kw;
                        break;
                    }
                } else {
                    // v1.10.3: 中文推广词同样要求字号 >= 15.5pt，正文里的小字不删
                    if (sizeGuardForAscii && effectiveSize < 15.5) continue;
                    if (seg.decodedUtf8.find(kw) != std::string::npos ||
                        KeywordInRun(seg.rawBytes, kw)) {
                        segMatched = true;
                        if (outKeyword.empty()) outKeyword = kw;
                        break;
                    }
                }
            }
        }

        // v1.10.8 改进1: 关键词未命中时，再按“网址结构 + 浅色 + 字号达标”判定（仅一键模式）。
        // 可清除混在中文里、靠固定关键词表抓不到的盗版站链接（如 "库七七 www.kqqw.com 标准下载"）；
        // 黑色正文（默认亮度 0，含 T07/T16 等黑色含网址文本）因非浅色被排除，T13 的正文段因不含网址被排除。
        if (!segMatched && !rawBytesOnly && sizeGuardForAscii) {
            bool sizeOK = (allowInvisible && hasInvisible) || effectiveSize >= 15.5;
            bool light = seg.fillLum >= 0.30;
            if (sizeOK && light &&
                (ContainsWebAddress(seg.decodedUtf8) || ContainsWebAddress(seg.rawBytes))) {
                segMatched = true;
                if (outKeyword.empty()) outKeyword = "URL\xe6\xb0\xb4\xe5\x8d\xb0"; // "URL水印"
            }
        }

        // 只要有任何一段非空文字不含水印关键词，说明流内混有正文，整条流保留。
        if (!segMatched) return false;
    }

    return nonEmptyCount > 0;
}

// 方案B(v1.10.12): 解码版“纯水印网址流”判定。用于子集字体（Identity-H/CID）编码、
// 原始字节里没有 ASCII 网址、须按 /ToUnicode 解码才能看出是网址的情形（如“学兔兔 www.bzfxw.com”
// 用 SimSun Identity-H 写成 <005a...> 字形码）。判据：
//   · 不含图像/着色/Do 等绘制算符（仅文本），且有 BT/ET；
//   · 整条流的每个非空文字段，解码后都含某个“跨页重复水印网址”(wmUrls) 且该网址在段内裸露；
//     只要有一段是普通正文（含成词英文或不含水印网址），立即判否、保留整流。
// 满足以上即判为水印流——此类“整条流只有反复出现的裸网址”即便是不可见文字（Tr3 选择层）
// 也属水印，故不设 allowInvisible 守卫（正文的 OCR 隐形层是逐页不同的正文，不会是单一重复网址）。
static bool IsPureWatermarkUrlStream(const std::string &stm, CosObj resources,
                                     const std::set<std::string> &wmUrls,
                                     std::string &outKeyword) {
    if (wmUrls.empty() || stm.empty() || stm.size() > 4096) return false;

    static const char *kForbiddenOps[] = {
        "BI", "ID", "EI", "Do", "sh",
        "S", "s", "f", "F", "f*", "B", "B*", "b", "b*"
    };
    for (const char *op : kForbiddenOps) {
        if (StreamHasOperator(stm, op)) return false;
    }
    if (!StreamHasOperator(stm, "BT") || !StreamHasOperator(stm, "ET")) return false;

    std::vector<StreamTextSegment> segs;
    bool hasTextShow = false, hasInvisible = false;
    ExtractStreamTextSegments(resources, stm, segs, hasTextShow, hasInvisible);
    if (!hasTextShow || segs.empty()) return false;

    int nonEmptyCount = 0;
    for (const auto &seg : segs) {
        if (IsAllWhitespace(seg.decodedUtf8) && IsAllWhitespace(seg.rawBytes)) continue;
        nonEmptyCount++;
        bool segMatched = false;
        for (const auto &u : wmUrls) {
            if (u.empty()) continue;
            if (seg.decodedUtf8.find(u) != std::string::npos &&
                IsBareUrlContext(seg.decodedUtf8, u)) {
                segMatched = true;
                if (outKeyword.empty()) outKeyword = "URL\xe6\xb0\xb4\xe5\x8d\xb0(\xe8\xb7\xa8\xe9\xa1\xb5)"; // URL水印(跨页)
                break;
            }
        }
        if (!segMatched) return false; // 有正文段 => 保留整流
    }
    return nonEmptyCount > 0;
}

// T2-2: 校验页面流是否只包含 q / Q / cm / gs / Do（纯 XObject 包装流），并收集所有 Do 目标名称。
static bool IsPureDoWrapperStream(const std::string &stm, CosObj pageResources,
                                  std::vector<std::string> &outXObjNames,
                                  bool &outHasInvisible) {
    outXObjNames.clear();
    outHasInvisible = false;
    if (stm.empty()) return false;

    std::string lastName;
    size_t n = stm.size();
    size_t i = 0;

    while (i < n) {
        char c = stm[i];
        if (c == '%') {
            while (i < n && stm[i] != '\r' && stm[i] != '\n') ++i;
            continue;
        }
        if (std::isspace((unsigned char)c)) { ++i; continue; }
        if (c == '/') {
            ++i;
            size_t start = i;
            while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
            lastName = stm.substr(start, i - start);
            continue;
        }
        // 纯 Do 包装流不应含字符串、数组或字典
        if (c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}') {
            return false;
        }

        size_t start = i;
        while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
        std::string tok = stm.substr(start, i - start);

        double numVal = 0.0;
        if (ParsePdfNumber(tok, numVal)) continue;

        if (tok == "q" || tok == "Q" || tok == "cm") {
            continue;
        } else if (tok == "gs") {
            if (!lastName.empty() && ExtGStateNameHasLowOpacity(pageResources, lastName)) {
                outHasInvisible = true;
            }
            lastName.clear();
        } else if (tok == "Do") {
            if (lastName.empty()) return false;
            outXObjNames.push_back(lastName);
            lastName.clear();
        } else {
            return false;
        }
    }

    return !outXObjNames.empty();
}

// ============================================================================
// v1.10.6: 外部网站链接（Link 注释 + /URI 动作）识别
// ============================================================================

static std::string ToLowerAscii(std::string s) {
    for (auto &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// 链接是否没有可见边框：/BS /W 0、/Border [.. .. 0] 或 /C []（透明）任一成立。
// 都没写时按 PDF 规范默认有 1pt 边框，视为可见（宁漏删）。
static bool LinkBorderInvisible(CosObj annotDict) {
    CosObj bs = CosDictGet(annotDict, ASAtomFromString("BS"));
    if (CosObjGetType(bs) == CosDict) {
        CosObj w = CosDictGet(bs, ASAtomFromString("W"));
        bool ok = false;
        double wv = GetCosNumberVal(w, ok);
        if (ok && wv == 0.0) return true;
    }
    CosObj border = CosDictGet(annotDict, ASAtomFromString("Border"));
    if (CosObjGetType(border) == CosArray && CosArrayLength(border) >= 3) {
        bool ok = false;
        double wv = GetCosNumberVal(CosArrayGet(border, 2), ok);
        if (ok && wv == 0.0) return true;
    }
    CosObj color = CosDictGet(annotDict, ASAtomFromString("C"));
    if (CosObjGetType(color) == CosArray && CosArrayLength(color) == 0) return true;
    return false;
}

std::string WatermarkService::getLinkUri(PDAnnot annot, bool *outInvisibleBorder) {
    if (outInvisibleBorder) *outInvisibleBorder = false;
    if (!PDAnnotIsValid(annot)) return std::string();
    if (PDAnnotGetSubtype(annot) != ASAtomFromString("Link")) return std::string();
    CosObj dict = PDAnnotGetCosObj(annot);
    if (CosObjGetType(dict) != CosDict) return std::string();
    CosObj action = CosDictGet(dict, ASAtomFromString("A"));
    if (CosObjGetType(action) != CosDict) return std::string();
    CosObj s = CosDictGet(action, ASAtomFromString("S"));
    if (CosObjGetType(s) != CosName || CosNameValue(s) != ASAtomFromString("URI")) return std::string();
    CosObj uriObj = CosDictGet(action, ASAtomFromString("URI"));
    if (CosObjGetType(uriObj) != CosString) return std::string();
    ASTCount len = 0;
    char *p = CosStringValue(uriObj, &len);
    if (!p || len <= 0) return std::string();
    std::string uri = ToLowerAscii(std::string(p, (size_t)len));
    while (!uri.empty() && std::isspace((unsigned char)uri.back())) uri.pop_back();
    size_t st = 0;
    while (st < uri.size() && std::isspace((unsigned char)uri[st])) ++st;
    uri = uri.substr(st);
    while (!uri.empty() && uri.back() == '/') uri.pop_back();
    if (uri.empty()) return std::string();
    if (outInvisibleBorder) *outInvisibleBorder = LinkBorderInvisible(dict);
    return uri;
}

// 从规范化网址取出用于比对页面文字的主机名（去掉协议、路径、端口和开头的 "www."）。
static std::string UriHostForText(const std::string &uri) {
    std::string h = uri;
    size_t sch = h.find("://");
    if (sch != std::string::npos) h = h.substr(sch + 3);
    size_t cut = h.find_first_of("/?#:");
    if (cut != std::string::npos) h = h.substr(0, cut);
    if (h.compare(0, 4, "www.") == 0) h = h.substr(4);
    return h;
}

static void NormalizeRect(ASFixedRect &r) {
    if (r.left > r.right) std::swap(r.left, r.right);
    if (r.bottom > r.top) std::swap(r.bottom, r.top);
}

std::vector<WatermarkCandidate> WatermarkService::findLinksByUri(PDDoc pddoc, const std::string &normUri) {
    std::vector<WatermarkCandidate> out;
    if (!pddoc || normUri.empty()) return out;
    ASInt32 numPages = PDDocGetNumPages(pddoc);
    for (ASInt32 p = 0; p < numPages; ++p) {
        PDPage page = PDDocAcquirePage(pddoc, p);
        if (!page) continue;
        ASInt32 n = PDPageGetNumAnnots(page);
        for (ASInt32 a = 0; a < n; ++a) {
            PDAnnot annot = PDPageGetAnnot(page, a);
            if (getLinkUri(annot) != normUri) continue;
            WatermarkCandidate c;
            c.pageIndex = p;
            PDAnnotGetRect(annot, &c.bbox);
            NormalizeRect(c.bbox);
            c.selected = true;
            c.matchType = "Link";
            c.matchKeyword = normUri;
            c.elemType = kWmLinkAnnotCandidate;
            out.push_back(c);
        }
        PDPageRelease(page);
    }
    return out;
}

int WatermarkService::removeLinksByUri(PDDoc pddoc, const std::string &normUri) {
    int removed = 0;
    if (!pddoc || normUri.empty()) return 0;
    ASInt32 numPages = PDDocGetNumPages(pddoc);
    for (ASInt32 p = 0; p < numPages; ++p) {
        PDPage page = PDDocAcquirePage(pddoc, p);
        if (!page) continue;
        for (ASInt32 a = PDPageGetNumAnnots(page) - 1; a >= 0; --a) {
            PDAnnot annot = PDPageGetAnnot(page, a);
            if (getLinkUri(annot) == normUri) {
                PDPageRemoveAnnot(page, a);
                removed++;
            }
        }
        PDPageRelease(page);
    }
    if (removed > 0) PDDocSetFlags(pddoc, PDDocNeedsSave);
    return removed;
}

// 内容流里的文字（解码后或原始字节）是否提到了给定主机名之一（不区分大小写）。
static bool StreamTextMentionsAnyHost(const std::string &stm, CosObj resources,
                                      const std::vector<std::string> &hosts) {
    std::vector<StreamTextSegment> segs;
    bool hasShow = false, hasInv = false;
    ExtractStreamTextSegments(resources, stm, segs, hasShow, hasInv);
    for (const auto &seg : segs) {
        for (const auto &h : hosts) {
            if (h.empty()) continue;
            if (ContainsSubstrCaseInsensitive(seg.decodedUtf8, h) ||
                ContainsSubstrCaseInsensitive(seg.rawBytes, h)) {
                return true;
            }
        }
    }
    return false;
}

// Direct CosArray stream removal for isolated watermark streams (WorkPDF Form XObject streams,
// isolated pure watermark text streams, and pure Tiling Pattern watermark streams).
// Bypasses PDPageSetPDEContent to preserve original streams and avoid Acrobat Error 16.
// wmLinkHosts（可选，v1.10.6）：本页上被认定为水印的外部链接所指向的主机名。非空时，
// “独立存放、只有网址、字号 >= 15.5pt、且提到同一网站”的隐形文字流也按水印删除
// （隐形文字单独出现时仍按扫描识别文字层保护，见回归样本 T03）。
static bool CleanCosWatermarkStreams(PDPage page, const CleanOptions &opts, CleanResult &outRes,
                                     const std::vector<std::string> *wmLinkHosts = nullptr) {
    if (!page) return false;

    CosObj pageCos = PDPageGetCosObj(page);
    if (CosObjGetType(pageCos) != CosDict) return false;

    CosObj contentsObj = CosDictGet(pageCos, ASAtomFromString("Contents"));
    if (CosObjGetType(contentsObj) != CosArray) return false;

    ASInt32 numStreams = CosArrayLength(contentsObj);
    if (numStreams <= 1) return false;

    // T2-3: 区分点选模式与一键清除模式的关键词来源，不混用。
    std::vector<std::string> searchKeywords;
    bool sizeGuardForAscii = true;
    bool allowInvisible = opts.removeTransparentText;
    bool rawBytesOnly = false;

    if (opts.targetFingerprint.active) {
        if (opts.targetFingerprint.type == kPDEText && opts.targetFingerprint.textContent.size() >= 4) {
            searchKeywords.push_back(opts.targetFingerprint.textContent);
            sizeGuardForAscii = false;
            allowInvisible = true;
            rawBytesOnly = true;
        }
    } else if (opts.removeKeywordText) {
        for (const auto &kw : opts.watermarkKeywords) {
            searchKeywords.push_back(kw);
        }
        for (const auto &kw : opts.customKeywords) {
            searchKeywords.push_back(kw);
        }
    }

    std::set<std::string> wmPatNames;
    if (opts.removeWatermarkPatterns || opts.removePatternFills ||
        (opts.targetFingerprint.active && opts.targetFingerprint.type == kPDEText)) {
        wmPatNames = CollectPageWatermarkPatterns(page, opts);
    }

    if (searchKeywords.empty() && wmPatNames.empty()) return false;

    CosObj resObj = CosDictGet(pageCos, ASAtomFromString("Resources"));
    CosObj xobjDict = CosNewNull();
    if (CosObjGetType(resObj) == CosDict) {
        xobjDict = CosDictGet(resObj, ASAtomFromString("XObject"));
    }

    bool anyRemoved = false;
    bool removedPatternStream = false;

    for (ASInt32 i = numStreams - 1; i >= 0; --i) {
        CosObj stmObj = CosArrayGet(contentsObj, i);
        if (CosObjGetType(stmObj) != CosStream) continue;

        std::string stmData = ReadCosStreamText(stmObj);
        if (stmData.empty() || stmData.size() > 4096) continue;

        // 0. Pure Tiling Pattern watermark stream check (strict whitelist, unchanged)
        if (!wmPatNames.empty() && IsPureWatermarkPatternStream(stmData, wmPatNames)) {
            CosArrayRemoveNth(contentsObj, i);
            anyRemoved = true;
            removedPatternStream = true;
            outRes.removedPatternPaths++;
            outRes.totalRemoved++;
            continue;
        }

        if (searchKeywords.empty() || stmData.size() > 2048) continue;

        bool isWatermark = false;
        std::string matchedKw;

        // T2-1 & T2-2: 严格区分纯水印文字流与纯 Form XObject 包装流，绝不扫描图片像素或正文混写流。
        if (StreamHasOperator(stmData, "Do")) {
            std::vector<std::string> xobjNames;
            bool wrapperInvisible = false;
            if (CosObjGetType(xobjDict) == CosDict &&
                IsPureDoWrapperStream(stmData, resObj, xobjNames, wrapperInvisible)) {
                // v1.10.2: 包装流上的低透明度 gs 不再单独阻止删除（只认渲染模式 3 为需保护的隐形文字），
                // 被调用的 Form 仍须逐个通过 IsPureKeywordTextStream 的纯水印 + 字号检查。
                (void)wrapperInvisible;
                bool allFormsAreWatermarks = true;
                for (const auto &xname : xobjNames) {
                    CosObj targetXObj = CosDictGet(xobjDict, ASAtomFromString(xname.c_str()));
                    if (CosObjGetType(targetXObj) != CosStream) {
                        allFormsAreWatermarks = false;
                        break;
                    }
                    CosObj xDict = CosStreamDict(targetXObj);
                    CosObj subtypeObj = CosDictGet(xDict, ASAtomFromString("Subtype"));
                    // 仅允许 /Subtype /Form；/Image 或其他类型一律视为非水印，保留整条流。
                    if (CosObjGetType(subtypeObj) != CosName ||
                        CosNameValue(subtypeObj) != ASAtomFromString("Form")) {
                        allFormsAreWatermarks = false;
                        break;
                    }
                    CosObj formRes = CosDictGet(xDict, ASAtomFromString("Resources"));
                    if (CosObjGetType(formRes) != CosDict) {
                        formRes = resObj;
                    }
                    std::string xdata = ReadCosStreamText(targetXObj);
                    if (!IsPureKeywordTextStream(xdata, formRes, searchKeywords,
                                                 sizeGuardForAscii, allowInvisible,
                                                 rawBytesOnly, 4096, matchedKw)) {
                        allFormsAreWatermarks = false;
                        break;
                    }
                }
                if (allFormsAreWatermarks) {
                    isWatermark = true;
                }
            }
        } else {
            isWatermark = IsPureKeywordTextStream(stmData, resObj, searchKeywords,
                                                  sizeGuardForAscii, allowInvisible,
                                                  rawBytesOnly, 2048, matchedKw);
            // v1.10.6: 隐形网址 + 同页同网站的水印链接，两样证据同时成立才删除隐形文字流。
            if (!isWatermark && !allowInvisible && !opts.targetFingerprint.active &&
                wmLinkHosts && !wmLinkHosts->empty()) {
                std::vector<std::string> urlKeywords;
                for (const auto &kw : searchKeywords) {
                    if (!kw.empty() && IsAsciiString(kw)) urlKeywords.push_back(kw);
                }
                std::string kw2;
                if (!urlKeywords.empty() &&
                    IsPureKeywordTextStream(stmData, resObj, urlKeywords, true, true, false, 2048, kw2) &&
                    StreamTextMentionsAnyHost(stmData, resObj, *wmLinkHosts)) {
                    isWatermark = true;
                    matchedKw = kw2;
                    WmDiagLog("CleanCos: invisible URL text stream removed together with its watermark link (kw=%s)",
                              kw2.c_str());
                }
            }
        }

        // 方案B(v1.10.11): 该直写文本流含“跨页重复出现、且在所在 Tj 文本里裸露”的文字网址
        // → 整条短流判为网址水印。流长已 <=2048（见上）；两道证据缺一不可：
        //   ① 跨页反复出现（opts.watermarkTextUrls，正文/一次性网址不在其中）；
        //   ② 网址在其文本片段里裸露（旁边无英文成词，排除“含网址的英文正文标题/句子”）。
        // 命中后连带删除同流中的中英混排推广字（如“标准资料收藏家…易启标准网…”整行）。
        // 点选模式 watermarkTextUrls 为空，不触发。
        if (!isWatermark && !opts.watermarkTextUrls.empty()) {
            for (const auto &u : opts.watermarkTextUrls) {
                if (u.empty()) continue;
                size_t at = stmData.find(u);
                if (at == std::string::npos) continue;
                if (!IsBareUrlContext(GetEnclosingParenString(stmData, at), u)) continue;
                isWatermark = true;
                matchedKw = "URL\xe6\xb0\xb4\xe5\x8d\xb0(\xe8\xb7\xa8\xe9\xa1\xb5)"; // URL水印(跨页)
                WmDiagLog("CleanCos: stream removed by repeated bare text-URL watermark: %s", u.c_str());
                break;
            }
        }

        // 方案B 扩展(v1.10.12): 子集字体字形码编码的水印流，原始字节无 ASCII 网址，
        // 上面的 stmData.find 匹配不到；此处解码(ToUnicode)后判定“整条流只有跨页重复的裸网址”。
        // 覆盖 QGDW 这类“学兔兔 www.bzfxw.com”用 Identity-H 写成 <005a...> 的可见灰色页眉流，
        // 以及其配套的不可见(Tr3)大字选择层流；正文流因含正文段被 IsPureWatermarkUrlStream 保留。
        if (!isWatermark && !opts.watermarkTextUrls.empty()) {
            std::string kw3;
            if (IsPureWatermarkUrlStream(stmData, resObj, opts.watermarkTextUrls, kw3)) {
                isWatermark = true;
                matchedKw = kw3;
                WmDiagLog("CleanCos: decoded pure watermark-URL stream removed (CID/ToUnicode)");
            }
        }

        if (isWatermark) {
            CosArrayRemoveNth(contentsObj, i);
            anyRemoved = true;
            outRes.removedKeywordText++;
            outRes.totalRemoved++;
        }
    }

    if (removedPatternStream) {
        CleanupUnusedWatermarkPatterns(page, wmPatNames);
    }

    if (anyRemoved) {
        PDPageNotifyContentsDidChange(page);
        return true;
    }

    return false;
}

// ============================================================================
// v1.10.5: 内容格式不规范页面的异常隔离与备用清理
// 有些 PDF 的页面内容写法不规范（如“水印标记”与“保存/恢复绘图状态”交叉嵌套），
// 屏幕显示没问题，但 Acrobat 逐项解析（PDE）时会报错 16。以前这个错误会中断整个清理。
// ============================================================================

// 获取页面 PDE 内容；Acrobat 无法解析时返回 NULL 并置 outFailed=true，绝不把异常抛给调用方。
static PDEContent SafeAcquirePDEContent(PDPage page, ASInt32 pageIndex, const char *where, bool &outFailed) {
    PDEContent volatile content = NULL;
    volatile bool failed = false;
    volatile ASInt32 err = 0;
    DURING
        content = PDPageAcquirePDEContent(page, gExtensionID);
    HANDLER
        failed = true;
        err = ERRORCODE;
        content = NULL;
    END_HANDLER
    outFailed = failed;
    if (failed) {
        WmDiagLog("%s: page %d content cannot be parsed by Acrobat (err=%d), skipped",
                  where, (int)pageIndex + 1, (int)err);
    }
    return content;
}

// 写回页面 PDE 内容；失败返回 false（页面保持原样）。
static bool SafeSetPDEContent(PDPage page, ASInt32 pageIndex, const char *where) {
    volatile bool ok = false;
    volatile ASInt32 err = 0;
    DURING
        PDPageSetPDEContent(page, gExtensionID);
        PDPageNotifyContentsDidChange(page);
        ok = true;
    HANDLER
        err = ERRORCODE;
    END_HANDLER
    if (!ok) {
        WmDiagLog("%s: page %d PDPageSetPDEContent failed (err=%d), page left unchanged",
                  where, (int)pageIndex + 1, (int)err);
    }
    return ok;
}

static void SafeReleasePDEContent(PDPage page) {
    DURING
        PDPageReleasePDEContent(page, gExtensionID);
    HANDLER
    END_HANDLER
}

// 判断 BDC 的属性字典文本（<<...>>）里是否写有 /Subtype /Watermark。
static bool InlineDictHasWatermarkSubtype(const std::string &dictText) {
    size_t pos = 0;
    while ((pos = dictText.find("/Subtype", pos)) != std::string::npos) {
        size_t i = pos + 8;
        if (i < dictText.size() && !IsPdfDelimOrSpace(dictText[i])) { pos = i; continue; } // 如 /SubtypeX
        while (i < dictText.size() && std::isspace((unsigned char)dictText[i])) ++i;
        if (dictText.compare(i, 10, "/Watermark") == 0 &&
            (i + 10 >= dictText.size() || IsPdfDelimOrSpace(dictText[i + 10]))) {
            return true;
        }
        pos = i;
    }
    return false;
}

// 跳过一个以 '(' 开头的字面字符串，返回其后的位置。
static size_t SkipLiteralString(const std::string &s, size_t i) {
    int depth = 1;
    ++i;
    while (i < s.size() && depth > 0) {
        if (s[i] == '\\' && i + 1 < s.size()) { i += 2; continue; }
        if (s[i] == '(') ++depth;
        else if (s[i] == ')') --depth;
        ++i;
    }
    return i;
}

// 跳过一个以 "<<" 开头的字典（可嵌套，内含字符串），返回其后的位置；格式错误返回 npos。
static size_t SkipDictionary(const std::string &s, size_t i) {
    int depth = 0;
    size_t n = s.size();
    while (i < n) {
        char c = s[i];
        if (c == '(') { i = SkipLiteralString(s, i); continue; }
        if (c == '<' && i + 1 < n && s[i + 1] == '<') { depth++; i += 2; continue; }
        if (c == '>' && i + 1 < n && s[i + 1] == '>') {
            depth--; i += 2;
            if (depth == 0) return i;
            continue;
        }
        if (c == '<') { // 十六进制字符串
            size_t gt = s.find('>', i + 1);
            if (gt == std::string::npos) return std::string::npos;
            i = gt + 1;
            continue;
        }
        ++i;
    }
    return std::string::npos;
}

// 在一条页面内容流里找出“画水印块”的 `/名称 Do` 调用，并把这两个记号替换成等长空格。
// 只认两种证据（都与现有规则一致，不为某份样本定做）：
//  (a) 被调用的 Form 只画水印文字——与“多段内容页整段删除”同一套 IsPureKeywordTextStream 检查
//      （混有正文即保留、字号 >= 15.5pt、网址须为纯网址、受保护的隐形文字不动）；
//  (b) 调用位于 PDF 标准水印标记 /Artifact <</Subtype /Watermark>> BDC ... EMC 之内且目标是 Form
//      ——与正常页面上“整块删除标准水印标记块”的规则一致；标记必须在本流内正常闭合，否则不认。
// 不删除也不移动任何 q/Q/BDC/EMC，内容结构保持原样。流格式异常时放弃（返回 0，宁漏删）。
static int RemoveWatermarkDoCallsInStream(std::string &stm, CosObj resObj,
                                          const std::vector<std::string> &keywords,
                                          const CleanOptions &opts,
                                          int &outKeywordForms, int &outStdMarked) {
    outKeywordForms = 0;
    outStdMarked = 0;
    if (stm.empty() || CosObjGetType(resObj) != CosDict) return 0;
    CosObj xobjDict = CosDictGet(resObj, ASAtomFromString("XObject"));
    if (CosObjGetType(xobjDict) != CosDict) return 0;
    CosObj propsDict = CosDictGet(resObj, ASAtomFromString("Properties"));

    struct Operand { char kind; size_t start; size_t end; }; // kind: 'n' 名称 'd' 字典 'o' 其他
    struct Marked { bool isWm; std::vector<std::pair<size_t, size_t>> pending; };

    std::vector<Operand> operands;
    std::vector<Marked> mcStack;
    std::vector<std::pair<size_t, size_t>> committed;
    std::map<std::string, int> formVerdict; // 0 非水印 1 纯水印文字 Form；-1 不是 Form
    int committedKeyword = 0;
    int committedStd = 0;

    auto classifyForm = [&](const std::string &name) -> int {
        auto it = formVerdict.find(name);
        if (it != formVerdict.end()) return it->second;
        int verdict = -1;
        CosObj x = CosDictGet(xobjDict, ASAtomFromString(name.c_str()));
        if (CosObjGetType(x) == CosStream) {
            CosObj xDict = CosStreamDict(x);
            CosObj st = CosDictGet(xDict, ASAtomFromString("Subtype"));
            if (CosObjGetType(st) == CosName && CosNameValue(st) == ASAtomFromString("Form")) {
                verdict = 0;
                if (!keywords.empty()) {
                    CosObj formRes = CosDictGet(xDict, ASAtomFromString("Resources"));
                    if (CosObjGetType(formRes) != CosDict) formRes = resObj;
                    std::string xdata = ReadCosStreamText(x);
                    std::string kw;
                    if (IsPureKeywordTextStream(xdata, formRes, keywords, true,
                                                opts.removeTransparentText, false, 4096, kw)) {
                        verdict = 1;
                    }
                }
            }
        }
        formVerdict[name] = verdict;
        return verdict;
    };

    auto isWatermarkBDC = [&](const std::vector<Operand> &ops) -> bool {
        if (ops.size() < 2) return false;
        const Operand &tagOp = ops[ops.size() - 2];
        const Operand &propOp = ops[ops.size() - 1];
        if (tagOp.kind != 'n') return false;
        std::string tag = stm.substr(tagOp.start + 1, tagOp.end - tagOp.start - 1);
        if (tag != "Artifact" && tag != "Watermark") return false;
        if (propOp.kind == 'd') {
            return InlineDictHasWatermarkSubtype(stm.substr(propOp.start, propOp.end - propOp.start));
        }
        if (propOp.kind == 'n' && CosObjGetType(propsDict) == CosDict) {
            std::string pname = stm.substr(propOp.start + 1, propOp.end - propOp.start - 1);
            CosObj pd = CosDictGet(propsDict, ASAtomFromString(pname.c_str()));
            if (CosObjGetType(pd) == CosDict) {
                CosObj st = CosDictGet(pd, ASAtomFromString("Subtype"));
                return CosObjGetType(st) == CosName && CosNameValue(st) == ASAtomFromString("Watermark");
            }
        }
        return false;
    };

    size_t n = stm.size();
    size_t i = 0;
    while (i < n) {
        char c = stm[i];
        if (c == '%') {
            while (i < n && stm[i] != '\r' && stm[i] != '\n') ++i;
            continue;
        }
        if (std::isspace((unsigned char)c)) { ++i; continue; }
        if (c == '(') {
            size_t s = i;
            i = SkipLiteralString(stm, i);
            operands.push_back({'o', s, i});
            continue;
        }
        if (c == '<') {
            size_t s = i;
            if (i + 1 < n && stm[i + 1] == '<') {
                i = SkipDictionary(stm, i);
                if (i == std::string::npos) return 0;
                operands.push_back({'d', s, i});
            } else {
                size_t gt = stm.find('>', i + 1);
                if (gt == std::string::npos) return 0;
                i = gt + 1;
                operands.push_back({'o', s, i});
            }
            continue;
        }
        if (c == '[' || c == ']' || c == '{' || c == '}' || c == '>' || c == ')') {
            ++i;
            continue;
        }
        if (c == '/') {
            size_t s = i;
            ++i;
            while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
            operands.push_back({'n', s, i});
            continue;
        }

        size_t s = i;
        while (i < n && !IsPdfDelimOrSpace(stm[i])) ++i;
        std::string tok = stm.substr(s, i - s);
        double numVal = 0.0;
        if (ParsePdfNumber(tok, numVal) || tok == "true" || tok == "false" || tok == "null") {
            operands.push_back({'o', s, i});
            continue;
        }

        // 以下为操作符
        if (tok == "BI") {
            // 内嵌图片：跳过到 ID 之后的二进制数据，直到独立的 EI
            size_t idPos = std::string::npos;
            size_t j = i;
            while (j + 1 < n) {
                if (stm[j] == 'I' && stm[j + 1] == 'D' &&
                    IsPdfDelimOrSpace(stm[j - 1]) && (j + 2 >= n || IsPdfDelimOrSpace(stm[j + 2]))) {
                    idPos = j;
                    break;
                }
                ++j;
            }
            if (idPos == std::string::npos) return 0;
            size_t k = idPos + 3;
            size_t eiPos = std::string::npos;
            while (k + 1 < n) {
                if (stm[k] == 'E' && stm[k + 1] == 'I' && std::isspace((unsigned char)stm[k - 1]) &&
                    (k + 2 >= n || IsPdfDelimOrSpace(stm[k + 2]))) {
                    eiPos = k;
                    break;
                }
                ++k;
            }
            if (eiPos == std::string::npos) return 0;
            i = eiPos + 2;
        } else if (tok == "BDC") {
            mcStack.push_back({isWatermarkBDC(operands), {}});
        } else if (tok == "BMC") {
            mcStack.push_back({false, {}});
        } else if (tok == "EMC") {
            if (mcStack.empty()) return 0; // 标记不配对，放弃本流
            Marked top = mcStack.back();
            mcStack.pop_back();
            if (top.isWm) {
                for (const auto &r : top.pending) committed.push_back(r);
                committedStd += (int)top.pending.size();
            }
        } else if (tok == "Do") {
            if (!operands.empty() && operands.back().kind == 'n') {
                const Operand &nameOp = operands.back();
                std::string name = stm.substr(nameOp.start + 1, nameOp.end - nameOp.start - 1);
                int verdict = classifyForm(name);
                Marked *wmLevel = nullptr;
                for (auto it = mcStack.rbegin(); it != mcStack.rend(); ++it) {
                    if (it->isWm) { wmLevel = &(*it); break; }
                }
                if (verdict == 1) {
                    committed.push_back({nameOp.start, i});
                    committedKeyword++;
                } else if (verdict == 0 && wmLevel) {
                    wmLevel->pending.push_back({nameOp.start, i});
                }
            }
        }
        operands.clear();
    }

    // 未闭合的标准水印标记里的候选全部放弃（mcStack 中剩余的 pending 不提交）。
    for (const auto &r : committed) {
        for (size_t p = r.first; p < r.second && p < stm.size(); ++p) stm[p] = ' ';
    }
    outKeywordForms = committedKeyword;
    outStdMarked = committedStd;
    return (int)committed.size();
}

// 用新数据替换页面的一条内容流（Flate 压缩）。stmIndex < 0 表示 /Contents 直接就是这条流。
static bool ReplacePageContentStream(PDPage page, CosObj contentsObj, ASInt32 stmIndex, const std::string &data) {
    CosObj pageCos = PDPageGetCosObj(page);
    CosDoc cosDoc = CosObjGetDoc(pageCos);
    const char *buf = data.data();
    ASArraySize len = (ASArraySize)data.size();
    volatile bool ok = false;
    ASStm volatile mem = NULL;
    DURING
        mem = ASMemStmRdOpen(buf, len);
        CosObj attrs = CosNewDict(cosDoc, false, 1);
        CosDictPut(attrs, ASAtomFromString("Filter"), CosNewName(cosDoc, false, ASAtomFromString("FlateDecode")));
        CosObj newStm = CosNewStream(cosDoc, true, mem, 0, true, attrs, CosNewNull(), (CosByteMax)len);
        ASStmClose(mem);
        mem = NULL;
        if (stmIndex < 0) {
            CosDictPut(pageCos, ASAtomFromString("Contents"), newStm);
        } else {
            CosArrayPut(contentsObj, stmIndex, newStm);
        }
        ok = true;
    HANDLER
        if (mem) ASStmClose(mem);
    END_HANDLER
    return ok;
}

// ---- 二维仿射矩阵（PDF cm：点为行向量，point·M = (a*x+c*y+e, b*x+d*y+f)） ----
struct WmAffine { double a, b, c, d, e, f; };
// 返回 A·B（A 先作用于点）
static WmAffine WmAffineMul(const WmAffine &A, const WmAffine &B) {
    WmAffine r;
    r.a = A.a * B.a + A.b * B.c;
    r.b = A.a * B.b + A.b * B.d;
    r.c = A.c * B.a + A.d * B.c;
    r.d = A.c * B.b + A.d * B.d;
    r.e = A.e * B.a + A.f * B.c + B.e;
    r.f = A.e * B.b + A.f * B.d + B.f;
    return r;
}
static bool WmAffineInverse(const WmAffine &M, WmAffine &out) {
    double det = M.a * M.d - M.b * M.c;
    if (fabs(det) < 1e-9) return false;
    out.a = M.d / det;  out.b = -M.b / det;
    out.c = -M.c / det; out.d = M.a / det;
    out.e = (M.c * M.f - M.d * M.e) / det;
    out.f = (M.b * M.e - M.a * M.f) / det;
    return true;
}

// v1.10.9: 计算页面内容流的“遗留坐标变换”——即在最外层（未被 q/Q 包裹）执行、
// 直到内容末尾仍生效的 cm 变换的累积矩阵。某些 PDF（如本样本）在内容流里写了一条
// 裸 cm（无配对 q/Q），会作用到其后拼接的所有内容；若直接追加白块而不补偿，白块就会
// 被这条 cm 缩放/平移而错位。返回该累积矩阵，调用方用其逆矩阵把坐标系拉回页面默认空间。
static WmAffine ComputeContentLeftoverMatrix(CosObj pageCos) {
    WmAffine M = {1, 0, 0, 1, 0, 0};
    CosObj contentsObj = CosDictGet(pageCos, ASAtomFromString("Contents"));
    std::vector<CosObj> streams;
    int t = CosObjGetType(contentsObj);
    if (t == CosStream) {
        streams.push_back(contentsObj);
    } else if (t == CosArray) {
        ASInt32 cnt = CosArrayLength(contentsObj);
        for (ASInt32 k = 0; k < cnt; ++k) {
            CosObj s = CosArrayGet(contentsObj, k);
            if (CosObjGetType(s) == CosStream) streams.push_back(s);
        }
    } else {
        return M;
    }

    std::string data;
    for (CosObj &s : streams) { data += ReadCosStreamTextEx(s, 4 * 1024 * 1024, nullptr); data += "\n"; }

    const size_t N = data.size();
    size_t i = 0;
    int depth = 0;
    double nums[6] = {0, 0, 0, 0, 0, 0};
    int ncount = 0;
    auto isws = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0';
    };
    auto isdelim = [](char c) {
        return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
               c == '{' || c == '}' || c == '/' || c == '%';
    };
    while (i < N) {
        char c = data[i];
        if (isws(c)) { i++; continue; }
        if (c == '%') { while (i < N && data[i] != '\n' && data[i] != '\r') i++; continue; }
        if (c == '(') {                 // 文本字符串：跳过（内含的 q/Q/cm 字节不是操作符）
            int pd = 1; i++;
            while (i < N && pd > 0) {
                char d = data[i];
                if (d == '\\') { i += 2; continue; }
                if (d == '(') pd++; else if (d == ')') pd--;
                i++;
            }
            ncount = 0; continue;
        }
        if (c == '<') {
            if (i + 1 < N && data[i + 1] == '<') { i += 2; continue; }  // 字典起始
            i++; while (i < N && data[i] != '>') i++; if (i < N) i++;    // 十六进制字符串
            ncount = 0; continue;
        }
        if (c == '>' || c == '[' || c == ']' || c == '{' || c == '}') { i++; continue; }
        if (c == '/') {                 // 名字对象
            i++; while (i < N && !isws(data[i]) && !isdelim(data[i])) i++;
            continue;
        }
        if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.') {
            size_t st = i; i++;
            while (i < N && !isws(data[i]) && !isdelim(data[i])) i++;
            double v = strtod(data.substr(st, i - st).c_str(), nullptr);
            if (ncount < 6) { nums[ncount++] = v; }
            else { for (int j = 0; j < 5; j++) nums[j] = nums[j + 1]; nums[5] = v; }
            continue;
        }
        // 操作符（字母 token）
        size_t st = i;
        while (i < N && !isws(data[i]) && !isdelim(data[i])) i++;
        std::string op = data.substr(st, i - st);
        if (op == "q") { depth++; }
        else if (op == "Q") { if (depth > 0) depth--; }
        else if (op == "cm") {
            if (depth == 0 && ncount >= 6) {
                WmAffine C = {nums[0], nums[1], nums[2], nums[3], nums[4], nums[5]};
                M = WmAffineMul(C, M);   // 新 CTM = C · 旧CTM（C 先作用）
            }
        }
        else if (op == "BI") {          // 内联图像：跳到以空白分隔的 EI 之后（其间是二进制数据）
            size_t j = i;
            while (j + 1 < N) {
                if (data[j] == 'E' && data[j + 1] == 'I' &&
                    (j == 0 || isws(data[j - 1])) && (j + 2 >= N || isws(data[j + 2]))) {
                    j += 2; break;
                }
                j++;
            }
            i = j;
        }
        ncount = 0;                     // 操作符消费掉其前面的操作数
    }
    return M;
}

// v1.10.9: 涂白兜底——Acrobat 的 PDE 图层写不动本页（错误16）时，直接在 Cos 层往页面内容
// 末尾追加一条“白色矩形填充”流，绕开 PDPageSetPDEContent。rect 为页面用户空间坐标（pt）。
// 追加在最后，保证白块画在最上层，覆盖其下的水印文字与扫描底图。
static bool AppendWhiteRectCosStream(PDPage page, const ASFixedRect &rect) {
    CosObj pageCos = PDPageGetCosObj(page);
    if (CosObjGetType(pageCos) != CosDict) return false;
    CosDoc cosDoc = CosObjGetDoc(pageCos);

    float l = ASFixedToFloat(rect.left), b = ASFixedToFloat(rect.bottom);
    float w = ASFixedToFloat(rect.right - rect.left);
    float h = ASFixedToFloat(rect.top - rect.bottom);
    if (w <= 0.0f || h <= 0.0f) return false;

    // 若页面内容流里有未复原的裸 cm，先在白块前加上它的逆变换，把坐标系拉回页面默认空间，
    // 否则白块会被该 cm 缩放/平移而偏离框选位置（表现为“涂白往下偏”）。
    char cmPrefix[128]; cmPrefix[0] = '\0';
    WmAffine lm = ComputeContentLeftoverMatrix(pageCos);
    bool nearIdentity = fabs(lm.a - 1) < 1e-6 && fabs(lm.d - 1) < 1e-6 &&
                        fabs(lm.b) < 1e-6 && fabs(lm.c) < 1e-6 &&
                        fabs(lm.e) < 1e-6 && fabs(lm.f) < 1e-6;
    if (!nearIdentity) {
        WmAffine inv;
        if (WmAffineInverse(lm, inv)) {
            snprintf(cmPrefix, sizeof(cmPrefix), "%.6f %.6f %.6f %.6f %.6f %.6f cm\n",
                     inv.a, inv.b, inv.c, inv.d, inv.e, inv.f);
        }
    }

    char body[384];
    int n = snprintf(body, sizeof(body),
                     "\nq\n%s1 1 1 rg\n%.2f %.2f %.2f %.2f re\nf\nQ\n", cmPrefix, l, b, w, h);
    if (n <= 0) return false;

    volatile bool ok = false;
    ASStm volatile mem = NULL;
    DURING
        mem = ASMemStmRdOpen(body, (ASArraySize)n);
        CosObj attrs = CosNewDict(cosDoc, false, 1);
        CosDictPut(attrs, ASAtomFromString("Filter"),
                   CosNewName(cosDoc, false, ASAtomFromString("FlateDecode")));
        CosObj newStm = CosNewStream(cosDoc, true, mem, 0, true, attrs, CosNewNull(), (CosByteMax)n);
        ASStmClose(mem);
        mem = NULL;

        CosObj contentsObj = CosDictGet(pageCos, ASAtomFromString("Contents"));
        if (CosObjGetType(contentsObj) == CosArray) {
            CosArrayInsert(contentsObj, CosArrayLength(contentsObj), newStm);
        } else if (CosObjGetType(contentsObj) == CosStream) {
            CosObj arr = CosNewArray(cosDoc, false, 2);
            CosArrayInsert(arr, 0, contentsObj);
            CosArrayInsert(arr, 1, newStm);
            CosDictPut(pageCos, ASAtomFromString("Contents"), arr);
        } else {
            CosDictPut(pageCos, ASAtomFromString("Contents"), newStm);
        }
        // 通知 Acrobat：本页内容已直接在 Cos 层改动，请重新渲染（否则屏幕仍显示旧缓存）。
        PDPageNotifyContentsDidChange(page);
        ok = true;
    HANDLER
        if (mem) ASStmClose(mem);
    END_HANDLER
    return ok;
}

// 备用清理入口（仅一键清除使用）：Acrobat 无法逐项解析本页时，直接在内容流里删除水印块调用。
// 返回 true 表示确实删除了东西。
static bool CleanCosWatermarkDoCalls(PDPage page, ASInt32 pageIndex, const CleanOptions &opts, CleanResult &outRes) {
    if (!page || opts.targetFingerprint.active) return false;

    CosObj pageCos = PDPageGetCosObj(page);
    if (CosObjGetType(pageCos) != CosDict) return false;
    CosObj resObj = CosDictGet(pageCos, ASAtomFromString("Resources"));
    if (CosObjGetType(resObj) != CosDict) return false;
    CosObj contentsObj = CosDictGet(pageCos, ASAtomFromString("Contents"));

    std::vector<std::string> keywords;
    if (opts.removeKeywordText) {
        keywords.insert(keywords.end(), opts.watermarkKeywords.begin(), opts.watermarkKeywords.end());
        keywords.insert(keywords.end(), opts.customKeywords.begin(), opts.customKeywords.end());
    }

    std::vector<std::pair<ASInt32, CosObj>> streams; // (下标, 流)；下标 -1 表示 /Contents 本身
    if (CosObjGetType(contentsObj) == CosStream) {
        streams.push_back({-1, contentsObj});
    } else if (CosObjGetType(contentsObj) == CosArray) {
        ASInt32 cnt = CosArrayLength(contentsObj);
        for (ASInt32 k = 0; k < cnt; ++k) {
            CosObj s = CosArrayGet(contentsObj, k);
            if (CosObjGetType(s) == CosStream) streams.push_back({k, s});
        }
    } else {
        return false;
    }

    bool anyRemoved = false;
    for (const auto &entry : streams) {
        bool complete = false;
        std::string data = ReadCosStreamTextEx(entry.second, 4 * 1024 * 1024, &complete);
        if (!complete || data.empty()) {
            WmDiagLog("fallback: page %d stream %d not fully readable, left unchanged", (int)pageIndex + 1, (int)entry.first);
            continue;
        }
        int kwForms = 0, stdMarked = 0;
        int removed = RemoveWatermarkDoCallsInStream(data, resObj, keywords, opts, kwForms, stdMarked);
        if (removed <= 0) continue;
        if (!ReplacePageContentStream(page, contentsObj, entry.first, data)) {
            WmDiagLog("fallback: page %d stream %d rewrite failed, left unchanged", (int)pageIndex + 1, (int)entry.first);
            continue;
        }
        anyRemoved = true;
        outRes.removedKeywordText += kwForms;
        outRes.removedStdWatermarks += stdMarked;
        outRes.totalRemoved += removed;
        WmDiagLog("fallback: page %d stream %d removed %d watermark Do call(s) (keyword forms=%d, std marked=%d)",
                  (int)pageIndex + 1, (int)entry.first, removed, kwForms, stdMarked);
    }

    if (anyRemoved) {
        DURING
            PDPageNotifyContentsDidChange(page);
        HANDLER
        END_HANDLER
    }
    return anyRemoved;
}

bool WatermarkService::tryCleanPagePDE(PDPage page, const CleanOptions &opts, const ASFixedRect &cropBox,
                                       const std::set<std::string> &wmPatNames, CleanResult &outRes) {
    PDEContent volatile content = NULL;
    volatile bool ok = false;
    volatile bool written = false;
    volatile ASInt32 err = 0;
    DURING
        content = PDPageAcquirePDEContent(page, gExtensionID);
        if (content) {
            outRes = cleanPageContent(page, content, opts, cropBox);
            if (outRes.totalRemoved > 0) {
                PDPageSetPDEContent(page, gExtensionID);
                written = true;
                if (!wmPatNames.empty() && outRes.removedPatternPaths > 0) {
                    CleanupUnusedWatermarkPatterns(page, wmPatNames);
                }
                PDPageNotifyContentsDidChange(page);
            }
        }
        ok = true;
    HANDLER
        err = ERRORCODE;
    END_HANDLER
    if (content) SafeReleasePDEContent(page);
    if (!ok) {
        WmDiagLog("cleanDocument: page PDE processing raised err=%d (written=%d)", (int)err, written ? 1 : 0);
        if (written) return true; // 内容已写回，只是后续收尾出错，按已处理计
        outRes = CleanResult();
        return false;
    }
    return true;
}

CleanResult WatermarkService::cleanActiveDocument(const CleanOptions &opts) {
    AVDoc avDoc = AVAppGetActiveDoc();
    if (!avDoc) return CleanResult();
    PDDoc pdDoc = AVDocGetPDDoc(avDoc);
    if (!pdDoc) return CleanResult();

    return cleanDocument(pdDoc, opts);
}

// 方案B(v1.10.11): 收集一页内容流里“作为文字出现的网址”（ASCII 域名 token）。
// 扫描解码后的内容流字节，找 www. / http(s):// 开头、由 URL 字符组成的片段，
// 用 ContainsWebAddress 复核后按原样（大小写、字节）存入集合，供跨页重复统计与后续按字节匹配。
static void CollectPageTextUrls(PDPage page, std::set<std::string> &out) {
    if (!page) return;
    CosObj pageCos = PDPageGetCosObj(page);
    if (CosObjGetType(pageCos) != CosDict) return;
    CosObj contents = CosDictGet(pageCos, ASAtomFromString("Contents"));
    std::vector<CosObj> streams;
    int t = CosObjGetType(contents);
    if (t == CosStream) {
        streams.push_back(contents);
    } else if (t == CosArray) {
        ASInt32 c = CosArrayLength(contents);
        for (ASInt32 k = 0; k < c; ++k) {
            CosObj s = CosArrayGet(contents, k);
            if (CosObjGetType(s) == CosStream) streams.push_back(s);
        }
    } else {
        return;
    }
    auto isUrlChar = [](unsigned char c) -> bool {
        if (c <= 0x20 || c >= 0x80) return false;              // 空白或非 ASCII 结束
        if (c == '(' || c == ')' || c == '\\' ||               // PDF 字符串分隔/转义
            c == '<' || c == '>' || c == '[' || c == ']' ||
            c == '{' || c == '}') return false;
        return true;
    };
    // 从一段文字里抽取所有网址 token，去结尾标点后校验，命中即并入 out。
    auto harvestUrls = [&](const std::string &d) {
        size_t n = d.size();
        for (size_t i = 0; i + 4 <= n;) {
            bool atWww  = (d.compare(i, 4, "www.") == 0);
            bool atHttp = (i + 7 <= n && d.compare(i, 7, "http://") == 0) ||
                          (i + 8 <= n && d.compare(i, 8, "https://") == 0);
            if (atWww || atHttp) {
                size_t j = i;
                while (j < n && isUrlChar((unsigned char)d[j])) j++;
                std::string tok = d.substr(i, j - i);
                while (!tok.empty()) {                          // 去掉结尾标点
                    char c = tok.back();
                    if (c == '.' || c == ',' || c == ';' || c == ':' || c == '-') tok.pop_back();
                    else break;
                }
                if (tok.size() >= 6 && ContainsWebAddress(tok)) out.insert(tok);
                i = (j > i) ? j : i + 1;
            } else {
                i++;
            }
        }
    };
    // v1.10.12: 页面 /Resources（取字体 /ToUnicode，用于解码子集字体字形码编码的网址）。
    CosObj res = CosDictGet(pageCos, ASAtomFromString("Resources"));
    for (CosObj &s : streams) {
        std::string d = ReadCosStreamText(s);
        // ① 原始流字节里直接出现的 ASCII 网址（如 Times-Roman 真 ASCII 的网址流）。
        harvestUrls(d);
        // ② 子集字体（Identity-H/CID）编码的网址，原始字节无 ASCII，需按 /ToUnicode 解码后再找。
        std::vector<StreamTextSegment> segs;
        bool hasShow = false, hasInv = false;
        ExtractStreamTextSegments(res, d, segs, hasShow, hasInv);
        for (const auto &seg : segs) {
            if (!seg.decodedUtf8.empty()) harvestUrls(seg.decodedUtf8);
        }
    }
}

CleanResult WatermarkService::cleanDocument(PDDoc pddoc, const CleanOptions &optsIn) {
    CleanResult totalRes;
    if (!pddoc) return totalRes;

    // 本地可写副本：预扫描结果（跨页重复文字网址）写入 opts.watermarkTextUrls，供各删除路径使用。
    CleanOptions opts = optsIn;

    // Safety net covering every destructive entry point that runs the full
    // rule set (one-click clean and batch): snapshot the pristine document
    // before touching it. T5: 备份失败即停止修改，绝不无备份改动原文档。
    totalRes.backupPath = BackupDocumentToTemp(pddoc);
    if (totalRes.backupPath.empty()) {
        totalRes.backupFailed = true;
        return totalRes;
    }

    ASInt32 numPages = PDDocGetNumPages(pddoc);

    // v1.10.6: 先统计全文的外部网站链接：同一网址（无可见边框）反复出现，才认定为水印链接。
    // 目录、页内跳转（非 URI 动作）从不计入。
    // v1.10.8 改进2: 门槛从“过半页”放宽到“>=3 页且 >= 页数的 1/3”，
    // 覆盖 117/235 这类“接近半数但差一点”的隐形链接水印；仍只限隐形边框的外部链接。
    std::set<std::string> wmLinkUris;
    if (!opts.removeLinks && opts.removeRepeatedUriLinks && !opts.targetFingerprint.active) {
        std::map<std::string, int> pagesWithUri;
        for (ASInt32 p = 0; p < numPages; ++p) {
            PDPage page = PDDocAcquirePage(pddoc, p);
            if (!page) continue;
            std::set<std::string> onPage;
            ASInt32 n = PDPageGetNumAnnots(page);
            for (ASInt32 a = 0; a < n; ++a) {
                bool invisible = false;
                std::string uri = getLinkUri(PDPageGetAnnot(page, a), &invisible);
                if (!uri.empty() && invisible) onPage.insert(uri);
            }
            for (const auto &u : onPage) pagesWithUri[u]++;
            PDPageRelease(page);
        }
        for (const auto &kv : pagesWithUri) {
            if (kv.second >= 3 && kv.second * 3 >= numPages) {
                wmLinkUris.insert(kv.first);
                WmDiagLog("cleanDocument: repeated external link treated as watermark: %s (%d of %d pages)",
                          kv.first.c_str(), kv.second, (int)numPages);
            }
        }
    }

    // 方案B(v1.10.11): 预扫描“作为文字出现、且跨多页反复出现的网址”。
    // 同一网址 >=3 页且 >= 页数的 1/3 才认定为水印网址——正文里的网址不会这样反复出现，
    // 页眉页脚虽重复但不含网址，故不会误删正文。命中集合的文字网址及其所在短水印流/同 run
    // 一律清除，不受字号/颜色守卫限制（见 CleanCosWatermarkStreams 与 getWatermarkTextRuns）。
    std::set<std::string> wmTextUrls;
    if (opts.removeKeywordText && !opts.targetFingerprint.active) {
        std::map<std::string, int> pagesWithUrl;
        for (ASInt32 p = 0; p < numPages; ++p) {
            PDPage page = PDDocAcquirePage(pddoc, p);
            if (!page) continue;
            std::set<std::string> onPage;
            CollectPageTextUrls(page, onPage);
            for (const auto &u : onPage) pagesWithUrl[u]++;
            PDPageRelease(page);
        }
        for (const auto &kv : pagesWithUrl) {
            if (kv.second >= 3 && kv.second * 3 >= numPages) {
                wmTextUrls.insert(kv.first);
                WmDiagLog("cleanDocument: repeated text URL treated as watermark: %s (%d of %d pages)",
                          kv.first.c_str(), kv.second, (int)numPages);
            }
        }
    }
    opts.watermarkTextUrls = wmTextUrls;

    for (ASInt32 p = 0; p < numPages; ++p) {
        PDPage page = PDDocAcquirePage(pddoc, p);
        if (!page) continue;

        ASFixedRect cropBox;
        PDPageGetCropBox(page, &cropBox);

        // 1b. v1.10.6: 删除被认定为水印的重复外部链接，并记下其网站，供隐形网址文字判定使用。
        std::vector<std::string> pageWmHosts;
        if (!wmLinkUris.empty()) {
            for (ASInt32 a = PDPageGetNumAnnots(page) - 1; a >= 0; --a) {
                PDAnnot annot = PDPageGetAnnot(page, a);
                bool invisible = false;
                std::string uri = getLinkUri(annot, &invisible);
                if (uri.empty() || !invisible || wmLinkUris.count(uri) == 0) continue;
                std::string host = UriHostForText(uri);
                if (!host.empty() &&
                    std::find(pageWmHosts.begin(), pageWmHosts.end(), host) == pageWmHosts.end()) {
                    pageWmHosts.push_back(host);
                }
                PDPageRemoveAnnot(page, a);
                totalRes.removedLinks++;
                totalRes.totalRemoved++;
            }
        }

        // 1. Remove Link Annotations
        if (opts.removeLinks) {
            ASInt32 numAnnots = PDPageGetNumAnnots(page);
            for (ASInt32 a = numAnnots - 1; a >= 0; --a) {
                PDAnnot annot = PDPageGetAnnot(page, a);
                if (PDAnnotIsValid(annot)) {
                    ASAtom subtype = PDAnnotGetSubtype(annot);
                    if (subtype == ASAtomFromString("Link")) {
                        PDPageRemoveAnnot(page, a);
                        totalRes.removedLinks++;
                        totalRes.totalRemoved++;
                    }
                }
            }
        }

        // 2. Direct CosArray stream removal (bypasses PDPageSetPDEContent to prevent Error 16)
        CleanResult cosRes;
        if (CleanCosWatermarkStreams(page, opts, cosRes, &pageWmHosts)) {
            totalRes.add(cosRes);
            PDPageRelease(page);
            continue;
        }

        // 3. Clean PDE Elements (for single-stream or mixed-stream pages)
        std::set<std::string> wmPatNames;
        if (opts.removeWatermarkPatterns || opts.removePatternFills) {
            wmPatNames = CollectPageWatermarkPatterns(page, opts);
        }

        // v1.10.5: 每页单独隔离异常。Acrobat 无法解析本页（错误 16 等）时不再中断整个清理，
        // 改用备用方式直接删除水印块调用；备用方式也找不到时本页原样保留，并计入“未处理页”。
        CleanResult pdeRes;
        if (tryCleanPagePDE(page, opts, cropBox, wmPatNames, pdeRes)) {
            if (pdeRes.totalRemoved > 0) totalRes.add(pdeRes);
        } else {
            CleanResult fbRes;
            if (CleanCosWatermarkDoCalls(page, p, opts, fbRes)) {
                fbRes.fallbackPages = 1;
                totalRes.add(fbRes);
            } else {
                totalRes.skippedPages++;
                WmDiagLog("cleanDocument: page %d skipped (cannot parse, no removable watermark call found)", (int)p + 1);
            }
        }

        PDPageRelease(page);
    }

    // Mark the document as needing to be saved so Acrobat prompts on close
    // instead of silently auto-saving our modifications over the original.
    if (totalRes.totalRemoved > 0) {
        PDDocSetFlags(pddoc, PDDocNeedsSave);
    }

    return totalRes;
}

// Position/size guard shared by all fingerprint matchers. When the user
// manually picked a watermark, we require the candidate element to sit at a
// similar normalized position and occupy a similar relative size, so that
// full-page scanned backgrounds (which share pixel dimensions with a
// watermark image but cover the whole page) are never removed.
//
// `bbox` must already be in page space (callers transform Form-local bboxes
// to page space via PageSpaceBBox() before invoking this).
bool WatermarkService::fingerprintPositionMatches(const TargetFingerprint &fp, const ASFixedRect &bbox, const ASFixedRect &cropBox) {
    float pageW = ASFixedToFloat(cropBox.right - cropBox.left);
    float pageH = ASFixedToFloat(cropBox.top - cropBox.bottom);
    if (pageW <= 0.0f || pageH <= 0.0f) return true;

    float cx = ASFixedToFloat((bbox.left + bbox.right) / 2);
    float cy = ASFixedToFloat((bbox.bottom + bbox.top) / 2);
    float bw = ASFixedToFloat(bbox.right - bbox.left);
    float bh = ASFixedToFloat(bbox.top - bbox.bottom);

    float relX = cx / pageW;
    float relY = cy / pageH;
    float relW = bw / pageW;
    float relH = bh / pageH;

    // Center position must be within 12% of the page (in either axis) of the
    // picked element's normalized center.
    const float kPosTol = 0.12f;
    if (std::fabs(relX - fp.relX) > kPosTol) return false;
    if (std::fabs(relY - fp.relY) > kPosTol) return false;

    // Relative size must be within 25% (relative) of the picked element.
    const float kSizeTol = 0.25f;
    if (fp.relW > 0.0f && std::fabs(relW - fp.relW) > fp.relW * kSizeTol) return false;
    if (fp.relH > 0.0f && std::fabs(relH - fp.relH) > fp.relH * kSizeTol) return false;

    return true;
}

CleanResult WatermarkService::cleanPageContent(PDPage page, PDEContent content, const CleanOptions &opts, const ASFixedRect &cropBox) {
    CleanResult res;
    ASInt32 numElems = PDEContentGetNumElems(content);
    // When the user point-picked a PDF-standard watermark container, delete
    // ONLY such containers and skip every other element - the safest possible
    // "remove the same watermark everywhere" semantics.
    bool watermarkOnly = opts.targetFingerprint.active && opts.targetFingerprint.isWatermarkMarked;

    for (ASInt32 i = numElems - 1; i >= 0; --i) {
        PDEElement elem = PDEContentGetElem(content, i);
        if (!elem) continue;

        ASInt32 type = PDEObjectGetType((PDEObject)elem);

        if (watermarkOnly) {
            // In watermark-only mode, only marked containers are removed.
            if (type == kPDEContainer && WatermarkService::isWatermarkMarkedContainer(elem)) {
                PDEContentRemoveElem(content, i);
                res.totalRemoved++;
                res.removedTargetFingers++;
            }
            continue;
        }

        if (type == kPDEText) {
            std::string matchType, kw;
            std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchType, kw);
            if (!runs.empty()) {
                // R01: Safely isolate and remove only the matched text runs.
                for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
                    PDETextRemove((PDEText)elem, kPDETextRun, *it, 1);
                }
                // If the entire text element is now empty, remove it completely.
                if (PDETextGetNumRuns((PDEText)elem) == 0) {
                    PDEContentRemoveElem(content, i);
                }
                res.totalRemoved++;
                if (matchType == "Target") res.removedTargetFingers++;
                else if (matchType == "Transparent") res.removedTransparentText++;
                else if (matchType == "Keyword") res.removedKeywordText++;
            }
        } else if (type == kPDEPath) {
            std::string matchType;
            if (WatermarkService::isWatermarkPath((PDEPath)elem, opts, cropBox, matchType)) {
                PDEContentRemoveElem(content, i);
                res.totalRemoved++;
                if (matchType == "Target") res.removedTargetFingers++;
                else if (matchType == "Pattern") res.removedPatternPaths++;
                else if (matchType == "BottomStrip") res.removedBottomStrips++;
            }
        } else if (type == kPDEImage) {
            std::string matchType;
            if (WatermarkService::isWatermarkImage((PDEImage)elem, opts, cropBox, matchType)) {
                PDEContentRemoveElem(content, i);
                res.totalRemoved++;
                if (matchType == "Target") res.removedTargetFingers++;
                else if (matchType == "BottomStrip") res.removedBottomStrips++;
                else res.removedImages++;
            }
        } else if (type == kPDEForm || type == kPDEContainer || type == kPDEGroup) {
            // A marked-content container tagged as a PDF standard watermark
            // (e.g. /Artifact /Subtype /Watermark) is removed as a whole.
            if (type == kPDEContainer && WatermarkService::isWatermarkMarkedContainer(elem)) {
                PDEContentRemoveElem(content, i);
                res.totalRemoved++;
                res.removedStdWatermarks++; // v1.10.5: 不再记为“手动点选同款”
                continue;
            }
            CleanResult formRes = cleanContainer((PDEElement)elem, opts, cropBox);
            res.add(formRes);
            // If the container's content was emptied by cleaning, remove the
            // now useless container element entirely from the page.
            PDEContent inner = (type == kPDEForm)
                ? PDEFormGetContent((PDEForm)elem)
                : (type == kPDEGroup)
                    ? PDEGroupGetContent((PDEGroup)elem)
                    : PDEContainerGetContent((PDEContainer)elem);
            if (inner && PDEContentGetNumElems(inner) == 0) {
                PDEContentRemoveElem(content, i);
            }
        }
    }

    return res;
}

CleanResult WatermarkService::cleanContainer(PDEElement container, const CleanOptions &opts, const ASFixedRect &cropBox) {
    CleanResult res;
    ASInt32 ctype = PDEObjectGetType((PDEObject)container);
    PDEContent inner = NULL;
    if (ctype == kPDEForm) {
        inner = PDEFormGetContent((PDEForm)container);
    } else if (ctype == kPDEGroup) {
        inner = PDEGroupGetContent((PDEGroup)container);
    } else if (ctype == kPDEContainer) {
        inner = PDEContainerGetContent((PDEContainer)container);
    }
    if (!inner) return res;

    ASInt32 numElems = PDEContentGetNumElems(inner);
    for (ASInt32 i = numElems - 1; i >= 0; --i) {
        PDEElement elem = PDEContentGetElem(inner, i);
        if (!elem) continue;

        ASInt32 type = PDEObjectGetType((PDEObject)elem);
        if (type == kPDEText) {
            std::string matchType, kw;
            std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchType, kw);
            if (!runs.empty()) {
                for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
                    PDETextRemove((PDEText)elem, kPDETextRun, *it, 1);
                }
                if (PDETextGetNumRuns((PDEText)elem) == 0) {
                    PDEContentRemoveElem(inner, i);
                }
                res.totalRemoved++;
                if (matchType == "Target") res.removedTargetFingers++;
                else if (matchType == "Transparent") res.removedTransparentText++;
                else if (matchType == "Keyword") res.removedKeywordText++;
            }
        } else if (type == kPDEPath) {
            std::string matchType;
            if (WatermarkService::isWatermarkPath((PDEPath)elem, opts, cropBox, matchType)) {
                PDEContentRemoveElem(inner, i);
                res.totalRemoved++;
                if (matchType == "Target") res.removedTargetFingers++;
                else if (matchType == "Pattern") res.removedPatternPaths++;
                else if (matchType == "BottomStrip") res.removedBottomStrips++;
            }
        } else if (type == kPDEImage) {
            std::string matchType;
            if (WatermarkService::isWatermarkImage((PDEImage)elem, opts, cropBox, matchType)) {
                PDEContentRemoveElem(inner, i);
                res.totalRemoved++;
                if (matchType == "Target") res.removedTargetFingers++;
                else if (matchType == "BottomStrip") res.removedBottomStrips++;
                else res.removedImages++;
            }
        } else if (type == kPDEForm || type == kPDEContainer || type == kPDEGroup) {
            CleanResult nested = cleanContainer(elem, opts, cropBox);
            res.add(nested);
            PDEContent nestedInner = (type == kPDEForm)
                ? PDEFormGetContent((PDEForm)elem)
                : (type == kPDEGroup)
                    ? PDEGroupGetContent((PDEGroup)elem)
                    : PDEContainerGetContent((PDEContainer)elem);
            if (nestedInner && PDEContentGetNumElems(nestedInner) == 0) {
                PDEContentRemoveElem(inner, i);
            }
        }
    }

    if (res.totalRemoved > 0) {
        if (ctype == kPDEForm) {
            PDEFormSetContent((PDEForm)container, inner);
        } else if (ctype == kPDEGroup) {
            PDEGroupSetContent((PDEGroup)container, inner);
        } else {
            PDEContainerSetContent((PDEContainer)container, inner);
        }
    }
    return res;
}

std::vector<ASInt32> WatermarkService::getWatermarkTextRuns(PDEText text, const CleanOptions &opts, const ASFixedRect &cropBox, std::string &outMatchedType, std::string &outMatchedKeyword) {
    std::vector<ASInt32> matchedRuns;
    ASInt32 numRuns = PDETextGetNumRuns(text);
    if (numRuns <= 0) return matchedRuns;
    
    ASFixedRect bbox;
    PDEElementGetBBox((PDEElement)text, &bbox);
    float bBottom = ASFixedToFloat(bbox.bottom);
    float pageBottom = ASFixedToFloat(cropBox.bottom);

    // NOTE: a geometry-only "large overlay" rule was tried but removed: a big
    // text bbox can be the whole page's body text merged into one PDE text
    // element, so deleting it would destroy content. Overlay watermarks are
    // handled precisely via the manual point-and-click path instead (human
    // confirms what is deleted), keeping one-click clean conservative.

    // Check fingerprint (T3: 空指纹跳过比对，防止误匹配)
    if (opts.targetFingerprint.active && opts.targetFingerprint.type == kPDEText &&
        !opts.targetFingerprint.textContent.empty()) {
        for (ASInt32 r = 0; r < numRuns; ++r) {
            ASInt32 len = PDETextGetText(text, kPDETextRun, r, NULL);
            if (len > 0) {
                std::vector<ASUns8> buf(len + 1, 0);
                PDETextGetText(text, kPDETextRun, r, buf.data());
                std::string s((char*)buf.data(), len);
                if (FingerprintExactMatch(s, opts.targetFingerprint.textContent)) {
                    outMatchedType = "Target";
                    matchedRuns.push_back(r);
                }
            }
        }
        if (!matchedRuns.empty()) return matchedRuns;
    }
    
    // Check built-in rules
    for (ASInt32 r = 0; r < numRuns; ++r) {
        if (opts.removeTransparentText) {
            PDEGraphicState gState;
            memset(&gState, 0, sizeof(gState));
            PDETextGetGState(text, kPDETextRun, r, &gState, sizeof(gState));

            if (gState.extGState != NULL) {
                ASFixed opFill = PDEExtGStateGetOpacityFill(gState.extGState);
                if (opFill == fixedZero || ASFixedToFloat(opFill) < 0.01f) {
                    outMatchedType = "Transparent";
                    outMatchedKeyword = "Opacity=0";
                    matchedRuns.push_back(r);
                    continue;
                }
            }
        }

        PDETextState tState;
        memset(&tState, 0, sizeof(tState));
        PDETextGetTextState(text, kPDETextRun, r, &tState, sizeof(tState));

        if (opts.removeTransparentText && tState.renderMode == 3) {
            outMatchedType = "Transparent";
            outMatchedKeyword = "RenderMode=3";
            matchedRuns.push_back(r);
                    continue;
        }

        if (opts.removeKeywordText) {
            ASInt32 len = PDETextGetText(text, kPDETextRun, r, NULL);
            if (len > 0) {
                std::vector<ASUns8> buf(len + 1, 0);
                PDETextGetText(text, kPDETextRun, r, buf.data());
                std::string s((char*)buf.data(), len);

                // Compute effective rendered font size using PDETextGetTextMatrix
                // (which includes fontSize, hScale, and textRise, unlike PDETextGetMatrix).
                ASFixedMatrix tmMat;
                memset(&tmMat, 0, sizeof(tmMat));
                PDETextGetTextMatrix(text, kPDETextRun, r, &tmMat);
                float tma = ASFixedToFloat(tmMat.a), tmb = ASFixedToFloat(tmMat.b);
                float tmc = ASFixedToFloat(tmMat.c), tmd = ASFixedToFloat(tmMat.d);
                float tmScaleX = std::sqrt(tma * tma + tmb * tmb);
                float tmScaleY = std::sqrt(tmc * tmc + tmd * tmd);
                float fontSize = (tmScaleX > tmScaleY) ? tmScaleX : tmScaleY;

                // Fallback: combine tState.fontSize with PDETextGetMatrix in case
                // PDETextGetTextMatrix returned unscaled coordinates.
                ASFixedMatrix rawMat;
                memset(&rawMat, 0, sizeof(rawMat));
                PDETextGetMatrix(text, kPDETextRun, r, &rawMat);
                float ma = ASFixedToFloat(rawMat.a), mb = ASFixedToFloat(rawMat.b);
                float mc = ASFixedToFloat(rawMat.c), md = ASFixedToFloat(rawMat.d);
                float rawScale = (std::sqrt(ma * ma + mb * mb) > std::sqrt(mc * mc + md * md))
                                 ? std::sqrt(ma * ma + mb * mb) : std::sqrt(mc * mc + md * md);
                float baseSize = ASFixedToFloat(tState.fontSize);
                if (baseSize <= 0.0f) baseSize = 1.0f;
                float combinedSize = baseSize * rawScale;
                if (combinedSize > fontSize) fontSize = combinedSize;

                // T4 / v1.10.2: 渲染模式 3（扫描件 OCR 文字层的惯用隐藏方式）在“清除透明/隐形文字”
                // 开关关闭时一律保护，跳过全部关键词与底部页脚判定。
                // 透明度 < 0.05 的文字（如隐形网址链接水印）不再整体保护，按普通文字处理：
                // 只有开关开启时才享有“免字号检查”，关闭时必须满足 >= 15.5pt 的字号守卫。
                bool isRenderMode3 = (tState.renderMode == 3);
                bool isLowOpacityRun = false;
                if (!isRenderMode3) {
                    PDEGraphicState gState;
                    memset(&gState, 0, sizeof(gState));
                    PDETextGetGState(text, kPDETextRun, r, &gState, sizeof(gState));
                    if (gState.extGState != NULL) {
                        float opFill = ASFixedToFloat(PDEExtGStateGetOpacityFill(gState.extGState));
                        if (opFill < 0.05f) isLowOpacityRun = true;
                    }
                }
                if (isRenderMode3 && !opts.removeTransparentText) {
                    continue;
                }
                bool isInvisibleRun = opts.removeTransparentText && (isRenderMode3 || isLowOpacityRun);

                // A run whose bytes are all ASCII holds real characters.
                // CID/subset-font glyph codes contain high bytes; URL keyword
                // matching on those would match random glyph patterns and
                // delete real content, so URL matching is ASCII-only.
                bool asciiOnly = true;
                for (unsigned char c : s) {
                    if (c >= 0x80) { asciiOnly = false; break; }
                }

                // URL / scanner-brand keywords. Visible ASCII keywords (URLs) only
                // match at watermark sizes (>= 15.5pt) so small body-text URLs
                // are never removed; invisible/transparent URL runs bypass the size
                // floor only when the user enabled removeTransparentText.
                // v1.10.3: 字号守卫对中文推广词同样生效；可见网址还须“只有网址”（见 IsPureUrlText）。
                std::vector<std::string> allKeywords(opts.watermarkKeywords);
                allKeywords.insert(allKeywords.end(), opts.customKeywords.begin(), opts.customKeywords.end());
                auto keywordAllowed = [&](const std::string &kw) -> bool {
                    bool kwAscii = IsAsciiString(kw);
                    if (kwAscii && !asciiOnly) return false;
                    if (!isInvisibleRun && fontSize < 15.5f) return false;
                    if (!KeywordInRun(s, kw)) return false;
                    if (kwAscii && !isInvisibleRun && !IsPureUrlText(s, allKeywords)) return false;
                    return true;
                };

                bool runMatched = false;
                for (const auto &kw : opts.watermarkKeywords) {
                    if (keywordAllowed(kw)) {
                        outMatchedType = "Keyword";
                        outMatchedKeyword = kw;
                        matchedRuns.push_back(r);
                        runMatched = true;
                        break;
                    }
                }

                if (!runMatched) {
                    for (const auto &kw : opts.customKeywords) {
                        if (keywordAllowed(kw)) {
                            outMatchedType = "Keyword";
                            outMatchedKeyword = kw;
                            matchedRuns.push_back(r);
                            runMatched = true;
                            break;
                        }
                    }
                }

                // v1.10.8 改进1: 含完整网址 + 水印样式（浅灰/白/半透明）+ 字号达标 → 判为网址水印。
                // 不受 asciiOnly / “纯网址”闸限制，可清除混在中文里的盗版站链接
                // （如 "库七七 www.kqqw.com 标准下载"、斜向白字 www.bzfxw.com）。黑色正文因非浅色被排除，
                // 正文里偶尔出现的网址也因字号守卫（<15.5pt）而保留，符合“宁漏删不误删”。
                if (!runMatched && opts.removeKeywordText && ContainsWebAddress(s)) {
                    bool sizeOK = isInvisibleRun || (fontSize >= 15.5f);
                    bool styled = isInvisibleRun;
                    if (!styled) {
                        PDEGraphicState gsRun;
                        memset(&gsRun, 0, sizeof(gsRun));
                        PDETextGetGState(text, kPDETextRun, r, &gsRun, sizeof(gsRun));
                        styled = IsLightFillColor(gsRun);
                    }
                    if (sizeOK && styled) {
                        outMatchedType = "Keyword";
                        outMatchedKeyword = "URL水印";
                        matchedRuns.push_back(r);
                        runMatched = true;
                    }
                }

                // 方案B(v1.10.11): run 含“跨页重复出现的文字网址”→ 判为网址水印，
                // 不受字号/颜色守卫限制（覆盖小字号、深色、单流页的链接水印，如 46pt 黑色 bzfxw）。
                // 仅 ASCII run 参与（网址为 ASCII；CJK 字形码不参与，避免误匹配）。
                if (!runMatched && opts.removeKeywordText && asciiOnly &&
                    !opts.watermarkTextUrls.empty()) {
                    for (const auto &u : opts.watermarkTextUrls) {
                        if (u.empty() || s.find(u) == std::string::npos) continue;
                        // 同样要求“裸网址”：run 文本去掉网址后不含成词英文，排除含网址的正文标题/句子。
                        if (!IsBareUrlContext(s, u)) continue;
                        outMatchedType = "Keyword";
                        outMatchedKeyword = "URL水印(跨页)";
                        matchedRuns.push_back(r);
                        runMatched = true;
                        break;
                    }
                }

                // CamScanner-style footer line at the page bottom. Gated by
                // removeBottomStrip but only fires on the brand keyword, so it
                // cannot remove normal bottom text.
                if (!runMatched && opts.removeBottomStrip && bBottom < pageBottom + 60.0f) {
                    if (KeywordInRun(s, "全能王") ||
                        KeywordInRun(s, "扫描")) {
                        outMatchedType = "Keyword";
                        outMatchedKeyword = "CamScanner Footer";
                        matchedRuns.push_back(r);
                    }
                }
            }
        }
    }

    return matchedRuns;
}

bool WatermarkService::isWatermarkPath(PDEPath path, const CleanOptions &opts, const ASFixedRect &cropBox, std::string &outMatchedType) {
    PDEGraphicState gState;
    memset(&gState, 0, sizeof(gState));
    PDEElementGetGState((PDEElement)path, &gState, sizeof(gState));

    bool isPattern = false;
    if (gState.fillColorSpec.space != NULL) {
        ASAtom spName = PDEColorSpaceGetName(gState.fillColorSpec.space);
        if (spName == ASAtomFromString("Pattern")) {
            isPattern = true;
        }
    }

    ASFixedRect bbox;
    PDEElementGetBBox((PDEElement)path, &bbox);
    float bw = ASFixedToFloat(bbox.right - bbox.left);
    float bh = ASFixedToFloat(bbox.top - bbox.bottom);

    // Fingerprint check
    if (opts.targetFingerprint.active && opts.targetFingerprint.type == kPDEPath) {
        ASFixedRect pageBBox = bbox;
        PageSpaceBBox(opts.targetFingerprint, bbox, pageBBox);
        float pbw = ASFixedToFloat(pageBBox.right - pageBBox.left);
        float pbh = ASFixedToFloat(pageBBox.top - pageBBox.bottom);
        if (float_eq(pbw, opts.targetFingerprint.bboxWidth) && 
            float_eq(pbh, opts.targetFingerprint.bboxHeight) &&
            isPattern == opts.targetFingerprint.isPattern &&
            fingerprintPositionMatches(opts.targetFingerprint, pageBBox, cropBox)) {
            outMatchedType = "Target";
            return true;
        }
    }

    // Built-in checks
    if (isPattern && opts.removeWatermarkPatterns && gState.fillColorSpec.value.colorObj != NULL) {
        CosObj patCos = CosNewNull();
        DURING
            PDEPatternGetCosObj((PDEPattern)gState.fillColorSpec.value.colorObj, &patCos);
        HANDLER
            patCos = CosNewNull();
        END_HANDLER
        std::string matchedPatKw;
        if (IsWatermarkTilingPattern(patCos, opts, matchedPatKw)) {
            outMatchedType = "Pattern";
            return true;
        }
    }

    if (opts.removePatternFills && isPattern) {
        outMatchedType = "Pattern";
        return true;
    }

    float pw = ASFixedToFloat(cropBox.right - cropBox.left);
    float ph = ASFixedToFloat(cropBox.top - cropBox.bottom);
    float bBottom = ASFixedToFloat(bbox.bottom);
    float pageBottom = ASFixedToFloat(cropBox.bottom);

    if (opts.removeBottomStrip && pw > 50.0f && ph > 50.0f) {
        // 底部通栏广告条：贴近页面底部（PDF 坐标 y 小）、高度很小、宽度占页宽过半。
        if (bBottom < pageBottom + 65.0f && bh < 65.0f && bw > pw * 0.60f) {
            outMatchedType = "BottomStrip";
            return true;
        }
    }

    if (opts.removePatternFills && gState.extGState != NULL && pw > 50.0f && ph > 50.0f) {
        float op = ASFixedToFloat(PDEExtGStateGetOpacityFill(gState.extGState));
        if (op > 0.001f && op < 0.35f && bw > pw * 0.40f && bh > ph * 0.25f) {
            outMatchedType = "Pattern";
            return true;
        }
    }

    return false;
}

// Returns true if the given element is a marked-content Container tagged as a
// PDF standard watermark: MCTag == /Artifact (or /Watermark) with a property
// dict whose /Subtype is /Watermark. This is the most reliable watermark
// signal (used by CamScanner and other scanners) and does not depend on
// geometry heuristics.
bool WatermarkService::isWatermarkMarkedContainer(PDEElement elem) {
    if (PDEObjectGetType((PDEObject)elem) != kPDEContainer) return false;
    PDEContainer c = (PDEContainer)elem;

    ASAtom tag = PDEContainerGetMCTag(c);
    ASAtom artifact = ASAtomFromString("Artifact");
    ASAtom wmSubtype = ASAtomFromString("Watermark");

    // Container must be an /Artifact (or /Watermark) marked-content block.
    bool tagOk = (tag == artifact) || (tag == wmSubtype);
    if (!tagOk) return false;

    // Check the marked-content property dict for /Subtype /Watermark.
    CosObj dict;
    ASBool isInline = false;
    if (!PDEContainerGetDict(c, &dict, &isInline)) return false;
    if (CosObjGetType(dict) != CosDict) return false;

    CosObj subtype = CosDictGet(dict, ASAtomFromString("Subtype"));
    if (CosObjGetType(subtype) != CosName) return false;
    ASAtom st = CosNameValue(subtype);
    return (st == wmSubtype);
}

bool WatermarkService::isWatermarkImage(PDEImage img, const CleanOptions &opts, const ASFixedRect &cropBox, std::string &outMatchedType) {
    ASFixedRect bbox;
    PDEElementGetBBox((PDEElement)img, &bbox);
    float bw = ASFixedToFloat(bbox.right - bbox.left);
    float bh = ASFixedToFloat(bbox.top - bbox.bottom);

    // Native pixel dimensions are a more stable "same image" fingerprint than
    // the on-page display size, which can vary with scaling between pages.
    ASInt32 pixW = 0, pixH = 0;
    {
        PDEImageAttrs attrs;
        memset(&attrs, 0, sizeof(attrs));
        PDEImageGetAttrs(img, &attrs, sizeof(attrs));
        pixW = attrs.width;
        pixH = attrs.height;
    }

    // Fingerprint check
    if (opts.targetFingerprint.active && opts.targetFingerprint.type == kPDEImage) {
        // For a pick inside a Form, candidate bbox is in Form-local space;
        // transform to page space so size and position compare correctly.
        ASFixedRect pageBBox = bbox;
        PageSpaceBBox(opts.targetFingerprint, bbox, pageBBox);
        float pbw = ASFixedToFloat(pageBBox.right - pageBBox.left);
        float pbh = ASFixedToFloat(pageBBox.top - pageBBox.bottom);

        bool sizeMatch = (opts.targetFingerprint.pixelWidth > 0 && opts.targetFingerprint.pixelHeight > 0)
                             ? (pixW == opts.targetFingerprint.pixelWidth && pixH == opts.targetFingerprint.pixelHeight)
                             : (float_eq(pbw, opts.targetFingerprint.width) &&
                                float_eq(pbh, opts.targetFingerprint.height));
        if (sizeMatch && fingerprintPositionMatches(opts.targetFingerprint, pageBBox, cropBox)) {
            outMatchedType = "Target";
            return true;
        }
    }

    // Built in checks
    if (!opts.removeBottomStrip) return false;

    float bBottom = ASFixedToFloat(bbox.bottom);
    float pageBottom = ASFixedToFloat(cropBox.bottom);

    // Small image hugging the page bottom edge (PDF coords: bottom = low y).
    if (bBottom < pageBottom + 65.0f && bw < 70.0f && bh < 70.0f && bw > 10.0f && bh > 10.0f) {
        outMatchedType = "BottomStrip";
        return true;
    }

    return false;
}

void WatermarkService::inspectContainer(PDEElement container, const CleanOptions &opts, const ASFixedRect &cropBox, PageInspectResult &res) {
    ASInt32 ctype = PDEObjectGetType((PDEObject)container);
    PDEContent inner = NULL;
    if (ctype == kPDEForm) {
        inner = PDEFormGetContent((PDEForm)container);
    } else if (ctype == kPDEGroup) {
        inner = PDEGroupGetContent((PDEGroup)container);
    } else if (ctype == kPDEContainer) {
        inner = PDEContainerGetContent((PDEContainer)container);
    }
    if (!inner) return;

    ASInt32 numElems = PDEContentGetNumElems(inner);
    for (ASInt32 i = 0; i < numElems; ++i) {
        PDEElement elem = PDEContentGetElem(inner, i);
        if (!elem) continue;

        ASInt32 type = PDEObjectGetType((PDEObject)elem);
        if (type == kPDEText) {
            res.textElements++;
            std::string matchedType, kw;
            std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchedType, kw);
            if (!runs.empty()) {
                if (matchedType == "Transparent") {
                    res.transparentTextCount++;
                } else if (matchedType == "Keyword") {
                    res.keywordWatermarkCount++;
                    if (std::find(res.detectedKeywords.begin(), res.detectedKeywords.end(), kw) == res.detectedKeywords.end()) {
                        res.detectedKeywords.push_back(kw);
                    }
                }
            }
        } else if (type == kPDEPath) {
            res.pathElements++;
            std::string matchedType;
            if (WatermarkService::isWatermarkPath((PDEPath)elem, opts, cropBox, matchedType)) {
                res.patternFillCount++;
            }
        } else if (type == kPDEImage) {
            res.imageElements++;
        } else if (type == kPDEForm || type == kPDEContainer || type == kPDEGroup) {
            inspectContainer(elem, opts, cropBox, res);
        }
    }
}

PageInspectResult WatermarkService::inspectPage(PDDoc pddoc, ASInt32 pageIndex, const CleanOptions &opts) {
    PageInspectResult res;
    if (!pddoc) return res;

    PDPage page = PDDocAcquirePage(pddoc, pageIndex);
    if (!page) return res;

    ASFixedRect cropBox;
    PDPageGetCropBox(page, &cropBox);

    // Count only /Link subtype annotations, matching what one-click clean
    // would remove (PDPageGetNumAnnots includes every annot type).
    ASInt32 numAnnots = PDPageGetNumAnnots(page);
    for (ASInt32 a = 0; a < numAnnots; ++a) {
        PDAnnot annot = PDPageGetAnnot(page, a);
        if (PDAnnotIsValid(annot) && PDAnnotGetSubtype(annot) == ASAtomFromString("Link")) {
            res.linkAnnotations++;
        }
    }

    // Also inspect /Resources/Pattern for decoded Tiling Pattern watermarks
    if (opts.removeWatermarkPatterns || opts.removePatternFills) {
        std::set<std::string> wmPats = CollectPageWatermarkPatterns(page, opts, &res.detectedKeywords);
        (void)wmPats;
    }

    bool parseFailed = false;
    PDEContent content = SafeAcquirePDEContent(page, pageIndex, "inspectPage", parseFailed);
    res.parseFailed = parseFailed;
    if (content) {
        res.totalElements = PDEContentGetNumElems(content);
        for (ASInt32 i = 0; i < res.totalElements; ++i) {
            PDEElement elem = PDEContentGetElem(content, i);
            if (!elem) continue;

            ASInt32 type = PDEObjectGetType((PDEObject)elem);
            if (type == kPDEText) {
                res.textElements++;
                std::string matchedType, kw;
                std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchedType, kw);
                if (!runs.empty()) {
                    if (matchedType == "Transparent") {
                        res.transparentTextCount++;
                    } else if (matchedType == "Keyword") {
                        res.keywordWatermarkCount++;
                        if (std::find(res.detectedKeywords.begin(), res.detectedKeywords.end(), kw) == res.detectedKeywords.end()) {
                            res.detectedKeywords.push_back(kw);
                        }
                    }
                }
            } else if (type == kPDEPath) {
                res.pathElements++;
                std::string matchedType;
                if (WatermarkService::isWatermarkPath((PDEPath)elem, opts, cropBox, matchedType)) {
                    res.patternFillCount++;
                }
            } else if (type == kPDEImage) {
                res.imageElements++;
            } else if (type == kPDEForm || type == kPDEContainer || type == kPDEGroup) {
                inspectContainer(elem, opts, cropBox, res);
            }
        }
        PDPageReleasePDEContent(page, gExtensionID);
    }

    PDPageRelease(page);
    return res;
}




void WatermarkService::scanContainer(ASInt32 pageIndex, PDEElement container, const CleanOptions &opts, const ASFixedRect &cropBox, std::vector<WatermarkCandidate>& outCandidates) {
    PDEContent inner = NULL;
    ASInt32 type = PDEObjectGetType((PDEObject)container);
    if (type == kPDEForm) {
        inner = PDEFormGetContent((PDEForm)container);
    } else if (type == kPDEGroup) {
        inner = PDEGroupGetContent((PDEGroup)container);
    } else if (type == kPDEContainer) {
        inner = PDEContainerGetContent((PDEContainer)container);
    }
    if (!inner) return;

    ASInt32 numElems = PDEContentGetNumElems(inner);
    for (ASInt32 i = 0; i < numElems; ++i) {
        PDEElement elem = PDEContentGetElem(inner, i);
        if (!elem) continue;
        
        ASInt32 elemType = PDEObjectGetType((PDEObject)elem);
        std::string matchType, kw;
        
        bool matched = false;
        if (elemType == kPDEText) {
            std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchType, kw);
            matched = !runs.empty();
        } else if (elemType == kPDEPath) {
            matched = WatermarkService::isWatermarkPath((PDEPath)elem, opts, cropBox, matchType);
        } else if (elemType == kPDEImage) {
            matched = WatermarkService::isWatermarkImage((PDEImage)elem, opts, cropBox, matchType);
        }

        if (matched) {
            ASFixedRect localBBox;
            PDEElementGetBBox(elem, &localBBox);
            ASFixedRect pageBBox = localBBox;
            if (container) {
                // When matched inside a Form or Container, the container's
                // own page-space bbox is the true on-page display rectangle.
                PDEElementGetBBox(container, &pageBBox);
            }
            WatermarkCandidate cand;
            cand.pageIndex = pageIndex;
            cand.bbox = pageBBox;
            cand.localBBox = localBBox;
            cand.selected = true;
            cand.matchType = matchType;
            cand.matchKeyword = kw;
            cand.elemType = elemType;
            outCandidates.push_back(cand);
        }

        if (elemType == kPDEContainer || elemType == kPDEForm || elemType == kPDEGroup) {
            scanContainer(pageIndex, elem, opts, cropBox, outCandidates);
        }
    }
}

std::vector<WatermarkCandidate> WatermarkService::scanDocument(PDDoc pddoc, const CleanOptions &opts, int *outSkippedPages) {
    std::vector<WatermarkCandidate> candidates;
    if (outSkippedPages) *outSkippedPages = 0;
    if (!pddoc) return candidates;

    ASInt32 numPages = PDDocGetNumPages(pddoc);
    for (ASInt32 p = 0; p < numPages; ++p) {
        PDPage page = PDDocAcquirePage(pddoc, p);
        if (!page) continue;

        ASFixedRect cropBox;
        PDPageGetCropBox(page, &cropBox);

        bool parseFailed = false;
        PDEContent content = SafeAcquirePDEContent(page, p, "scanDocument", parseFailed);
        if (parseFailed && outSkippedPages) (*outSkippedPages)++;
        if (content) {
            // v1.10.9: 逐页隔离扫描异常。某页内容虽能 acquire，但深入解析（如进入写法
            // 不规范的 Form）时仍可能抛错误16；此前未隔离会导致整个点选流程被静默中断
            // （表现为“点了没反应”）。这里拦下单页异常、计入“跳过页”，不影响其余页面扫描。
            volatile ASInt32 vpForLog = p;
            DURING
            ASInt32 numElems = PDEContentGetNumElems(content);
            for (ASInt32 i = 0; i < numElems; ++i) {
                PDEElement elem = PDEContentGetElem(content, i);
                if (!elem) continue;
                
                ASInt32 elemType = PDEObjectGetType((PDEObject)elem);
                std::string matchType, kw;
                
                bool watermarkOnly = opts.targetFingerprint.active && opts.targetFingerprint.isWatermarkMarked;
                if (watermarkOnly) {
                    if (elemType == kPDEContainer && WatermarkService::isWatermarkMarkedContainer(elem)) {
                        ASFixedRect bbox;
                        PDEElementGetBBox(elem, &bbox);
                        WatermarkCandidate cand;
                        cand.pageIndex = p;
                        cand.bbox = bbox;
                        cand.selected = true;
                        cand.matchType = "Target";
                        cand.elemType = kPDEContainer;
                        candidates.push_back(cand);
                    }
                    continue;
                }

                bool matched = false;
                if (elemType == kPDEText) {
                    std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchType, kw);
                    // v1.10.4: 顶层文字按“段(run)”逐个出候选：高亮框是该段自身外框，
                    // 删除时用文字对象外框 elemBBox 定位、仍只删匹配的段。避免多段分散的文字对象整页被框。
                    if (!runs.empty()) {
                        ASFixedRect elemBox;
                        PDEElementGetBBox(elem, &elemBox);
                        for (ASInt32 r : runs) {
                            ASFixedRect rb;
                            memset(&rb, 0, sizeof(rb));
                            PDETextGetBBox((PDEText)elem, kPDETextRun, r, &rb);
                            if (rb.right <= rb.left || rb.top <= rb.bottom) rb = elemBox;
                            WatermarkCandidate cand;
                            cand.pageIndex = p;
                            cand.bbox = rb;
                            cand.elemBBox = elemBox;
                            cand.selected = true;
                            cand.matchType = matchType;
                            cand.matchKeyword = kw;
                            cand.elemType = elemType;
                            candidates.push_back(cand);
                        }
                    }
                } else if (elemType == kPDEPath) {
                    matched = WatermarkService::isWatermarkPath((PDEPath)elem, opts, cropBox, matchType);
                } else if (elemType == kPDEImage) {
                    matched = WatermarkService::isWatermarkImage((PDEImage)elem, opts, cropBox, matchType);
                }

                if (matched) {
                    ASFixedRect bbox;
                    PDEElementGetBBox(elem, &bbox);
                    WatermarkCandidate cand;
                    cand.pageIndex = p;
                    cand.bbox = bbox;
                    cand.selected = true;
                    cand.matchType = matchType;
                    cand.matchKeyword = kw;
                    cand.elemType = elemType;
                    candidates.push_back(cand);
                }

                if (elemType == kPDEContainer || elemType == kPDEForm || elemType == kPDEGroup) {
                    scanContainer(p, elem, opts, cropBox, candidates);
                }
            }
            HANDLER
                if (outSkippedPages) (*outSkippedPages)++;
                WmDiagLog("scanDocument: page %d element scan raised err=%d, skipped",
                          (int)vpForLog + 1, (int)ERRORCODE);
            END_HANDLER
            PDPageReleasePDEContent(page, gExtensionID);
        }
        PDPageRelease(page);
    }
    return candidates;
}

CleanResult WatermarkService::executeContainerPlan(ASInt32 pageIndex, PDEElement container, const std::vector<WatermarkCandidate>& plan, const CleanOptions &opts, const ASFixedRect &cropBox) {
    CleanResult res;
    PDEContent inner = NULL;
    ASInt32 type = PDEObjectGetType((PDEObject)container);
    if (type == kPDEForm) {
        inner = PDEFormGetContent((PDEForm)container);
    } else if (type == kPDEGroup) {
        inner = PDEGroupGetContent((PDEGroup)container);
    } else if (type == kPDEContainer) {
        inner = PDEContainerGetContent((PDEContainer)container);
    }
    if (!inner) return res;

    ASInt32 numElems = PDEContentGetNumElems(inner);
    for (ASInt32 i = numElems - 1; i >= 0; --i) {
        PDEElement elem = PDEContentGetElem(inner, i);
        if (!elem) continue;
        
        ASInt32 elemType = PDEObjectGetType((PDEObject)elem);
        
        if (elemType == kPDEContainer || elemType == kPDEForm || elemType == kPDEGroup) {
            CleanResult childRes = executeContainerPlan(pageIndex, elem, plan, opts, cropBox);
            res.add(childRes);
        }

        ASFixedRect bbox;
        PDEElementGetBBox(elem, &bbox);
        
        for (const auto& cand : plan) {
            if (cand.selected && cand.pageIndex == pageIndex && cand.elemType == elemType) {
                // T1-2: 容器内元素只按元素自身的 localBBox 比对，绝不用 cand.bbox（容器外框），
                // 避免误删容器内与容器等大的整页扫描底图；顶层候选的 localBBox 为全 0，自动跳过。
                bool hasLocalBBox = (cand.localBBox.right > cand.localBBox.left &&
                                     cand.localBBox.top > cand.localBBox.bottom);
                bool matchLocal = hasLocalBBox &&
                                  (std::fabs(ASFixedToFloat(cand.localBBox.left) - ASFixedToFloat(bbox.left)) < 1.0f &&
                                   std::fabs(ASFixedToFloat(cand.localBBox.bottom) - ASFixedToFloat(bbox.bottom)) < 1.0f &&
                                   std::fabs(ASFixedToFloat(cand.localBBox.right) - ASFixedToFloat(bbox.right)) < 1.0f &&
                                   std::fabs(ASFixedToFloat(cand.localBBox.top) - ASFixedToFloat(bbox.top)) < 1.0f);
                if (matchLocal) {
                    std::string matchType, kw;
                    // T1-1: 容器内只允许删除叶子元素（文字/路径/图片），禁止整块删除嵌套 Form/Group/Container。
                    if (elemType == kPDEText) {
                        std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchType, kw);
                        if (!runs.empty()) {
                            for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
                                PDETextRemove((PDEText)elem, kPDETextRun, *it, 1);
                            }
                            if (PDETextGetNumRuns((PDEText)elem) == 0) {
                                PDEContentRemoveElem(inner, i);
                            }
                            res.totalRemoved += (int)runs.size(); // v1.10.4: 按实删段数计数
                        }
                    } else if (elemType == kPDEPath || elemType == kPDEImage) {
                        PDEContentRemoveElem(inner, i);
                        res.totalRemoved++;
                    } else {
                        WmDiagLog("executeContainerPlan: refused to delete non-leaf elemType=%d on page=%d", elemType, pageIndex);
                    }
                    break;
                }
            }
        }
    }
    
    if (res.totalRemoved > 0) {
        if (type == kPDEForm) PDEFormSetContent((PDEForm)container, inner);
        else if (type == kPDEGroup) PDEGroupSetContent((PDEGroup)container, inner);
        else PDEContainerSetContent((PDEContainer)container, inner);
    }
    return res;
}

CleanResult WatermarkService::executePlan(PDDoc pddoc, const std::vector<WatermarkCandidate>& plan, const CleanOptions &opts) {
    CleanResult res;
    if (!pddoc) return res;

    ASInt32 numPages = PDDocGetNumPages(pddoc);
    for (ASInt32 p = 0; p < numPages; ++p) {
        PDPage page = PDDocAcquirePage(pddoc, p);
        if (!page) continue;

        ASFixedRect cropBox;
        PDPageGetCropBox(page, &cropBox);

        // CosArray stream-level removal (bypasses PDPageSetPDEContent to prevent Error 16)
        CleanResult cosRes;
        if (CleanCosWatermarkStreams(page, opts, cosRes)) {
            res.add(cosRes);
            PDPageRelease(page);
            continue;
        }

        std::set<std::string> wmPatNames;
        if (opts.removeWatermarkPatterns || opts.removePatternFills ||
            (opts.targetFingerprint.active && opts.targetFingerprint.type == kPDEText)) {
            wmPatNames = CollectPageWatermarkPatterns(page, opts);
        }

        // v1.10.5: 本页解析失败时跳过本页、继续后面的页；本页的删除只有写回成功才计数。
        bool parseFailed = false;
        PDEContent content = SafeAcquirePDEContent(page, p, "executePlan", parseFailed);
        if (parseFailed) res.skippedPages++;
        if (content) {
            ASInt32 numElems = PDEContentGetNumElems(content);
            bool changed = false;
            CleanResult pageRes;

            for (ASInt32 i = numElems - 1; i >= 0; --i) {
                PDEElement elem = PDEContentGetElem(content, i);
                if (!elem) continue;

                ASInt32 elemType = PDEObjectGetType((PDEObject)elem);

                if (elemType == kPDEContainer || elemType == kPDEForm || elemType == kPDEGroup) {
                    CleanResult childRes = executeContainerPlan(p, elem, plan, opts, cropBox);
                    if (childRes.totalRemoved > 0) {
                        pageRes.add(childRes);
                        changed = true;
                    }
                }

                ASFixedRect bbox;
                PDEElementGetBBox(elem, &bbox);
                
                for (const auto& cand : plan) {
                    if (cand.selected && cand.pageIndex == p && cand.elemType == elemType) {
                        // v1.10.4: 文字候选的 bbox 是段外框，定位元素要用 elemBBox（未设置时沿用 bbox）
                        bool hasElemBox = (cand.elemBBox.right > cand.elemBBox.left &&
                                           cand.elemBBox.top > cand.elemBBox.bottom);
                        const ASFixedRect &mb = hasElemBox ? cand.elemBBox : cand.bbox;
                        if (std::fabs(ASFixedToFloat(mb.left) - ASFixedToFloat(bbox.left)) < 1.0f &&
                            std::fabs(ASFixedToFloat(mb.bottom) - ASFixedToFloat(bbox.bottom)) < 1.0f &&
                            std::fabs(ASFixedToFloat(mb.right) - ASFixedToFloat(bbox.right)) < 1.0f &&
                            std::fabs(ASFixedToFloat(mb.top) - ASFixedToFloat(bbox.top)) < 1.0f) {
                            
                            std::string matchType, kw;
                            // T1-1: 顶层执行计划只允许删除叶子元素（文字/路径/图片）或已确认的
                            // 标准水印标记块，绝不允许整块删除 Form/Group/普通 Container，防止整页丢失。
                            if (elemType == kPDEText) {
                                std::vector<ASInt32> runs = WatermarkService::getWatermarkTextRuns((PDEText)elem, opts, cropBox, matchType, kw);
                                if (!runs.empty()) {
                                    for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
                                        PDETextRemove((PDEText)elem, kPDETextRun, *it, 1);
                                    }
                                    if (PDETextGetNumRuns((PDEText)elem) == 0) {
                                        PDEContentRemoveElem(content, i);
                                    }
                                    pageRes.totalRemoved += (int)runs.size(); // v1.10.4: 按实删段数计数
                                    changed = true;
                                }
                            } else if (elemType == kPDEPath || elemType == kPDEImage) {
                                PDEContentRemoveElem(content, i);
                                pageRes.totalRemoved++;
                                changed = true;
                            } else if (elemType == kPDEContainer &&
                                       opts.targetFingerprint.active &&
                                       opts.targetFingerprint.isWatermarkMarked &&
                                       WatermarkService::isWatermarkMarkedContainer(elem)) {
                                PDEContentRemoveElem(content, i);
                                pageRes.totalRemoved++;
                                pageRes.removedTargetFingers++;
                                changed = true;
                            } else {
                                WmDiagLog("executePlan: refused to delete non-leaf elemType=%d on page=%d", elemType, p);
                            }
                            break;
                        }
                    }
                }
            }
            if (changed) {
                if (SafeSetPDEContent(page, p, "executePlan")) {
                    if (!wmPatNames.empty()) {
                        CleanupUnusedWatermarkPatterns(page, wmPatNames);
                    }
                    res.add(pageRes);
                } else {
                    res.skippedPages++;
                }
            }
            SafeReleasePDEContent(page);
        }
        PDPageRelease(page);
    }

    if (res.totalRemoved > 0) {
        PDDocSetFlags(pddoc, PDDocNeedsSave);
    }
    return res;
}

WhiteoutResult WatermarkService::applyWhiteoutPatch(PDDoc pddoc, const ASFixedRect& targetPageRect, ASInt32 refPageIndex, bool applyAllPages) {
    WhiteoutResult res;
    if (!pddoc) return res;

    ASInt32 numPages = PDDocGetNumPages(pddoc);
    if (numPages <= 0) return res;

    // 1. Create safety backup copy before modifying the document (T5: 备份失败即停止)
    res.backupPath = BackupDocumentToTemp(pddoc);
    if (res.backupPath.empty()) {
        res.backupFailed = true;
        return res;
    }

    // 2. Obtain reference page geometry for relative coordinate calculations
    ASFixedRect refCropBox;
    PDPage refPage = PDDocAcquirePage(pddoc, refPageIndex);
    if (!refPage) return res;
    PDPageGetCropBox(refPage, &refCropBox);
    PDPageRelease(refPage);

    float refW = ASFixedToFloat(refCropBox.right - refCropBox.left);
    float refH = ASFixedToFloat(refCropBox.top - refCropBox.bottom);
    if (refW <= 0.0f) refW = 1.0f;
    if (refH <= 0.0f) refH = 1.0f;

    // Normalized relative bounds (0.0 ~ 1.0)
    float relLeft   = (ASFixedToFloat(targetPageRect.left - refCropBox.left)) / refW;
    float relRight  = (ASFixedToFloat(targetPageRect.right - refCropBox.left)) / refW;
    float relBottom = (ASFixedToFloat(targetPageRect.bottom - refCropBox.bottom)) / refH;
    float relTop    = (ASFixedToFloat(targetPageRect.top - refCropBox.bottom)) / refH;

    ASInt32 startPage = applyAllPages ? 0 : refPageIndex;
    ASInt32 endPage   = applyAllPages ? numPages : (refPageIndex + 1);

    for (ASInt32 i = startPage; i < endPage; ++i) {
        PDPage page = PDDocAcquirePage(pddoc, i);
        if (!page) continue;

        ASFixedRect pageCropBox;
        PDPageGetCropBox(page, &pageCropBox);
        float pW = ASFixedToFloat(pageCropBox.right - pageCropBox.left);
        float pH = ASFixedToFloat(pageCropBox.top - pageCropBox.bottom);

        // Compute page-specific coordinates
        ASFixedRect patchRect;
        if (applyAllPages) {
            patchRect.left   = pageCropBox.left + FloatToASFixed(relLeft * pW);
            patchRect.right  = pageCropBox.left + FloatToASFixed(relRight * pW);
            patchRect.bottom = pageCropBox.bottom + FloatToASFixed(relBottom * pH);
            patchRect.top    = pageCropBox.bottom + FloatToASFixed(relTop * pH);
        } else {
            patchRect = targetPageRect;
        }

        // Ensure left < right, bottom < top
        if (patchRect.left > patchRect.right) std::swap(patchRect.left, patchRect.right);
        if (patchRect.bottom > patchRect.top) std::swap(patchRect.bottom, patchRect.top);

        // v1.10.9: 统一用 Cos 层在内容末尾追加“白色矩形”遮罩。
        // 此前用 PDE（PDPageSetPDEContent）在写法不规范的页上会“假成功”——不报错却没真正写入，
        // 导致遮罩看似应用实则没盖上。Cos 层直接追加内容流稳定可靠（与一键清除的备用删除同一思路），
        // 对正常页与不规范页一致生效；AppendWhiteRectCosStream 内部会通知 Acrobat 内容已变以便重绘。
        bool patched = AppendWhiteRectCosStream(page, patchRect);
        if (patched) {
            PDDocSetFlags(pddoc, PDDocNeedsSave);
            res.pagesPatched++;
        } else {
            res.skippedPages++;
        }
        PDPageRelease(page);
    }

    res.success = (res.pagesPatched > 0);
    return res;
}

} // namespace wipepdf
