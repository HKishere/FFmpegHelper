// HttpServer.cpp
#include "HttpServer.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <thread>
#include <vector>
#include <algorithm>
#include <ctype.h>
#include <windows.h>

#pragma comment(lib, "Ws2_32.lib")

static bool SendAll(SOCKET s, const char* p, size_t n)
{
	size_t sent = 0;
	while (sent < n)
	{
		int r = ::send(s, p + sent, (int)(n - sent), 0);
		if (r <= 0) return false;
		sent += (size_t)r;
	}
	return true;
}

static std::string UrlDecode(const std::string& in)
{
	std::string out;
	out.reserve(in.size());
	for (size_t i = 0; i < in.size(); ++i)
	{
		if (in[i] == '%' && i + 2 < in.size())
		{
			auto hex = [](char c) -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return c - 'a' + 10;
				if (c >= 'A' && c <= 'F') return c - 'A' + 10;
				return -1;
			};
			int h = hex(in[i + 1]), l = hex(in[i + 2]);
			if (h >= 0 && l >= 0) { out.push_back((char)((h << 4) | l)); i += 2; continue; }
		}
		out.push_back(in[i]);
	}
	return out;
}

// 只允许字母数字、点、下划线、横线、斜杠，且不允许 ".."
static bool IsSafeRelPath(const std::string& p)
{
	if (p.empty() || p.size() > 512) return false;
	if (p.find("..") != std::string::npos) return false;
	for (size_t i = 0; i < p.size(); ++i)
	{
		char c = p[i];
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) continue;
		if (c == '.' || c == '_' || c == '-' || c == '/') continue;
		return false;
	}
	return true;
}

static const char* MimeOf(const std::string& path)
{
	std::string ext;
	size_t dot = path.find_last_of('.');
	if (dot != std::string::npos) ext = path.substr(dot + 1);
	for (size_t i = 0; i < ext.size(); ++i) ext[i] = (char)tolower(ext[i]);
	if (ext == "m3u8") return "application/vnd.apple.mpegurl";
	if (ext == "ts") return "video/mp2t";
	if (ext == "mp4" || ext == "m4v") return "video/mp4";
	if (ext == "html" || ext == "htm") return "text/html; charset=utf-8";
	if (ext == "js") return "application/javascript; charset=utf-8";
	if (ext == "css") return "text/css; charset=utf-8";
	if (ext == "json") return "application/json; charset=utf-8";
	if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
	if (ext == "png") return "image/png";
	if (ext == "ico") return "image/x-icon";
	return "application/octet-stream";
}

HttpServer::HttpServer(unsigned short port, std::string wwwDir, std::string recDir)
	: m_port(port), m_wwwDir(wwwDir), m_recDir(recDir), m_listen(INVALID_SOCKET), m_running(false)
{
}

HttpServer::~HttpServer()
{
	Stop();
}

bool HttpServer::Start(std::string& err)
{
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
	{
		err = "WSAStartup failed";
		return false;
	}
	m_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (m_listen == INVALID_SOCKET)
	{
		err = "socket() failed";
		return false;
	}
	BOOL reuse = TRUE;
	setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

	sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(m_port);
	if (bind(m_listen, (sockaddr*)&addr, sizeof(addr)) != 0)
	{
		err = "bind failed on port " + std::to_string(m_port);
		closesocket(m_listen);
		m_listen = INVALID_SOCKET;
		return false;
	}
	if (listen(m_listen, 16) != 0)
	{
		err = "listen failed";
		closesocket(m_listen);
		m_listen = INVALID_SOCKET;
		return false;
	}

	m_running = true;
	std::thread([this] { AcceptLoop(); }).detach();
	printf("[http] serving http://0.0.0.0:%u/  (www=%s, rec=%s)\n", (unsigned)m_port, m_wwwDir.c_str(), m_recDir.c_str());
	return true;
}

void HttpServer::Stop()
{
	m_running = false;
	if (m_listen != INVALID_SOCKET)
	{
		closesocket(m_listen);
		m_listen = INVALID_SOCKET;
	}
}

void HttpServer::AcceptLoop()
{
	while (m_running)
	{
		sockaddr_in peer;
		int len = sizeof(peer);
		SOCKET c = accept(m_listen, (sockaddr*)&peer, &len);
		if (c == INVALID_SOCKET)
		{
			if (!m_running) break;
			Sleep(50);
			continue;
		}
		std::thread([this, c] {
			HandleClient(c);
			closesocket(c);
		}).detach();
	}
}

