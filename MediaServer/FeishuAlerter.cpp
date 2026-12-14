// FeishuAlerter.cpp
#include "FeishuAlerter.h"

#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <vector>

static long long FileSizeOf(const std::string& path)
{
	WIN32_FILE_ATTRIBUTE_DATA fa;
	if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa)) return -1;
	return ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}

static std::string Quote(const std::string& s)
{
	return "\"" + s + "\"";
}

// 直接 CreateProcess，不经 cmd.exe：system() 在本机对带引号的路径会报
// "The filename, directory name, or volume label syntax is incorrect."
static int RunExe(const std::string& cmdline)
{
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;
	ZeroMemory(&si, sizeof(si));
	si.cb = sizeof(si);
	ZeroMemory(&pi, sizeof(pi));
	std::vector<char> buf(cmdline.begin(), cmdline.end());
	buf.push_back('\0');
	if (!CreateProcessA(NULL, buf.data(), NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
	{
		printf("[alert] CreateProcess failed: %lu\n", GetLastError());
		return -1;
	}
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return (int)code;
}

void FeishuAlerter::Configure(const std::string& pythonExe, const std::string& scriptPath,
	const std::string& target, const std::string& ffmpegExe, int maxUploadMB)
{
	m_python = pythonExe.empty() ? "python" : pythonExe;
	m_script = scriptPath;
	m_target = target;
	m_ffmpeg = ffmpegExe.empty() ? "ffmpeg" : ffmpegExe;
	if (maxUploadMB > 0) m_maxUploadMB = maxUploadMB;
}

static std::string JsonEscape(const std::string& in)
{
	std::string out;
	for (size_t i = 0; i < in.size(); ++i)
	{
		char c = in[i];
		switch (c)
		{
		case '\\': out += "\\\\"; break;
		case '"': out += "\\\""; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default: out += c;
		}
	}
	return out;
}

static std::string ReadWholeFile(const std::string& path)
{
	FILE* fp = NULL;
	if (fopen_s(&fp, path.c_str(), "rb") != 0 || fp == NULL) return "";
	std::string out;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) out.append(buf, n);
	fclose(fp);
	return out;
}

// 找到 python.exe 的完整路径（CreateProcess 不经 shell，需要真实路径）
static std::string ResolveExe(const std::string& name)
{
	char found[MAX_PATH];
	if (SearchPathA(NULL, name.c_str(), ".exe", MAX_PATH, found, NULL) > 0) return std::string(found);
	return name;
}

// 把请求写成 JSON 文件交给脚本（中文/emoji 与路径都不需要在命令行转义），
// 再读回脚本写出的结果文件。用 CreateProcess，不经 cmd.exe。
std::string FeishuAlerter::RunScript(const std::string& to, const std::string& text,
	const std::string& video, const std::string& image)
{
	static int s_seq = 0;
	char reqPath[MAX_PATH], resPath[MAX_PATH];
	GetTempPathA(MAX_PATH, reqPath);
	char stem[64];
	snprintf(stem, sizeof(stem), "feishu_req_%lu_%d", (unsigned long)GetCurrentProcessId(), ++s_seq);
	std::string tmpDir = reqPath;
	snprintf(reqPath, sizeof(reqPath), "%s%s.json", tmpDir.c_str(), stem);
	snprintf(resPath, sizeof(resPath), "%s%s.result.json", tmpDir.c_str(), stem);

	std::string json = "{\"to\":\"" + JsonEscape(to) + "\",\"to_type\":\"chat_id\",\"text\":\"" + JsonEscape(text) + "\"";
	if (!video.empty()) json += ",\"video\":\"" + JsonEscape(video) + "\"";
	if (!image.empty()) json += ",\"image\":\"" + JsonEscape(image) + "\"";
	json += ",\"result\":\"" + JsonEscape(resPath) + "\"}";

	FILE* fp = NULL;
	if (fopen_s(&fp, reqPath, "wb") != 0 || fp == NULL) return "{\"ok\":false,\"error\":\"cannot write request\"}";
	fwrite(json.data(), 1, json.size(), fp);
	fclose(fp);
	DeleteFileA(resPath);

	std::string cmd = Quote(ResolveExe(m_python)) + " " + Quote(m_script) + " --request " + Quote(reqPath);
	int rc = RunExe(cmd);
	std::string out = ReadWholeFile(resPath);
	DeleteFileA(reqPath);
	DeleteFileA(resPath);
	if (out.empty())
	{
		char buf[128];
		snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"script rc=%d, no result file\"}", rc);
		return std::string(buf);
	}
	return out;
}

