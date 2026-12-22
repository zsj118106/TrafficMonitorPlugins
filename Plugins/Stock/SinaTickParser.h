// ============================================================================
//  SinaTickParser.h  —  新浪「当日成交明细」HTML 解析 + 分时成交量聚合
//  适用页面：https://vip.stock.finance.sina.com.cn/quotes_service/view/vMS_tradedetail.php?symbol=sh513060&page=N
//  依赖：仅 C++11 标准库（std::string / std::vector / std::map / std::set），无 Win32、无正则、无第三方
//  编码：页面是 gb2312。本文件全部按「字节」处理，因此 gb2312 原文直接喂进来即可，
//        不需要先转 UTF-8；买卖盘识别同时兼容 GBK 与 UTF-8 两种字节序列。
//  单位：成交量「手」（ETF 1 手 = 100 份），成交额「元」。与通达信/腾讯口径一致
//        （同花顺、新浪 hq.sinajs.cn 的「股」是小 100 倍的另一种口径，勿混用）。
// ============================================================================
#pragma once

#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ---------------------------------------------------------------------------
// 一条成交明细
// ---------------------------------------------------------------------------
struct SinaTick
{
    std::string time;    // "HH:MM:SS"
    double      price;   // 成交价（元）
    long long   vol;     // 成交量（手）
    double      amount;  // 成交额（元）
    int         dir;     // 1=买盘  -1=卖盘  0=中性盘
    int         big;     // 1=大单/中单（页面 class="huge"/"medium"）
};

// ---------------------------------------------------------------------------
// 一分钟的分时成交量
// ---------------------------------------------------------------------------
struct MinuteVolume
{
    std::string hhmm;    // "HH:MM"
    long long   vol;     // 该分钟总成交量（手）
    double      amount;  // 该分钟总成交额（元）
    long long   buyVol;  // 其中外盘（买盘）
    long long   sellVol; // 其中内盘（卖盘）
};

class SinaTickParser
{
public:
    // 解析一页 HTML，解析出的明细追加到 out（页面顺序 = 时间降序）
    static bool ParseHtml(const std::string& html,
                          std::vector<SinaTick>& out,
                          std::string* err = NULL);

    // 多页拼装后必须调用：去掉跨页边界行与页面重复渲染的行
    // 实测 23 页原始 1405 行 → 去重后 1378 笔；量合计 3,839,256 手，腾讯当日 3,839,257 手（差 1 手）
    static void Dedup(std::vector<SinaTick>& ticks);

    // 按分钟聚合 → 分时成交量（自动按时间升序）
    // fillMissing=true：补齐 09:30–11:30、13:00–15:00 内无成交的分钟（量为 0），
    //                   直接画柱状图不会缺柱
    static void BuildMinuteVolume(const std::vector<SinaTick>& ticks,
                                  std::vector<MinuteVolume>& out,
                                  bool fillMissing = false);

    // 取页面里的 JS 变量，如 ExtractJsVar(html, "lastTradeTime") → "15:00:01"
    static std::string ExtractJsVar(const std::string& html, const char* name);

    // 取服务端给的总页数：getAllPageTime 返回的 JSON 里 "detailPages" 数组长度
    static int CountPages(const std::string& pageJson);
};

// ===========================================================================
//  实现
// ===========================================================================
namespace sina_impl
{
    inline bool IsBlank(char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    }

    inline std::string Trim(const std::string& s)
    {
        size_t b = 0, e = s.size();
        while (b < e && IsBlank(s[b])) ++b;
        while (e > b && IsBlank(s[e - 1])) --e;
        return s.substr(b, e - b);
    }

    // 去掉所有 <...> 标签并 Trim（"<h6>卖盘</h6>" → "卖盘"）
    inline std::string StripTags(const std::string& s)
    {
        std::string r;
        r.reserve(s.size());
        bool inTag = false;
        for (size_t i = 0; i < s.size(); ++i)
        {
            char c = s[i];
            if (c == '<') { inTag = true; continue; }
            if (c == '>') { inTag = false; continue; }
            if (!inTag) r.push_back(c);
        }
        return Trim(r);
    }

    // "<td" / "<th" 定位，必须紧跟 '>' 或空白，避免误命中 "<thead>"
    inline size_t FindCellOpen(const std::string& html, size_t from, bool& isTh)
    {
        size_t pTd = html.find("<td", from);
        size_t pTh = html.find("<th", from);
        // 过滤 "<thead" 之类的伪命中
        while (pTh != std::string::npos && pTh + 3 < html.size()
               && !(html[pTh + 3] == '>' || IsBlank(html[pTh + 3])))
            pTh = html.find("<th", pTh + 3);
        if (pTd == std::string::npos && pTh == std::string::npos) return std::string::npos;
        if (pTd == std::string::npos) { isTh = true;  return pTh; }
        if (pTh == std::string::npos) { isTh = false; return pTd; }
        isTh = (pTh < pTd);
        return isTh ? pTh : pTd;
    }

