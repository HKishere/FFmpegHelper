// FeishuAlerter.h : 把报警视频推送到飞书（通过 feishu_alert.py 走飞书开放平台 API）
//
// 为什么用脚本而不是在 C++ 里直接发：飞书上传要 multipart + token 刷新 + 错误码解析，
// 用 Python 写十几行就够了；C++ 侧只负责转码、拼参数、读回结果。
#pragma once

#include <stdint.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class FeishuAlerter
{
public:
	void Configure(const std::string& pythonExe, const std::string& scriptPath,
		const std::string& target, const std::string& ffmpegExe, int maxUploadMB);
	void SetEnabled(bool on) { m_enabled = on; }
	bool Enabled() const { return m_enabled; }

	// 异步发送：视频超限会先转码成小文件，再上传；上传被拒时自动降级为纯文本
	void Notify(const std::string& mp4Path, const std::string& text);
	void JoinAll();
	int64_t SentCount() const { return m_sent; }
	int64_t FailCount() const { return m_failed; }

private:
	void Worker(std::string mp4Path, std::string text);
	bool Transcode(const std::string& in, const std::string& out, int targetKbps, int width, int height);
	bool GrabCover(const std::string& in, const std::string& out);
	std::string RunScript(const std::string& to, const std::string& text,
		const std::string& video, const std::string& image);

	std::string m_python = "python";
	std::string m_script;
	std::string m_target;
	std::string m_ffmpeg = "ffmpeg";
	int m_maxUploadMB = 20;
	bool m_enabled = true;

	std::mutex m_mutex;
	std::vector<std::thread> m_threads;
	int64_t m_sent = 0;
	int64_t m_failed = 0;
};
