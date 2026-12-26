#include "pch.h"
#include "OrderBookPanel.h"
#include "ChartColors.h"
#include "Common.h"
#include "DataManager.h"
#include <algorithm>
#include <limits>
#include <cmath>

// 量（手）统一格式化：绝对值>=1万折算为"万"并保留2位小数，不足1万原样输出
static CString FormatVolWan(long long v)
{
	CString s;
	if (std::abs(v) >= 10000)
		s.Format(_T("%.2f万"), v / 10000.0);
	else
		s.Format(_T("%lld"), v);
	return s;
}

// 净流入量（手）格式化：带正负号，绝对值>=1万折算为"万"并保留2位小数
static CString FormatNetLots(long long net)
{
	CString s;
	const TCHAR* sign = net > 0 ? _T("+") : (net < 0 ? _T("-") : _T(""));
	long long absVal = std::abs(net);
	if (absVal >= 10000)
		s.Format(_T("%s%.2f万"), sign, absVal / 10000.0);
	else
		s.Format(_T("%s%lld"), sign, absVal);
	return s;
}

// 右侧盘口统一字号基准：按盘口行高先取82%再缩85%（下限8px）
// 最高/最低、买卖十档（价格与挂单量）、净流入汇总、成交明细全部使用该字号
static int CalcDetailFontHeight(int rowH)
{
	const int compactH = max(6, static_cast<int>(rowH * 0.82));
	return max(8, MulDiv(compactH, 85, 100));
}

// 行内文字的垂直位置：让文字位于本行背景（band）的垂直中心。
// 注意：TEXTMETRIC 里没有 tmCapHeight（该字段属于 OUTLINETEXTMETRIC，仅TrueType 轮廓字体可用），
// 这里用 TEXTMETRIC 实际拥有的度量推算：
//   cellH = tmHeight（字符单元格高 = ascent + descent）
//   descent 区域对数字/字母而言是空白，单元格居中后数字墨迹会略偏下，
//   故再上移半个 descent，使数字墨迹中心与 band 中心基本重合。
// bandTop/bandH: 背景条上沿与高度（无背景条时直接传行顶/行高）
static int CalcRowTextY(CDC& memDC, int bandTop, int bandH)
{
	TEXTMETRIC tm{};
	memDC.GetTextMetrics(&tm);
	const int cellH = max(1, tm.tmHeight);
	const int descent = max(0, tm.tmDescent);
	int textY = bandTop + (bandH - cellH) / 2;
	if (bandH >= cellH)
		textY -= descent / 2;      // 有余量时按数字墨迹中心微调
	if (textY + cellH > bandTop + bandH)
		textY = bandTop + bandH - cellH;   // 防止文字底部越出本行
	if (textY < bandTop)
		textY = bandTop;
	return textY;
}

// ============================================================================
// 纯渲染层主入口：只读 MarketOrderBook 缓存数据，不做数据查询/计算
// ============================================================================