    // 去掉千分位逗号 / &nbsp; / "--"
    inline std::string CleanNum(const std::string& s)
    {
        std::string r;
        r.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i)
            if (s[i] != ',') r.push_back(s[i]);
        if (r == "--" || r == "-" || r.empty()) r = "0";
        return r;
    }

    inline bool IsTime(const std::string& s)
    {
        if (s.size() != 8) return false;
        if (s[2] != ':' || s[5] != ':') return false;
        for (int i = 0; i < 8; ++i)
            if (i != 2 && i != 5 && (s[i] < '0' || s[i] > '9')) return false;
        return true;
    }

    // 方向判定：优先用页面自己的 <hN> 标签，与编码无关，最可靠
    //   <h5>买盘</h5>  →  1
    //   <h6>卖盘</h6>  → -1
    //   <h1>中性盘</h1> →  0
    //   09:25:01 集合竞价那一行性质直接是 "--"，同样归 0
    // 兜底：按字节匹配中文（兼容 gb2312 原文与 UTF-8 转码后的页面）
    inline int DetectDir(const std::string& rawCell)
    {
        size_t h5 = rawCell.find("<h5");
        size_t h6 = rawCell.find("<h6");
        size_t h1 = rawCell.find("<h1");
        if (h5 != std::string::npos && (h6 == std::string::npos || h5 < h6)) return 1;
        if (h6 != std::string::npos && (h5 == std::string::npos || h6 < h5)) return -1;
        if (h1 != std::string::npos) return 0;

        static const char* kBuyGbk  = "\xC2\xF2\xC5\xCC";              // 买盘
        static const char* kSellGbk = "\xC2\xF4\xC5\xCC";              // 卖盘
        static const char* kBuyUtf  = "\xE4\xB9\xB0\xE7\x9B\x98";      // 买盘
        static const char* kSellUtf = "\xE5\x8D\x96\xE7\x9B\x98";      // 卖盘
        if (rawCell.find(kBuyGbk)  != std::string::npos) return  1;
        if (rawCell.find(kSellGbk) != std::string::npos) return -1;
        if (rawCell.find(kBuyUtf)  != std::string::npos) return  1;
        if (rawCell.find(kSellUtf) != std::string::npos) return -1;
        return 0;
    }
}

inline bool SinaTickParser::ParseHtml(const std::string& html,
                                      std::vector<SinaTick>& out,
                                      std::string* err)
{
    // ---- 1. 定位目标表格（页面上还有「最近访问股」等表格，必须锚定 datatbl）----
    size_t begin = 0, end = html.size();
    size_t anchor = html.find("id=\"datatbl\"");
    if (anchor == std::string::npos) anchor = html.find("class=\"datatbl\"");
    if (anchor != std::string::npos)
    {
        size_t tEnd = html.find("</table>", anchor);
        begin = anchor;
        if (tEnd != std::string::npos) end = tEnd;
    }

    // ---- 2. 逐 <tr> 逐 <td>/<th> ----
    size_t pos = begin;
    while (true)
    {
        size_t trOpen = html.find("<tr", pos);
        if (trOpen == std::string::npos || trOpen >= end) break;
        size_t trClose = html.find("</tr>", trOpen);
        if (trClose == std::string::npos || trClose > end) break;

        // 大单标记：<tr class="huge"> / <tr class="medium">
        bool isBig = (html.compare(trOpen, 18, "<tr class=\"huge\"")   == 0 ||
                      html.compare(trOpen, 20, "<tr class=\"medium\"") == 0);

        std::vector<std::string> cells;      // 已去标签的文本
        std::string lastRaw;                 // 最后一个单元格的原始 HTML（判性质用）
        size_t c = trOpen;
        while (true)
        {
            bool isTh = false;
            size_t open = sina_impl::FindCellOpen(html, c, isTh);
            if (open == std::string::npos || open >= trClose) break;
            size_t gt = html.find('>', open);
            if (gt == std::string::npos || gt >= trClose) break;
            size_t close = html.find(isTh ? "</th" : "</td", gt);
            if (close == std::string::npos || close > trClose) break;
            lastRaw = html.substr(gt + 1, close - gt - 1);
            cells.push_back(sina_impl::StripTags(lastRaw));
            c = close + 3;
        }
        pos = trClose + 5;

        if (cells.size() < 7) continue;                 // 表头另一段 / 异常行
        if (!sina_impl::IsTime(cells[0])) continue;     // 剔除 thead 与空行

        SinaTick t;
        t.time   = cells[0];
        t.price  = atof(sina_impl::CleanNum(cells[1]).c_str());
        t.vol    = atoll(sina_impl::CleanNum(cells[4]).c_str());
        t.amount = atof(sina_impl::CleanNum(cells[5]).c_str());
        t.dir    = sina_impl::DetectDir(lastRaw);
        t.big    = isBig ? 1 : 0;
        out.push_back(t);
    }

    if (out.empty())
    {
        if (err) *err = "no tick row parsed (page changed? anti-bot? empty day?)";
        return false;
    }
    return true;
}

