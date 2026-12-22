#include "pch.h"
#include "NetFetch.h"
#include "DataManager.h"
#include "Common.h"
#include "LocalHttpProxy.h"
#include <afxinet.h>
#include <winhttp.h>
#include <vector>

#pragma comment(lib, "winhttp.lib")

bool CNetFetch::s_prefer_proxy = false;
std::time_t CNetFetch::s_prefer_proxy_until = 0;

// 代理模式下，直连失败后"优先代理"状态的缓存时长（秒）
static const int PROXY_CACHE_SECONDS = 120;

// 解析 URL：scheme://host:port/path?query
// 成功时 isHttps、host、port、path 被赋值
static bool ParseURL(const std::wstring& url, bool& isHttps, std::wstring& host, int& port, std::wstring& path)
{
	isHttps = false;
	port = 80;
	host.clear();
	path = L"/";

	std::wstring rest;
	if (url.find(L"https://") == 0)
	{
		isHttps = true;
		port = 443;
		rest = url.substr(8);
	}
	else if (url.find(L"http://") == 0)
	{
		isHttps = false;
		port = 80;
		rest = url.substr(7);
	}
	else
	{
		return false;  // 不支持的协议
	}

	// 分离 host:port 和 path
	size_t slashPos = rest.find(L'/');
	std::wstring hostPort = (slashPos != std::wstring::npos) ? rest.substr(0, slashPos) : rest;
	if (slashPos != std::wstring::npos)
		path = rest.substr(slashPos);
	else
		path = L"/";

	// 分离 host 和 port
	size_t colonPos = hostPort.find(L':');
	if (colonPos != std::wstring::npos)
	{
		host = hostPort.substr(0, colonPos);
		try {
			port = std::stoi(hostPort.substr(colonPos + 1));
		} catch (...) {
			return false;
		}
	}
	else
	{
		host = hostPort;
	}

	return !host.empty();
}

// 统一的 URL 获取入口
// 正常模式（未启用 SOCKS5 代理）：直接访问网络
// 代理模式（启用了 SOCKS5 代理）：启动本地 HTTP 代理桥接，优先直连，失败回退到代理
bool CNetFetch::GetURL(const std::wstring& url, std::string& result,
	LPCTSTR user_agent, LPCTSTR headers)
{
	result.clear();

	// ========== 正常模式 ==========
	// 未启用 SOCKS5 代理：优先按系统代理设置访问（与浏览器一致，部分站点/网络只有走系统代理才能连通），
	// 失败后再强制直连兜底（系统未配置代理时两者等价，不会产生额外等待）
	if (!g_data.m_setting_data.m_use_socks5_proxy)
	{
		if (FetchOnce(url, result, user_agent, headers, std::wstring(), 8, true))
			return true;
		result.clear();
		return FetchOnce(url, result, user_agent, headers, std::wstring(), 8, false);
	}

	// ========== 代理模式 ==========
	// 启用了 SOCKS5 代理：启动本地 HTTP 代理（把 SOCKS5 转为 HTTP 代理，供 WinINet 使用）
	// 若代理地址无效或启动失败，Start 内部会返回 false，此时回退到直连
	auto& localProxy = CLocalHttpProxy::Instance();
	if (!localProxy.Start(g_data.m_setting_data.m_socks5_proxy))
	{
		// 本地代理启动失败，回退到直连
		return FetchOnce(url, result, user_agent, headers, std::wstring(), 10);
	}
	std::wstring localProxyAddr = localProxy.GetProxyAddress();

	// 代理模式下优先直连（系统级代理如 Proxifier 会拦截直连请求走 SOCKS5）
	// 直连失败后走本地代理，缓存"优先代理"状态避免重复等待直连超时
	std::time_t now = std::time(nullptr);
	if (s_prefer_proxy && now < s_prefer_proxy_until)
	{
		// 近期直连失败，直接走本地代理
		if (FetchOnce(url, result, user_agent, headers, localProxyAddr, 10))
			return true;
		// 本地代理也失败，再试一次直连兜底（代理可能临时不可用）
		return FetchOnce(url, result, user_agent, headers, std::wstring(), 10);
	}

	// 探测直连（短超时，快速失败）
	if (FetchOnce(url, result, user_agent, headers, std::wstring(), 3))
	{
		s_prefer_proxy = false;
		return true;
	}

	// 直连失败：改走本地代理，并缓存"优先代理"状态
	s_prefer_proxy = true;
	s_prefer_proxy_until = now + PROXY_CACHE_SECONDS;
	return FetchOnce(url, result, user_agent, headers, localProxyAddr, 10);
}