void COrderBookPanel::Draw(CDC& memDC, int left, int right, int height, const MarketOrderBook& book,
	const std::vector<STOCK::KLinePoint>& klineData,
	UIViewMode viewMode)
{
	// 精简版布局（13行）：
	// 0=最高, 1-5=卖五~卖一, 6=均值, 7-11=买一~买五, 12=最低
	// 卖一与买一之间为均值行（上下均有分隔横线）
	// 累计净流入/分钟明细/区间净流入已移除，该区域改由右侧关联股票面板占用
	const int totalRows = 13;
	const int headerHeight = g_data.RDPI(26);   // 仅主标题栏，盘口标题栏紧贴其下方
	const int obTitleH = g_data.RDPI(16);
	const int topOffset = headerHeight + obTitleH;
	const int panelW = right - left;
	memDC.FillSolidRect(left, headerHeight, panelW, obTitleH, COLOR_LIGHT_BLUE);
	const int rowHeight = (height - obTitleH) / totalRows;
	const int contentH = height - obTitleH;
	const int rem = contentH % totalRows;
	const int textX = left + g_data.RDPI(5) + 3;

	memDC.FillSolidRect(left, topOffset, panelW, contentH, RGB(250, 250, 250));
	memDC.SetBkMode(TRANSPARENT);

	LayoutContext lc;
	lc.left = left;
	lc.right = right;
	lc.height = height;
	lc.headerHeight = headerHeight;
	lc.obTitleH = obTitleH;
	lc.topOffset = topOffset;
	lc.panelW = panelW;
	lc.totalRows = totalRows;
	lc.rowHeight = rowHeight;
	lc.contentH = contentH;
	lc.rem = rem;
	lc.textX = textX;
	// 缓存布局供双击命中测试复用（与绘制共用同一套RowY/RowH公式）
	m_layout = lc;
	m_layoutValid = true;
	// 最高/最低/净流入/成交明细共用的统一字号基准：以盘口行高为唯一依据
	// （下方区域自身行高因整除可能比盘口小1px，不能用它算字号）
	m_detailFontH = CalcDetailFontHeight(rowHeight);
	m_detailColGap = g_data.RDPI(8);

	// 盘口各行文字统一使用同一字号（最高/最低/买卖十档/净流入/成交明细完全一致）
	// 注意：不能继承内存DC当前字体再改lfHeight——其默认字体是System点阵字体，
	// 尺寸固定，改lfHeight不会变小；必须显式创建可缩放字体（微软雅黑）。
	CFont* oldDrawFont = memDC.GetCurrentFont();

	// 数据模型未就绪时仅绘制背景
	if (!book.IsValid())
	{
		memDC.SelectObject(oldDrawFont);
		(void)viewMode; (void)klineData;
		return;
	}

	// 统一字号：右侧盘口全部文字使用同一字号（列间距自适应，放不下时整体一起缩小）
	FitDetailFont(memDC, lc.left, lc.right, lc.textX, lc.rowHeight, book);

	// 盘口十档、最高/最低、净流入、成交明细全部使用该字号绘制
	const int unifiedFontH = (m_detailFontH > 0) ? m_detailFontH : CalcDetailFontHeight(rowHeight);
	CFont drawCompactFont;
	drawCompactFont.CreateFont(-unifiedFontH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, _T("微软雅黑"));
	memDC.SelectObject(&drawCompactFont);

	// 0: 最高、6: 均值、12: 最低（直接使用模型预格式化文本）
	DrawHighLow(memDC, lc, book);
	STOCK::Volume maxVol = 0;
	std::vector<OrderBookRow> askRows;
	std::vector<OrderBookRow> bidRows;
	// 1-5: 卖五~卖一
	{
		askRows.reserve(5);
		for (int idx = 4; idx >= 0; --idx)
		{
			STOCK::Price price = book.GetAsk(idx).price;
			// 仅卖一(idx==0)显示后方累计主动成交量的瞬时变化量（模型缓存值，直接读取）
			long long delta = (idx == 0) ? book.GetOrderDeltaLots(price, true) : 0;
			auto row = BuildAskRow(book, idx, delta);
			if (row.totalVol > maxVol) maxVol = row.totalVol;
			askRows.push_back(row);
		}
	}

	// 7-11: 买一~买五
	{
		bidRows.reserve(5);
		for (int i = 0; i < 5; i++)
		{
			STOCK::Price price = book.GetBid(i).price;
			// 仅买一(idx==0)显示后方累计主动成交量的瞬时变化量（模型缓存值，直接读取）
			long long delta = (i == 0) ? book.GetOrderDeltaLots(price, false) : 0;
			auto row = BuildBidRow(book, i, delta);
			if (row.totalVol > maxVol) maxVol = row.totalVol;
			bidRows.push_back(row);
		}
	}

	// 价格列固定宽度：取买卖十档价格文本的最大宽度（另加少量余量兼容粗体版价格），
	// 使买/卖两侧的挂单量起点与背景条可用宽度完全一致（同挂单量得到同宽度背景）
	{
		int maxPriceW = 0;
		for (const auto& r : askRows) maxPriceW = max(maxPriceW, memDC.GetTextExtent(r.strPrice).cx);
		for (const auto& r : bidRows) maxPriceW = max(maxPriceW, memDC.GetTextExtent(r.strPrice).cx);
		lc.priceColW = maxPriceW + g_data.RDPI(2);
		m_layout.priceColW = lc.priceColW;
	}

	DrawPriceRows(memDC, lc, askRows, 1, maxVol);
	DrawPriceRows(memDC, lc, bidRows, 7, maxVol);

	memDC.SelectObject(oldDrawFont);

	// viewMode/klineData 仅用于旧完整版，精简版不再使用，避免未使用告警
	(void)viewMode; (void)klineData;
}

// ============================================================================
// 精简版盘口（新版Draw）子项实现（全部只读渲染）
// ============================================================================

void COrderBookPanel::DrawHighLow(CDC& memDC, const LayoutContext& lc, const MarketOrderBook& book)
{
	// 使用与下方净流入/成交明细行统一的小字号（FitDetailFont已按盘口行高统一计算，
	// 这里直接复用，不再单独缩放，否则两处字号会不一致）
	CFont* oldFont = memDC.GetCurrentFont();
	LOGFONT lf;
	oldFont->GetLogFont(&lf);
	const LONG sign = (lf.lfHeight < 0) ? -1 : 1;
	LONG absH = (m_detailFontH > 0) ? m_detailFontH : CalcDetailFontHeight(lc.rowHeight);
	lf.lfHeight = sign * absH;
	lf.lfQuality = CLEARTYPE_QUALITY;    // 小字号下明显更清晰

	CFont smallFont;
	smallFont.CreateFontIndirect(&lf);
	memDC.SelectObject(&smallFont);

	// 使用模型预格式化的文本，不做计算（字号已在FitDetailFont中统一保证放得下）
	const CString& highText = book.GetHighText();
	const CString& avgText = book.GetAvgText();
	const CString& lowText = book.GetLowText();

	// 第0行：最高价（紫色）
	{
		const int rowY = lc.RowY(0);
		const int rowH = lc.RowH(0);
		const int textY = CalcRowTextY(memDC, rowY, rowH);
		memDC.FillSolidRect(lc.left, rowY, lc.panelW, rowH, RGB(220, 235, 250));
		memDC.SetTextColor(RGB(128, 0, 128));
		memDC.TextOut(lc.textX, textY, highText);
	}

	// 第6行：卖一与买一之间的实时均价（暗金色，与分时图均价线同色；上下各一条分隔横线）
	{
		const int rowY = lc.RowY(6);
		const int rowH = lc.RowH(6);
		CPen* oldPen = memDC.GetCurrentPen();
		CPen sepPen(PS_SOLID, 1, RGB(200, 200, 200));
		memDC.SelectObject(&sepPen);
		memDC.MoveTo(lc.left, rowY);
		memDC.LineTo(lc.right, rowY);
		memDC.MoveTo(lc.left, rowY + rowH - 1);
		memDC.LineTo(lc.right, rowY + rowH - 1);
		memDC.SelectObject(oldPen);
		memDC.FillSolidRect(lc.left, rowY + 1, lc.panelW, rowH - 2, RGB(220, 235, 250));
		const int textY = CalcRowTextY(memDC, rowY + 1, rowH - 2);
		memDC.SetTextColor(RGB(153, 120, 1));
		memDC.TextOut(lc.textX, textY, avgText);
	}

	// 第12行：买五下方的最低价（墨绿色）
	{
		const int rowY = lc.RowY(12);
		const int rowH = lc.RowH(12);
		const int textY = CalcRowTextY(memDC, rowY + 1, rowH - 1);
		CPen* oldPen = memDC.GetCurrentPen();
		CPen sepPen(PS_SOLID, 1, RGB(200, 200, 200));
		memDC.SelectObject(&sepPen);
		memDC.MoveTo(lc.left, rowY);
		memDC.LineTo(lc.right, rowY);
		memDC.SelectObject(oldPen);
		memDC.FillSolidRect(lc.left, rowY + 1, lc.panelW, rowH - 1, RGB(220, 235, 250));
		memDC.SetTextColor(RGB(0, 100, 0));
		memDC.TextOut(lc.textX, textY, lowText);
	}

	memDC.SelectObject(oldFont);
}