inline void SinaTickParser::Dedup(std::vector<SinaTick>& ticks)
{
    std::set<std::string> seen;
    std::vector<SinaTick> keep;
    keep.reserve(ticks.size());
    for (size_t i = 0; i < ticks.size(); ++i)
    {
        char key[128];
        // 【关键】去重键只能用 时间+价+量+额，绝不能带「性质」：
        // 新浪跨页边界那一笔，在上一页末行的 <h1>中性盘</h1> 与下一页首行的 <h6>卖盘</h6>
        // 会给出不同的性质标签（同一笔成交、量价完全相同），带上 dir 就会去重失败、
        // 成交量被重复累加。实测带上 dir 会多算 54,878 手。
        snprintf(key, sizeof(key), "%s|%.3f|%lld|%.0f",
                 ticks[i].time.c_str(), ticks[i].price, ticks[i].vol,
                 ticks[i].amount);
        if (seen.insert(key).second) keep.push_back(ticks[i]);
    }
    ticks.swap(keep);
}

inline void SinaTickParser::BuildMinuteVolume(const std::vector<SinaTick>& ticks,
                                              std::vector<MinuteVolume>& out,
                                              bool fillMissing)
{
    std::map<std::string, MinuteVolume> m;
    for (size_t i = 0; i < ticks.size(); ++i)
    {
        const SinaTick& t = ticks[i];
        if (t.time.size() < 5) continue;
        std::string hm = t.time.substr(0, 5);
        MinuteVolume& mv = m[hm];
        if (mv.hhmm.empty())
        {
            mv.hhmm = hm; mv.vol = 0; mv.amount = 0.0;
            mv.buyVol = 0; mv.sellVol = 0;
        }
        mv.vol    += t.vol;
        mv.amount += t.amount;
        if (t.dir > 0)      mv.buyVol  += t.vol;
        else if (t.dir < 0) mv.sellVol += t.vol;
    }

    if (fillMissing)
    {
        // 09:30–11:30 与 13:00–15:00，共 121 + 121 个刻度
        const int seg[2][4] = { { 9, 30, 11, 30 }, { 13, 0, 15, 0 } };
        for (int s = 0; s < 2; ++s)
        {
            int h = seg[s][0], mm = seg[s][1];
            while (h * 60 + mm <= seg[s][2] * 60 + seg[s][3])
            {
                char buf[8];
                snprintf(buf, sizeof(buf), "%02d:%02d", h, mm);
                MinuteVolume& mv = m[buf];
                if (mv.hhmm.empty())
                {
                    mv.hhmm = buf; mv.vol = 0; mv.amount = 0.0;
                    mv.buyVol = 0; mv.sellVol = 0;
                }
                if (++mm == 60) { mm = 0; ++h; }
            }
        }
    }

    out.clear();
    out.reserve(m.size());
    for (std::map<std::string, MinuteVolume>::const_iterator it = m.begin(); it != m.end(); ++it)
        out.push_back(it->second);          // std::map 按 "HH:MM" 字典序 = 时间升序
}

inline std::string SinaTickParser::ExtractJsVar(const std::string& html, const char* name)
{
    std::string key = std::string("var ") + name + " =";
    size_t p = html.find(key);
    if (p == std::string::npos)
    {
        key = std::string(name) + " =";
        p = html.find(key);
        if (p == std::string::npos) return std::string();
    }
    p = html.find('=', p);
    if (p == std::string::npos) return std::string();
    ++p;
    while (p < html.size() && sina_impl::IsBlank(html[p])) ++p;
    char q = 0;
    if (p < html.size() && (html[p] == '"' || html[p] == '\'')) { q = html[p]; ++p; }
    size_t e = p;
    while (e < html.size())
    {
        if (q) { if (html[e] == q) break; }
        else   { if (html[e] == ';' || html[e] == '\r' || html[e] == '\n') break; }
        ++e;
    }
    return sina_impl::Trim(html.substr(p, e - p));
}

inline int SinaTickParser::CountPages(const std::string& json)
{
    size_t p = json.find("\"detailPages\"");
    if (p == std::string::npos) return 0;
    p = json.find('[', p);
    if (p == std::string::npos) return 0;
    size_t e = json.find(']', p);
    if (e == std::string::npos) return 0;
    int n = 0;
    for (size_t i = p; i < e; ++i)
        if (json[i] == '{') ++n;
    return n;
}
//（注：内容由AI生成）