// 单次 HTTP 请求
// proxy 为空表示不使用显式代理；use_system_proxy 决定是走系统代理设置还是强制直连
bool CNetFetch::FetchOnce(const std::wstring& url, std::string& result,
	LPCTSTR user_agent, LPCTSTR headers,
	const std::wstring& proxy, int connect_timeout, bool use_system_proxy)
{
	result.clear();

	// 解析 URL
	bool isHttps = false;
	std::wstring host, path;
	int port = 80;
	if (!ParseURL(url, isHttps, host, port, path))
		return false;

	// 配置访问类型：系统代理设置 / 强制直连 / 指定的本地 HTTP 代理
	DWORD accessType = use_system_proxy ? INTERNET_OPEN_TYPE_PRECONFIG : INTERNET_OPEN_TYPE_DIRECT;
	LPCTSTR proxyStr = NULL;
	if (!proxy.empty())
	{
		accessType = INTERNET_OPEN_TYPE_PROXY;
		proxyStr = proxy.c_str();
	}

	CString agent = (user_agent != nullptr && user_agent[0] != _T('\0')) ? user_agent : _T("Mozilla/5.0");

	CInternetSession session(agent, 1, accessType, proxyStr, NULL, 0);

	// 设置超时（缩短超时避免线程退出时长时间阻塞）
	session.SetOption(INTERNET_OPTION_CONNECT_TIMEOUT, connect_timeout * 1000);
	session.SetOption(INTERNET_OPTION_SEND_TIMEOUT, 5000);
	session.SetOption(INTERNET_OPTION_RECEIVE_TIMEOUT, 5000);

	DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_KEEP_CONNECTION;
	if (isHttps)
		flags |= INTERNET_FLAG_SECURE;

	CHttpConnection* pConn = NULL;
	CHttpFile* pFile = NULL;

	try
	{
		pConn = session.GetHttpConnection(host.c_str(), (INTERNET_PORT)port);
		if (pConn == NULL)
			return false;

		pFile = pConn->OpenRequest(CHttpConnection::HTTP_VERB_GET, path.c_str(),
			NULL, 1, NULL, NULL, flags);
		if (pFile == NULL)
		{
			pConn->Close();
			delete pConn;
			return false;
		}

		// 添加请求头
		if (headers != nullptr && headers[0] != _T('\0'))
		{
			CString strHeaders(headers);
			strHeaders += _T("\r\n");
			pFile->AddRequestHeaders(strHeaders);
		}

		pFile->SendRequest();

		// 检查 HTTP 状态码
		DWORD statusCode = 0;
		pFile->QueryInfoStatusCode(statusCode);

		// 读取响应体
		char buf[8192];
		UINT nRead;
		while ((nRead = pFile->Read(buf, sizeof(buf))) > 0)
		{
			result.append(buf, nRead);
		}

		pFile->Close();
		delete pFile;
		pConn->Close();
		delete pConn;

		if (statusCode != 200 || result.empty())
		{
			CString logText;
			logText.Format(_T("HTTP 状态异常(%u): %s"), statusCode, url.c_str());
			CCommon::WriteLog(logText.GetString());
			return false;
		}

		return true;
	}
	catch (CInternetException* e)
	{
		CString logText;
		logText.Format(_T("HTTP 请求失败(错误码 %u): %s"), e->m_dwError, url.c_str());
		CCommon::WriteLog(logText.GetString());
		e->Delete();
	}
	catch (...)
	{
	}

	if (pFile) { try { pFile->Close(); } catch (...) {} delete pFile; }
	if (pConn) { try { pConn->Close(); } catch (...) {} delete pConn; }
	return false;
}