// ============================================================================
// 成交明细界面（MX模式）：显示最近20分钟每分钟净流入（只读渲染层）
// ============================================================================
void COrderBookPanel::DrawTickDetail(CDC& memDC, int left, int right, int height, const MarketOrderBook& book)
{
	// MX模式下盘口未绘制，盘口双击命中测试失效
	m_layoutValid = false;

	// 内容区域（盘口标题栏下方）
	int headerHeight = g_data.RDPI(26);   // 仅主标题栏，盘口标题栏紧贴其下方
	int obTitleH = g_data.RDPI(16);
	int topOffset = headerHeight + obTitleH;
	int contentH = height - obTitleH;
	if (contentH <= 0)
		return;
	int textX = left + g_data.RDPI(5) + 3;

	// 绘制盘口标题栏背景，避免残留其它模式内容
	memDC.FillSolidRect(left, headerHeight, right - left, obTitleH, COLOR_LIGHT_BLUE);

	// 复用模型同一份20分钟净流入缓存，MX模式全量显示
	const auto& nets = book.GetMinuteNets();
	const int total = static_cast<int>(nets.size());
	const int showCount = min(20, total);
	if (showCount <= 0)
		return;

	// 明细区从第二行开始，顶部汇总行：整日累计净流入（直接读模型缓存值）
	const int rowH = max(1, contentH / 22);
	CPen* oldPen = memDC.GetCurrentPen();

	// 明细行同样使用可缩放字体（不能继承内存DC的System点阵字体，其尺寸固定无法缩小）
	CFont* oldTickFont = memDC.GetCurrentFont();
	const int tickCompactH = max(9, static_cast<int>(rowH * 0.8));
	CFont tickSmallFont;
	tickSmallFont.CreateFont(-tickCompactH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, _T("微软雅黑"));
	memDC.SelectObject(&tickSmallFont);

	// 顶部汇总行
	{
		double cumNetInflow = book.GetCumNetInflow();   // 直接读模型缓存
		bool isPos = (cumNetInflow >= 0);
		double wanVal = cumNetInflow / 10000.0;
		CString labelTxt = L"累计净流入:";
		CString valTxt;
		valTxt.Format(L"%s%.2f万", isPos ? L"+" : L"-", std::abs(wanVal));

		memDC.SetTextColor(isPos ? COLOR_RED_UP : COLOR_GREEN_DOWN);
		int textY = CalcRowTextY(memDC, topOffset, rowH);
		memDC.TextOut(textX, textY, labelTxt);
		// 金额右对齐到面板右缘
		int valW = memDC.GetTextExtent(valTxt).cx;
		memDC.TextOut(right - valW - g_data.RDPI(2), textY, valTxt);

		// 与明细区之间画分隔线
		CPen sepPen(PS_SOLID, 1, RGB(200, 200, 200));
		memDC.SelectObject(&sepPen);
		int sepY = topOffset + rowH - 1;
		memDC.MoveTo(left, sepY);
		memDC.LineTo(right, sepY);
		memDC.SelectObject(oldPen);
	}

	// 分钟净流入区从第二行开始（按时间升序，最新分钟在最下方）
	int rowY = topOffset + rowH;
	for (int i = 0; i < showCount; ++i)
	{
		const auto& m = nets[total - showCount + i];

		// 各行底部画分隔线
		if (i > 0)
		{
			CPen sepPen(PS_SOLID, 1, RGB(230, 230, 230));
			memDC.SelectObject(&sepPen);
			memDC.MoveTo(left, rowY);
			memDC.LineTo(right, rowY);
			memDC.SelectObject(oldPen);
		}

		int textY = CalcRowTextY(memDC, rowY, rowH);

		// 左侧：分钟时间
		memDC.SetTextColor(RGB(90, 90, 90));
		memDC.TextOut(textX, textY, m.timeKey.c_str());

		// 右侧：该分钟净流入（主动买手数-主动卖手数）
		COLORREF color = m.netVol > 0 ? COLOR_RED_UP : (m.netVol < 0 ? COLOR_GREEN_DOWN : RGB(120, 120, 120));
		CString valTxt = FormatNetLots(m.netVol);
		memDC.SetTextColor(color);
		int valW = memDC.GetTextExtent(valTxt).cx;
		memDC.TextOut(right - valW - g_data.RDPI(2), textY, valTxt);

		rowY += rowH;
	}

	// 底部汇总行：近20分钟净流入合计（直接读模型缓存值）
	{
		int footY = topOffset + 21 * rowH;
		double netInflow = book.GetRecentMinuteNetInflow(20);

		// 分隔线（与汇总行上方）
		{
			CPen sepPen(PS_SOLID, 1, RGB(200, 200, 200));
			memDC.SelectObject(&sepPen);
			memDC.MoveTo(left, footY);
			memDC.LineTo(right, footY);
			memDC.SelectObject(oldPen);
		}

		int textY = CalcRowTextY(memDC, footY, rowH);
		bool isPositive = (netInflow >= 0);
		memDC.SetTextColor(isPositive ? COLOR_RED_UP : COLOR_GREEN_DOWN);

		CString labelTxt = L"流入:";
		CString valTxt;
		valTxt.Format(L"%s%.2f万", isPositive ? L"+" : L"-", std::abs(netInflow / 10000.0));
		memDC.TextOut(textX, textY, labelTxt);
		// 金额右对齐到面板右缘
		int valW = memDC.GetTextExtent(valTxt).cx;
		memDC.TextOut(right - valW - g_data.RDPI(2), textY, valTxt);
	}

	memDC.SelectObject(oldTickFont);
	memDC.SelectObject(oldPen);
}

