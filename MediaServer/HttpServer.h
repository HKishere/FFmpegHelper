// HttpServer.h : 极简 HTTP 服务器（手机网页用）
//   /                  → www/index.html（手机播放页）
//   /hls/*.m3u8|*.ts   → HLS 直播分片
//   /rec/*.mp4         → 录像回放（支持 Range，手机可拖动进度）
//   /api/recordings    → 录像列表 JSON
//   /api/status        → 运行状态 JSON
//   /api/record?on=1|0 → 开关录像
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <functional>
#include <string>

class HttpServer
{
public:
	HttpServer(unsigned short port, std::string wwwDir, std::string recDir);
	~HttpServer();

	bool Start(std::string& err);
	void Stop();
	unsigned short Port() const { return m_port; }

	void SetStatusProvider(std::function<std::string()> fn) { m_statusFn = fn; }
	void SetRecordController(std::function<void(bool)> setFn, std::function<bool()> getFn)
	{
		m_setRecordFn = setFn;
		m_getRecordFn = getFn;
	}

private:
	void AcceptLoop();
	void HandleClient(SOCKET s);
	void HandleRequest(SOCKET s, const std::string& method, const std::string& target, bool headOnly, const std::string& range);
	void ServeFile(SOCKET s, const std::string& fullPath, const std::string& ctype, bool headOnly, const std::string& range);
	void ServeJson(SOCKET s, const std::string& body, bool headOnly);
	std::string RecordingsJson();
	std::string StatusJson();

	unsigned short m_port;
	std::string m_wwwDir;
	std::string m_recDir;
	SOCKET m_listen;
	volatile bool m_running;
	std::function<std::string()> m_statusFn;
	std::function<void(bool)> m_setRecordFn;
	std::function<bool()> m_getRecordFn;
};