// WinHTTP 单次 GET 请求（按 URL 前缀决定是否走 TLS）
static bool WinHttpFetchOnce(const std::wstring& url, std::string& result,
	LPCTSTR user_agent, LPCTSTR headers)
{
	result.clear();

	// 拆解 URL（path 与 query 分开返回，需拼接回请求行）
	URL_COMPONENTS uc{};
	uc.dwStructSize = sizeof(uc);
	wchar_t hostName[256] = {};
	wchar_t urlPath[8192] = {};
	wchar_t extraInfo[8192] = {};
	uc.lpszHostName = hostName;
	uc.dwHostNameLength = _countof(hostName) - 1;
	uc.lpszUrlPath = urlPath;
	uc.dwUrlPathLength = _countof(urlPath) - 1;
	uc.lpszExtraInfo = extraInfo;
	uc.dwExtraInfoLength = _countof(extraInfo) - 1;
	if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc))
		return false;

	const bool isHttps = (url.size() >= 8 && _wcsnicmp(url.c_str(), L"https://", 8) == 0);
	// 注意：不依赖 uc.nScheme/uc.nPort 判断协议——未提供 scheme 缓冲区时它们可能不被填充，
	// 会导致对 443 端口发明文 HTTP（服务端返回 400 The plain HTTP request was sent to HTTPS port）
	INTERNET_PORT port = (uc.nPort != 0) ? uc.nPort
		: (isHttps ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT);
	std::wstring requestPath = std::wstring(urlPath) + extraInfo;
	if (requestPath.empty())
		requestPath = L"/";

	// 代理：默认走系统代理设置；配置了 SOCKS5 时走本地 HTTP 桥接代理
	std::wstring proxyAddr;
	DWORD accessType = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
	if (g_data.m_setting_data.m_use_socks5_proxy)
	{
		auto& localProxy = CLocalHttpProxy::Instance();
		if (localProxy.Start(g_data.m_setting_data.m_socks5_proxy))
		{
			proxyAddr = localProxy.GetProxyAddress();
			accessType = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
		}
	}

	CString agent = (user_agent != nullptr && user_agent[0] != _T('\0')) ? user_agent : _T("Mozilla/5.0");
	HINTERNET hSession = WinHttpOpen(agent, accessType,
		accessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY ? proxyAddr.c_str() : WINHTTP_NO_PROXY_NAME,
		WINHTTP_NO_PROXY_BYPASS, 0);
	if (hSession == nullptr && accessType == WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY)
	{
		// 旧系统不支持自动代理时回退到系统默认代理
		hSession = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
			WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	}
	if (hSession == nullptr)
		return false;

	WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 10000);

	bool ok = false;
	HINTERNET hConnect = WinHttpConnect(hSession, hostName, port, 0);
	if (hConnect != nullptr)
	{
		HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", requestPath.c_str(),
			nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
			isHttps ? WINHTTP_FLAG_SECURE : 0);
		if (hRequest != nullptr)
		{
			// 补齐浏览器常见请求头：部分接口（如东方财富）缺少这些头会直接返回 400
			WinHttpAddRequestHeaders(hRequest, _T("Accept: */*"), static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD);
			WinHttpAddRequestHeaders(hRequest, _T("Accept-Language: zh-CN,zh;q=0.9"), static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD);
			if (headers != nullptr && headers[0] != _T('\0'))
			{
				CString strHeaders(headers);
				WinHttpAddRequestHeaders(hRequest, strHeaders, static_cast<DWORD>(-1L),
					WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
			}

			if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
				WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
				&& WinHttpReceiveResponse(hRequest, nullptr))
			{
				DWORD statusCode = 0;
				DWORD dwSize = sizeof(statusCode);
				WinHttpQueryHeaders(hRequest,
					WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
					WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &dwSize, WINHTTP_NO_HEADER_INDEX);

				char buf[8192];
				DWORD nRead = 0;
				while (WinHttpReadData(hRequest, buf, sizeof(buf), &nRead) && nRead > 0)
					result.append(buf, nRead);

				if (statusCode == 200 && !result.empty())
				{
					ok = true;
				}
				else
				{
					// 非 200 时把响应体前 200 字节写日志，便于确认是服务端校验还是 WAF 拦截
					std::string preview = result.substr(0, 200);
					for (char& ch : preview)
					{
						if (ch == '\r' || ch == '\n' || ch == '\t')
							ch = ' ';
					}
					std::string logText = "WinHTTP 状态异常(" + std::to_string(statusCode) + "): "
						+ CCommon::UnicodeToStr(url.c_str(), true) + " 响应: " + preview;
					CCommon::WriteLog(logText.c_str());
					result.clear();
				}
			}
			else
			{
				CString logText;
				logText.Format(_T("WinHTTP 请求失败(错误码 %u): %s"), GetLastError(), url.c_str());
				CCommon::WriteLog(logText.GetString());
			}
			WinHttpCloseHandle(hRequest);
		}
		WinHttpCloseHandle(hConnect);
	}
	WinHttpCloseHandle(hSession);
	return ok;
}

// 用 WinHTTP 发起 GET 请求（支持 HTTP/2）
bool CNetFetch::GetURLByWinHttp(const std::wstring& url, std::string& result,
	LPCTSTR user_agent, LPCTSTR headers)
{
	// 先按原 URL 访问（HTTPS）
	if (WinHttpFetchOnce(url, result, user_agent, headers))
		return true;

	// HTTPS 失败时退化到 80 端口明文重试：
	// 个别接口（东方财富 push2）在 h2 协商下返回客户端无法解析的响应（12152），
	// 走明文 HTTP/1.1（无 ALPN）可正常返回。
	if (url.size() >= 8 && _wcsnicmp(url.c_str(), L"https://", 8) == 0)
	{
		result.clear();
		std::wstring httpUrl = L"http://" + url.substr(8);
		return WinHttpFetchOnce(httpUrl, result, user_agent, headers);
	}
	return false;
}