// ============================================================================
// 构建下方成交明细行数据（净流入汇总 + 最近10条逐笔成交），纯格式化，不做数据查询
// ============================================================================
void COrderBookPanel::BuildDetailData(const MarketOrderBook& book, DetailData& data) const
{
	const auto& lines = book.GetTransLines();
	const int rowCount = 10;
	const int showCount = min(rowCount, static_cast<int>(lines.size()));
	data.rows.reserve(showCount);

	// 缓存按最新在前，预先按显示顺序整理最近10条，最新成交落在最下方
	double buyAmount = 0.0;   // 主动买入金额合计（元）
	double sellAmount = 0.0;  // 主动卖出金额合计（元）
	std::wstring lastMinute;
	for (int row = 0; row < showCount; ++row)
	{
		const auto& t = lines[showCount - 1 - row];
		DetailRow line;
		line.color = (t.buyOrSell == 1) ? COLOR_GREEN_DOWN : COLOR_RED_UP;

		// 接口时间可能为 HH:MM 或 HH:MM:SS，统一截取到分钟 HH:MM；同一分钟只显示一次时间
		const std::wstring minuteKey = t.timeKey.size() >= 5 ? t.timeKey.substr(0, 5) : t.timeKey;
		if (minuteKey != lastMinute)
		{
			line.timeText = minuteKey.c_str();
			lastMinute = minuteKey;
		}

		line.priceText.Format(L"%.3f", t.price);

		// 成交额（元）：四舍五入保留1位小数；绝对值>=1万折算为"万"并保留1位小数
		const double turnover = t.price * static_cast<double>(t.vol) * 100.0;
		if (t.buyOrSell == 0)
			buyAmount += turnover;
		else if (t.buyOrSell == 1)
			sellAmount += turnover;
		const double amount = std::round(turnover * 10.0) / 10.0;
		if (std::abs(amount) >= 10000.0)
			line.amountText.Format(L"%.1f万", std::round(amount / 1000.0) / 10.0);
		else
			line.amountText.Format(L"%.1f", amount);
		data.rows.push_back(std::move(line));
	}

	// 这10笔成交的净流入（元）= 主动买入金额 - 主动卖出金额
	const double netInflow = buyAmount - sellAmount;
	data.summaryLabel = L"流入:";
	data.summaryValue.Format(L"%.1f万", std::round(netInflow / 1000.0) / 10.0);
	data.summaryColor = (netInflow >= 0) ? COLOR_RED_UP : COLOR_GREEN_DOWN;
}