void HttpServer::HandleClient(SOCKET s)
{
	// 收请求头（最多 16KB）
	std::string req;
	char buf[4096];
	while (req.size() < 16384)
	{
		int r = recv(s, buf, sizeof(buf), 0);
		if (r <= 0) return;
		req.append(buf, (size_t)r);
		size_t end = req.find("\r\n\r\n");
		if (end != std::string::npos) break;
	}
	size_t lineEnd = req.find("\r\n");
	if (lineEnd == std::string::npos) return;
	std::string line = req.substr(0, lineEnd);

	size_t sp1 = line.find(' ');
	size_t sp2 = line.find(' ', sp1 + 1);
	if (sp1 == std::string::npos || sp2 == std::string::npos) return;
	std::string method = line.substr(0, sp1);
	std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);

	// 取 Range 头（手机播放器拖进度依赖 206 分片响应）
	std::string range;
	std::string lower = req;
	for (size_t i = 0; i < lower.size(); ++i) lower[i] = (char)tolower((unsigned char)lower[i]);
	size_t rp = lower.find("\r\nrange:");
	if (rp != std::string::npos)
	{
		size_t vbeg = rp + 8;
		size_t vend = req.find("\r\n", vbeg);
		if (vend != std::string::npos) range = req.substr(vbeg, vend - vbeg);
	}

	bool headOnly = (method == "HEAD");
	HandleRequest(s, method, target, headOnly, range);
}

void HttpServer::ServeJson(SOCKET s, const std::string& body, bool headOnly)
{
	std::string h =
		"HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\n"
		"Cache-Control: no-store\r\nContent-Length: " + std::to_string(body.size()) + "\r\n"
		"Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n";
	SendAll(s, h.data(), h.size());
	if (!headOnly) SendAll(s, body.data(), body.size());
}

void HttpServer::HandleRequest(SOCKET s, const std::string& method, const std::string& targetIn, bool headOnly, const std::string& range)
{
	std::string target = targetIn;
	std::string query;
	size_t q = target.find('?');
	if (q != std::string::npos)
	{
		query = target.substr(q + 1);
		target = target.substr(0, q);
	}
	target = UrlDecode(target);
	if (!target.empty() && target[0] == '/') target.erase(0, 1);
	if (target.empty()) target = "index.html";

	if (method != "GET" && method != "HEAD" && method != "POST")
	{
		std::string h = "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		SendAll(s, h.data(), h.size());
		return;
	}

	// ---- API ----
	if (target.compare(0, 4, "api/") == 0)
	{
		if (target == "api/recordings") { ServeJson(s, RecordingsJson(), headOnly); return; }
		if (target == "api/status") { ServeJson(s, StatusJson(), headOnly); return; }
		if (target == "api/record")
		{
			bool on = true;
			size_t p = query.find("on=");
			if (p != std::string::npos) on = (query[p + 3] != '0');
			if (m_setRecordFn) m_setRecordFn(on);
			std::string body = std::string("{\"ok\":true,\"recording\":") + (on ? "true" : "false") + "}";
			ServeJson(s, body, headOnly);
			return;
		}
		ServeJson(s, "{\"ok\":false}", headOnly);
		return;
	}

	// ---- 录像回放 ----
	if (target.compare(0, 4, "rec/") == 0)
	{
		std::string rel = target.substr(4);
		if (!IsSafeRelPath(rel))
		{
			std::string h = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
			SendAll(s, h.data(), h.size());
			return;
		}
		ServeFile(s, m_recDir + "\\" + rel, MimeOf(rel), headOnly, range);
		return;
	}

	// ---- 静态文件（含 HLS 分片）----
	if (!IsSafeRelPath(target))
	{
		std::string h = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		SendAll(s, h.data(), h.size());
		return;
	}
	ServeFile(s, m_wwwDir + "\\" + target, MimeOf(target), headOnly, range);
}