bool FeishuAlerter::Transcode(const std::string& in, const std::string& out, int targetKbps, int width, int height)
{
	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
		"\x22%s\x22 -hide_banner -v error -y -i \x22%s\x22 -an -c:v libx264 -preset veryfast "
		"-b:v %dk -maxrate %dk -bufsize %dk -vf scale=%d:%d -movflags +faststart \x22%s\x22",
		m_ffmpeg.c_str(), in.c_str(), targetKbps, (int)(targetKbps * 1.3), targetKbps * 2,
		width, height, out.c_str());
	printf("[alert] transcoding: %s\n", cmd);
	int rc = RunExe(cmd);
	if (rc != 0)
	{
		printf("[alert] transcode failed (rc=%d)\n", rc);
		return false;
	}
	return FileSizeOf(out) > 0;
}

bool FeishuAlerter::GrabCover(const std::string& in, const std::string& out)
{
	char cmd[1024];
	snprintf(cmd, sizeof(cmd),
		"\x22%s\x22 -hide_banner -v error -y -ss 1 -i \x22%s\x22 -frames:v 1 -q:v 3 \x22%s\x22",
		m_ffmpeg.c_str(), in.c_str(), out.c_str());
	return RunExe(cmd) == 0 && FileSizeOf(out) > 0;
}

void FeishuAlerter::Notify(const std::string& mp4Path, const std::string& text)
{
	if (!m_enabled) return;
	std::lock_guard<std::mutex> lk(m_mutex);
	m_threads.emplace_back(&FeishuAlerter::Worker, this, mp4Path, text);
}

void FeishuAlerter::Worker(std::string mp4Path, std::string text)
{
	std::string sendPath = mp4Path;
	std::string cover;
	std::string base = mp4Path;
	size_t dot = base.find_last_of('.');
	if (dot != std::string::npos) base = base.substr(0, dot);

	long long size = FileSizeOf(mp4Path);
	printf("[alert] event file %s (%.1f MB)\n", mp4Path.c_str(), size / 1048576.0);

	// 超过飞书上传上限就先压一个小版本（手机上看足够清楚）
	if (size > (long long)m_maxUploadMB * 1024 * 1024)
	{
		std::string small = base + "_small.mp4";
		if (Transcode(mp4Path, small, 1200, 960, 544)) sendPath = small;
	}
	if (GrabCover(mp4Path, base + "_cover.jpg")) cover = base + "_cover.jpg";

	printf("[alert] sending to feishu (video=%.1f MB, cover=%s)\n",
		FileSizeOf(sendPath) / 1048576.0, cover.empty() ? "no" : "yes");
	std::string out = RunScript(m_target, text, sendPath, cover);
	printf("[alert] feishu: %s\n", out.c_str());

	// 脚本里文字消息是最后一步：出现 "send_text": 0 就说明文字已送达
	bool textSent = out.find("\"send_text\": 0") != std::string::npos;
	bool mediaSent = out.find("\"send_media\": 0") != std::string::npos ||
		out.find("\"send_file\": 0") != std::string::npos;
	bool ok = textSent;

	if (!textSent)
	{
		// 连文字都没发出去（token/网络问题）→ 再试一次纯文本，至少把事说清楚
		printf("[alert] feishu send failed, retrying text only\n");
		std::string txt = text + "\n视频保存在本机：" + mp4Path;
		std::string out2 = RunScript(m_target, txt, "", "");
		printf("[alert] feishu text retry: %s\n", out2.c_str());
		ok = out2.find("\"send_text\": 0") != std::string::npos;
	}
	else if (!mediaSent)
	{
		printf("[alert] video upload rejected (check Feishu app scope im:resource); text alert already sent, "
			"local file: %s\n", mp4Path.c_str());
	}

	std::lock_guard<std::mutex> lk(m_mutex);
	if (ok) ++m_sent; else ++m_failed;
}

void FeishuAlerter::JoinAll()
{
	std::vector<std::thread> threads;
	{
		std::lock_guard<std::mutex> lk(m_mutex);
		threads.swap(m_threads);
	}
	for (size_t i = 0; i < threads.size(); ++i)
		if (threads[i].joinable()) threads[i].join();
}