// ============================================================================
// 统一计算右侧盘口共用字号与列间距
// 先按盘口行高取基准字号；放不下时先压缩列间距，仍放不下才整体一起缩小字号，
// 保证最高/最低/买卖十档/净流入/成交明细的字号始终一致
// （各自缩放会出现净流入比最高/最低小一号、买卖盘价格又大一号的情况）
// ============================================================================
void COrderBookPanel::FitDetailFont(CDC& memDC, int left, int right, int textX, int rowH,
	const MarketOrderBook& book)
{
	const int baseH = CalcDetailFontHeight(rowH);
	m_detailFontH = baseH;
	m_detailColGap = g_data.RDPI(8);

	const int availW = right - textX - g_data.RDPI(2);
	if (availW <= 0)
		return;

	DetailData data;
	BuildDetailData(book, data);

	const int gapCandidates[4] = { g_data.RDPI(8), g_data.RDPI(6), g_data.RDPI(4), g_data.RDPI(2) };

	CFont* oldFont = memDC.GetCurrentFont();
	CFont testFont;
	for (int fontH = baseH; fontH >= 6; --fontH)
	{
		testFont.CreateFont(-fontH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, _T("微软雅黑"));
		memDC.SelectObject(&testFont);

		const int timeColW = memDC.GetTextExtent(L"00:00").cx;
		int priceColW = 0;
		int amountColW = 0;
		for (const auto& row : data.rows)
		{
			priceColW = max(priceColW, memDC.GetTextExtent(row.priceText).cx);
			amountColW = max(amountColW, memDC.GetTextExtent(row.amountText).cx);
		}
		const int summaryW = memDC.GetTextExtent(data.summaryLabel).cx
			+ memDC.GetTextExtent(data.summaryValue).cx;
		// 最高/最低/均价行文本也必须放得下，否则上方缩小、下方不缩小又会字号不一致
		const int highLowW = max(max(memDC.GetTextExtent(book.GetHighText()).cx,
			memDC.GetTextExtent(book.GetAvgText()).cx),
			memDC.GetTextExtent(book.GetLowText()).cx);

		int chosenGap = gapCandidates[0];
		bool fit = false;
		for (int i = 0; i < 4; ++i)
		{
			const int gap = gapCandidates[i];
			const int need = max(timeColW + gap + priceColW + gap + amountColW, summaryW + gap);
			if (need <= availW)
			{
				chosenGap = gap;
				fit = true;
				break;
			}
		}
		if (fit && highLowW <= availW)
		{
			m_detailFontH = fontH;
			m_detailColGap = chosenGap;
			memDC.SelectObject(oldFont);
			testFont.DeleteObject();
			return;
		}
		memDC.SelectObject(oldFont);
		testFont.DeleteObject();
	}

	// 极端窄窗口：取最小字号与最小间距，各区域字号仍保持一致（内容可能被裁切）
	m_detailFontH = 6;
	m_detailColGap = gapCandidates[3];
}

// ============================================================================
// 无关联股票时的盘口下方区域：首行净流入汇总，其后最近10条逐笔成交（3列：时间/价格/金额），最新在最下方
// ============================================================================
void COrderBookPanel::DrawLatestTransactions(CDC& memDC, int left, int right, int top, int height,
	const MarketOrderBook& book)
{
	const int panelW = right - left;
	if (panelW <= 0 || height <= 0)
		return;

	memDC.FillSolidRect(left, top, panelW, height, RGB(250, 250, 250));
	memDC.SetBkMode(TRANSPARENT);

	const int rowCount = 10;
	const int totalRows = rowCount + 1;   // 第0行：净流入汇总，第1~10行：逐笔成交

	DetailData data;
	BuildDetailData(book, data);
	const int showCount = static_cast<int>(data.rows.size());
	if (showCount <= 0)
		return;

	const int textX = left + g_data.RDPI(5) + 3;
	const int rowH = max(1, height / totalRows);
	const int amountRight = right - g_data.RDPI(2);

	// 统一字号：与最高/最低行完全一致（由Draw的FitDetailFont统一计算，这里不再单独缩放）
	int fontH = m_detailFontH;
	int colGap = m_detailColGap;
	if (fontH <= 0)
	{
		// 兜底：盘口未绘制时按本地行高自行计算
		FitDetailFont(memDC, left, right, textX, rowH, book);
		fontH = (m_detailFontH > 0) ? m_detailFontH : CalcDetailFontHeight(rowH);
		colGap = (m_detailColGap > 0) ? m_detailColGap : g_data.RDPI(8);
	}

	CFont* oldFont = memDC.GetCurrentFont();
	CFont rowFont;
	rowFont.CreateFont(-fontH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, _T("微软雅黑"));
	memDC.SelectObject(&rowFont);

	const int timeColW = memDC.GetTextExtent(L"00:00").cx;
	const int priceX = textX + timeColW + colGap;

	CPen* oldPen = memDC.GetCurrentPen();
	// 汇总行上方与买五之间的分隔线
	{
		CPen sepPen(PS_SOLID, 1, RGB(200, 200, 200));
		memDC.SelectObject(&sepPen);
		memDC.MoveTo(left, top);
		memDC.LineTo(right, top);
		memDC.SelectObject(oldPen);
	}
	// 汇总行：位于买五与第一行成交明细之间，标签左对齐、数值右对齐，正红负绿
	{
		const int y = top;
		const int h = top + height / totalRows - y;
		const int textY = CalcRowTextY(memDC, y, h);
		memDC.SetTextColor(data.summaryColor);
		memDC.TextOut(textX, textY, data.summaryLabel);
		memDC.TextOut(amountRight - memDC.GetTextExtent(data.summaryValue).cx, textY, data.summaryValue);
	}
	// 汇总行与成交明细之间的分隔线
	{
		CPen sepPen(PS_SOLID, 1, RGB(200, 200, 200));
		memDC.SelectObject(&sepPen);
		const int sepY = top + height / totalRows;
		memDC.MoveTo(left, sepY);
		memDC.LineTo(right, sepY);
		memDC.SelectObject(oldPen);
	}

	for (int row = 0; row < showCount; ++row)
	{
		const auto& line = data.rows[row];
		const int y = top + (row + 1) * height / totalRows;
		const int h = top + (row + 2) * height / totalRows - y;
		if (h <= 0)
			continue;

		if (row > 0)
		{
			CPen sepPen(PS_SOLID, 1, RGB(230, 230, 230));
			memDC.SelectObject(&sepPen);
			memDC.MoveTo(left, y);
			memDC.LineTo(right, y);
			memDC.SelectObject(oldPen);
		}

		const int textY = CalcRowTextY(memDC, y, h);
		memDC.SetTextColor(line.color);
		// 第一列：时间（HH:MM，同一分钟仅首行显示）
		if (!line.timeText.IsEmpty())
			memDC.TextOut(textX, textY, line.timeText);
		// 第二列：价格（左对齐于固定列起点）
		memDC.TextOut(priceX, textY, line.priceText);
		// 第三列：金额（数字+万整体右对齐到面板右缘）
		memDC.TextOut(amountRight - memDC.GetTextExtent(line.amountText).cx, textY, line.amountText);
	}

	memDC.SelectObject(oldPen);
	memDC.SelectObject(oldFont);
}

