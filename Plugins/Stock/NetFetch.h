#pragma once
#include <string>

// 网络抓取模块：封装通过 WinINet（CInternetSession）直连发起 HTTP GET 请求
// WinINet 使用系统 SChannel TLS 栈，指纹与浏览器一致，避免部分行情站点拦截。
class CNetFetch
{
public:
	// 发起 GET 请求（直连），成功时 result 写入响应体（原始字节）
	static bool GetURL(const std::wstring& url, std::string& result,
		LPCTSTR user_agent, LPCTSTR headers);

private:
	static bool FetchOnce(const std::wstring& url, std::string& result,
		LPCTSTR user_agent, LPCTSTR headers, int connect_timeout);
};