void HttpServer::ServeFile(SOCKET s, const std::string& fullPath, const std::string& ctype, bool headOnly, const std::string& range)
{
	FILE* fp = NULL;
	if (fopen_s(&fp, fullPath.c_str(), "rb") != 0 || fp == NULL)
	{
		std::string body = "404 not found: " + fullPath;
		std::string h = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: "
			+ std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
		SendAll(s, h.data(), h.size());
		if (!headOnly) SendAll(s, body.data(), body.size());
		return;
	}

	_fseeki64(fp, 0, SEEK_END);
	long long size = _ftelli64(fp);
	_fseeki64(fp, 0, SEEK_SET);

	long long start = 0, end = size > 0 ? size - 1 : 0;
	int code = 200;
	const char* status = "OK";

	// 解析 Range: bytes=a-b / bytes=a- / bytes=-n（手机播放器拖进度必用）
	size_t rp = range.find("bytes=");
	if (rp != std::string::npos)
	{
		std::string r = range.substr(rp + 6);
		size_t dash = r.find('-');
		if (dash != std::string::npos)
		{
			std::string a = r.substr(0, dash);
			std::string b = r.substr(dash + 1);
			if (!a.empty())
			{
				start = _atoi64(a.c_str());
				end = b.empty() ? size - 1 : _atoi64(b.c_str());
			}
			else if (!b.empty())
			{
				long long suffix = _atoi64(b.c_str());
				start = size > suffix ? size - suffix : 0;
				end = size - 1;
			}
			if (start < 0) start = 0;
			if (end >= size) end = size - 1;
			if (start > end || start >= size)
			{
				fclose(fp);
				std::string h = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" + std::to_string(size)
					+ "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
				SendAll(s, h.data(), h.size());
				return;
			}
			code = 206;
			status = "Partial Content";
		}
	}

	long long len = (size == 0) ? 0 : (end - start + 1);

	std::string head = "HTTP/1.1 " + std::to_string(code) + " " + status + "\r\n";
	head += "Content-Type: " + ctype + "\r\n";
	head += "Content-Length: " + std::to_string(len) + "\r\n";
	head += "Accept-Ranges: bytes\r\n";
	if (code == 206)
		head += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(size) + "\r\n";
	head += "Cache-Control: no-cache\r\n";
	head += "Access-Control-Allow-Origin: *\r\n";
	head += "Connection: close\r\n\r\n";
	SendAll(s, head.data(), head.size());

	if (!headOnly && len > 0)
	{
		_fseeki64(fp, start, SEEK_SET);
		std::vector<char> buf(64 * 1024);
		long long remain = len;
		while (remain > 0)
		{
			size_t want = (size_t)(remain > (long long)buf.size() ? (long long)buf.size() : remain);
			size_t got = fread(buf.data(), 1, want, fp);
			if (got == 0) break;
			if (!SendAll(s, buf.data(), got)) break;
			remain -= (long long)got;
		}
	}
	fclose(fp);
}

std::string HttpServer::RecordingsJson()
{
	std::string json = "{\"ok\":true,\"recording\":";
	json += (m_getRecordFn && m_getRecordFn()) ? "true" : "false";
	json += ",\"items\":[";

	std::string pattern = m_recDir + "\\*.mp4";
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE)
	{
		bool first = true;
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
			// _small.mp4 是给飞书推送用的转码副本，不在列表里重复显示
			if (strstr(fd.cFileName, "_small.mp4") != NULL) continue;
			if (!first) json += ",";
			first = false;

			ULONGLONG size = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
			FILETIME ft = fd.ftLastWriteTime;
			SYSTEMTIME st;
			FileTimeToSystemTime(&ft, &st);
			// 本地时间
			SYSTEMTIME lt;
			FILETIME flt;
			SystemTimeToFileTime(&st, &flt);
			FileTimeToLocalFileTime(&flt, &flt);
			FileTimeToSystemTime(&flt, &lt);

			char name[512];
			snprintf(name, sizeof(name), "%s", fd.cFileName);
			char timebuf[32];
			snprintf(timebuf, sizeof(timebuf), "%04d-%02d-%02d %02d:%02d:%02d",
				lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute, lt.wSecond);

			char item[1024];
			snprintf(item, sizeof(item),
				"{\"name\":\"%s\",\"size\":%llu,\"time\":\"%s\"}", name, size, timebuf);
			json += item;
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	}
	json += "]}";
	return json;
}

std::string HttpServer::StatusJson()
{
	if (m_statusFn) return m_statusFn();
	return "{\"ok\":true}";
}