// ============================================================================
// 辅助渲染函数（纯GDI绘制，不做数据计算）
// ============================================================================

void COrderBookPanel::DrawOrderBookRowText(CDC& memDC, const OrderBookRow& row, int x, int rowWidth,
	int rowLeft, int rowTop, int rowHeight, STOCK::Volume maxVol, int priceColW)
{
	(void)maxVol;   // 累计成交量背景列已移除，最大值仅原背景条使用
	COLORREF textColor;
	if (row.darkBackground)
		textColor = RGB(255, 255, 255);
	else
		textColor = row.priceColor;
	memDC.SetTextColor(textColor);

	// ===== 文字与背景条共用同一纵向基准 =====
	// 背景条铺满本行内部（上下各留 1px 边距），文字按「视觉中心」对齐到背景条中心，
	// 因此文字必然位于本行背景的正中间。
	// 注意：旧写法把「文本绘制坐标 y」直接当条子起点（y+4 / rowHeight-4），而 y 已被行内居中
	//       偏移过 → 条子整体下移、文字顶部露在条子之外，造成买卖盘文字与背景错位。
	const int bandTop = rowTop + 1;
	const int bandH = max(1, rowHeight - 2);
	// 字体度量在粗体切换前取当前统一字体，保证同一行内价格与挂单量基线完全一致
	const int textY = CalcRowTextY(memDC, bandTop, bandH);

	// 粗体字体
	CFont* pOldFont = nullptr;
	CFont boldFont;
	if (row.bold)
	{
		pOldFont = memDC.GetCurrentFont();
		LOGFONT lf;
		pOldFont->GetLogFont(&lf);
		lf.lfWeight = FW_BOLD;
		boldFont.CreateFontIndirect(&lf);
		memDC.SelectObject(&boldFont);
	}

	// 绘制价格背景色（仅买一/卖一行有背景色）+价格
	int nPriceWidth = memDC.GetTextExtent(row.strPrice).cx;
	if (row.fillBackground)
	{
		memDC.FillSolidRect(x, bandTop, nPriceWidth, bandH, row.backgroundColor);
	}
	// 基金净值横线：当该行价格与净值（保留3位小数）位于同一行时，绘制一条2像素的紫色净值横线
	if (row.IOPV > 0.1)
	{
		//       净值高出本档价 lastDigit/10 个价位，故横线距行底高度 = lastDigit/10 * 行高；
		//       GDI坐标从上往下，因此 lineY = rowTop + 行高*(10-lastDigit)/10。
		//       例如净值为1.2344（高出本档价1.234正好4个万分位），横线绘制在距行底40%（自上而下60%）处
		long long iopvScaled = std::llround(row.IOPV * 10000.0);   // 净值放大到万分位整数，取最后一位
		int lastDigit = static_cast<int>(iopvScaled % 10);

		int lineY = rowTop + rowHeight * (10 - lastDigit) / 10;
		int lineRight = x + nPriceWidth;   // 当前行右边界
		CPen navPen(PS_SOLID, 2, RGB(160, 32, 240));   // 基金净值紫色，与分时净值线颜色一致
		CPen* pOldPen = memDC.SelectObject(&navPen);
		memDC.MoveTo(rowLeft + 7, lineY);
		memDC.LineTo(lineRight, lineY);
		memDC.SelectObject(pOldPen);
	}
	//绘制价格文本
	if (row.bFirst)
	{
		memDC.SetTextColor(RGB(255, 255, 255));
	}
	memDC.TextOut(x, textY, row.strPrice);
	memDC.SetTextColor(textColor);

	if (row.bold && pOldFont)
		memDC.SelectObject(pOldFont);

	// 挂单量与价格同字号（右侧盘口统一字号），横向起点为价格列右缘
	const int volumeX = x + priceColW;   // 价格列固定宽度：买卖两侧挂单量起点完全对齐
	const int volWidth = rowWidth - priceColW; // 原累计成交量背景列已合并，可用宽度扩展到右侧整块
	const bool hasVol = !row.strVolume.IsEmpty();
	const int volW = hasVol ? memDC.GetTextExtent(row.strVolume).cx : 0;
	// 挂单量文本带一个前导空格，数字实际左缘 = 文本起点 + 空格宽度；
	// 背景条从数字左缘开始，数字才完整落在条子里面（否则数字会有一半露在条子外）
	const int spaceW = hasVol ? memDC.GetTextExtent(L" ").cx : 0;
	const int volDigitsX = volumeX + spaceW;
	const int volDigitsW = max(0, volW - spaceW);

	// 背景色先画，再画文字：整块区域统一显示挂单量背景色，长度仍按挂单量占比缩放
	// 背景条与价格背景条使用同一纵向基准（bandTop/bandH），保证挂单量文字也居中于条内
	const int volBackWidth = static_cast<int>(volWidth * row.orderRatio);
	if (volBackWidth > 2)
	{
		memDC.FillSolidRect(volDigitsX, bandTop, volBackWidth, bandH, row.volumeColor);
	}

	// 挂单量超出面板右边界时不绘制（窄窗口兜底）
	if (hasVol && volumeX + volW <= x + rowWidth)
	{
		memDC.SetTextColor(volBackWidth > volDigitsW ? COLOR_WHITE : COLOR_BLACK);
		memDC.TextOut(volumeX, textY, row.strVolume);
	}

	// 右对齐绘制剩余排队量与瞬时变化量（背景已在前面统一绘制，这里只画文字）
	// 布局：[...strVol] [diffVol] [remainVol] 右边距；空间不足时优先保留瞬时变化量
	int rightEdge = x + rowWidth - g_data.RDPI(4);
	const int volRight = volumeX + volW;
	int remainW = row.remainVol.IsEmpty() ? 0 : memDC.GetTextExtent(row.remainVol).cx;
	int diffW = row.diffVol.IsEmpty() ? 0 : memDC.GetTextExtent(row.diffVol).cx;
	const int minGap = g_data.RDPI(2);
	if (volRight + minGap + diffW + remainW > rightEdge)
	{
		if (volRight + minGap + diffW <= rightEdge)
			remainW = 0;      // 放不下剩余排队量：隐藏它，保留瞬时变化量
		else
		{
			remainW = 0;
			diffW = 0;       // 连瞬时变化量也放不下：一并隐藏，避免与挂单量重叠
		}
	}
	if (remainW > 0)
	{
		memDC.SetTextColor(row.remainVolColor);
		memDC.TextOut(rightEdge - remainW, textY, row.remainVol);
		rightEdge -= remainW;
	}
	if (diffW > 0)
	{
		memDC.SetTextColor(row.diffVolColor);
		memDC.TextOut(rightEdge - diffW, textY, row.diffVol);
	}
}

// 从模型行数据构建渲染行（价格/量/后缀格式化为文本），不做数据查询  卖盘
COrderBookPanel::OrderBookRow COrderBookPanel::BuildAskRow(const MarketOrderBook& book, int idx, long long delta) const
{
	MarketOrderBook::Level level = book.GetAsk(idx);
	double price = level.price;
	long long volume = level.volume / 100;

	OrderBookRow row;
	const double eps = 1e-6; // 万分之一的容错
	double truncIopv = std::trunc(book.GetIOPV() * 1000.0) / 1000.0;
	if (fabs(price - truncIopv) < eps)
	{
		row.IOPV = book.GetIOPV();
	}
	row.strPrice = book.IsETF() ? CCommon::FormatETFPrice(price) : CCommon::FormatFloat(price);
	row.strVolume = CString(_T(" ")) + FormatVolWan(volume);
	row.volumeColor = RGB(51, 255, 51);//

	// 累计成交量（卖盘显示主动买成交量，模型缓存值直接读取）
	auto cumVol = book.GetCumVol(price);
	row.totalVol = cumVol.first + cumVol.second;
	// 该档位存在排队监视规则时：右列改显剩余排队量（独立字段，蓝色）；背景条仍按累计成交量计算
	long long remain = book.GetRemainQueueAt(price, true);
	if (remain != (std::numeric_limits<long long>::min)())
	{
		row.remainVol = CString(_T(" ")) + FormatVolWan(remain);
		row.hasRemainQueue = true;
		// 瞬时变化量改为蓝色负数（-|delta|）；无变化(delta==0)不显示
		if (delta != 0)
		{
			row.diffVol = CString(_T("-")) + FormatVolWan(std::abs(delta));
			row.diffVolColor = RGB(0, 0, 255);
		}
		// 背景条照常绘制：长度与占比都用累计成交量数据（仅不显示累计数字）
		row.sumVolRatio = row.totalVol == 0 ? 0 : (double)cumVol.first / row.totalVol;
	}
	else
	{
		if (cumVol.first > 0)
		{
			row.sumVol = CString(_T(" ")) + FormatVolWan(cumVol.first);
			row.sumVolRatio = cumVol.second == 0 ? 1 : (double)cumVol.first / row.totalVol;
			row.sumVolColor = RGB(128, 0, 128);
		}
		if (delta != 0)
		{
			row.diffVol = CString(delta > 0 ? _T("+") : _T("-")) + FormatVolWan(std::abs(delta));
			row.diffVolColor = COLOR_RED_UP;
		}
	}
	row.priceColor = COLOR_RED_UP;
	if (book.IsHighestPrice(price))
	{
		row.priceColor = RGB(128, 0, 128);
		row.bold = true;
	}

	// 卖一背景色（仅当前价格=卖一时显示）
	if (idx == 0 && book.IsCurrentPrice(price))
	{
		row.bFirst = true;
		row.fillBackground = true;
		row.backgroundColor = RGB(255, 27, 27);
	}

	row.orderRatio = book.GetOrderRowRatio(level.volume);
	return row;
}

COrderBookPanel::OrderBookRow COrderBookPanel::BuildBidRow(const MarketOrderBook& book, int idx, long long delta) const
{
	MarketOrderBook::Level level = book.GetBid(idx);
	double price = level.price;
	long long volume = level.volume / 100;

	OrderBookRow row;
	const double eps = 1e-6;
	double truncIopv = std::trunc(book.GetIOPV() * 1000.0) / 1000.0;
	if (fabs(price - truncIopv) < eps)
	{
		row.IOPV = book.GetIOPV();
	}

	row.strPrice = book.IsETF() ? CCommon::FormatETFPrice(price) : CCommon::FormatFloat(price);
	row.strVolume = CString(_T(" ")) + FormatVolWan(volume);

	// 累计成交量（买盘显示主动卖成交量，模型缓存值直接读取）
	auto cumVol = book.GetCumVol(price);
	row.totalVol = cumVol.first + cumVol.second;
	// 该档位存在排队监视规则标记（决定右列与瞬时变化量的显示方式）
	long long remain = book.GetRemainQueueAt(price, false);
	bool hasRuleRemain = remain != (std::numeric_limits<long long>::min)();

	//瞬时变化量：规则行改蓝色负数（-|delta|），无变化不显示；否则原逻辑绿色
	if (hasRuleRemain)
	{
		if (delta != 0)
		{
			row.diffVol = CString(_T("-")) + FormatVolWan(std::abs(delta));
			row.diffVolColor = RGB(0, 0, 255);
		}
	}
	else if (delta != 0)
	{
		row.diffVol = CString(delta > 0 ? _T("+") : _T("-")) + FormatVolWan(std::abs(delta));
		row.diffVolColor = COLOR_GREEN_DOWN;
	}

	// 该档位存在排队监视规则时：右列改显剩余排队量（独立字段，蓝色）；背景条仍按累计成交量计算
	if (hasRuleRemain)
	{
		row.remainVol = CString(_T(" ")) + FormatVolWan(remain);
		row.hasRemainQueue = true;
		// 背景条照常绘制：占比用累计成交量（仅不显示累计数字）
		row.sumVolRatio = row.totalVol == 0 ? 0 : (double)cumVol.first / row.totalVol;
	}
	else if (cumVol.second > 0)
	{
		row.sumVol = CString(_T(" ")) + FormatVolWan(cumVol.second);
		row.sumVolRatio = cumVol.second == 0 ? 1 : (double)cumVol.first / row.totalVol;
		row.sumVolColor = RGB(0, 100, 0);
	}
	row.volumeColor = RGB(255, 112, 121);// RGB(255, 102, 135);
	row.priceColor = COLOR_GREEN_DOWN;
	if (book.IsLowestPrice(price))
	{
		row.priceColor = RGB(0, 100, 0);
		row.bold = true;
	}

	// 买一背景色（仅当前价格=买一时显示）
	if (idx == 0 && book.IsCurrentPrice(price))
	{
		row.bFirst = true;
		row.fillBackground = true;
		row.backgroundColor = RGB(0, 205, 3);
	}

	row.orderRatio = book.GetOrderRowRatio(level.volume);
	return row;
}

void COrderBookPanel::DrawPriceRows(CDC& memDC, const LayoutContext& lc, const std::vector<OrderBookRow>& rows, int startRow, STOCK::Volume maxVol)
{
	for (int i = 0; i < static_cast<int>(rows.size()); i++)
	{
		const int y = lc.RowY(startRow + i);
		const int h = lc.RowH(startRow + i);
		// 行几何（行顶/行高）直接传入：文字与背景条共用同一纵向基准，
		// 由 DrawOrderBookRowText 内部统一计算居中，避免文字与背景错位
		DrawOrderBookRowText(memDC, rows[i], lc.textX, lc.right - lc.textX, lc.left, y, h, maxVol, lc.priceColW);
	}
}

// 双击命中测试：复用最近一次 Draw 缓存的布局，检测最高行(0)与买卖十档(1~5, 7~11)
// 行号语义与绘制完全一致：0=最高行, 1~5=卖五~卖一, 6=均值行, 7~11=买一~买五, 12=最低行
// 均值行与最低行不参与命中
bool COrderBookPanel::HitTestOrderBook(const CPoint& clientPos, int& rowIdx) const
{
	rowIdx = -1;
	if (!m_layoutValid)
		return false;

	const LayoutContext& lc = m_layout;
	// 仅限首行+十档区域：最高行到买五行底（均值行占第6行，不命中）
	if (clientPos.x < lc.left || clientPos.x >= lc.right)
		return false;

	int top = lc.RowY(0);
	int bottom = lc.RowY(11) + lc.RowH(11);
	if (clientPos.y < top || clientPos.y >= bottom)
		return false;

	// 逐行匹配RowY/RowH（rem不均匀分配与绘制完全一致），跳过第6行均值行
	for (int i = 0; i <= 11; i++)
	{
		if (i == 6)
			continue;
		if (clientPos.y >= lc.RowY(i) && clientPos.y < lc.RowY(i) + lc.RowH(i))
		{
			rowIdx = i;
			return true;
		}
	}
	return false;
}