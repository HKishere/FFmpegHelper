// main.cpp : 摄像头 -> H.264 -> (RTSP / HLS / MP4 录像) 一体化流媒体服务器
//
// 数据流：
//   FFmpegHelper(采集+解码,YUV420P回调) -> VideoEncoder(libx264/h264_mf) -> EncodedAccessUnit
//        -> LiveHub  -> RTSP (live555, rtsp://ip:8554/cam)
//        -> HlsWriter -> <www>/hls/live.m3u8  (手机浏览器直接播放)
//        -> Mp4Recorder -> <rec>/rec_*.mp4     (手机浏览器点开回放)
//
// 用法:
//   MediaServer.exe [--camera "设备名"] [--index 0] [--size 1280x720] [--fps 30]
//                   [--bitrate 2500] [--rtsp 8554] [--http 8080] [--rec-sec 300] [--no-rec]
#include "HttpServer.h"			// 先包含 winsock2，再包含 live555
#include "LiveHub.h"
#include "RtspServerHost.h"
#include "StreamOutputs.h"
#include "VideoEncoder.h"
#include "MotionDetector.h"
#include "GridMotionDetector.h"
#include "EventRecorder.h"
#include "FeishuAlerter.h"

#include "../FFmpegHelper/FFmpegHelper.h"

#include <windows.h>
#include <iphlpapi.h>
#include <io.h>
#include <cstdio>
#include <direct.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

extern "C"
{
#include <libavdevice/avdevice.h>
#include <libavutil/avutil.h>
#include <libavutil/log.h>

// DirectShow 设备枚举（ffmpeg 4.4 的 dshow 没有实现 avdevice_list_input_sources）
#include <dshow.h>
#pragma comment(lib, "Strmiids.lib")
#pragma comment(lib, "Ole32.lib")
}

#pragma comment(lib, "FFmpegHelper.lib")
#pragma comment(lib, "Iphlpapi.lib")

struct Options
{
	std::string camera;
	int cameraIndex = 0;
	bool haveCamera = false;
	int width = 1280;
	int height = 720;
	int fps = 30;
	int bitrateKbps = 6000;
	int rtspPort = 8554;
	int httpPort = 8080;
	int recSeconds = 300;
	bool record = false;				// 需求1：默认不录像，网页点“录像”才录
	bool listOnly = false;

	// 画面变化检测（引擎：grid = 网格宏块占比，legacy = 旧的全局像素计数）
	bool motionEnable = true;
	int motionDiff = 20;				// 旧算法：亮度差阈值
	int motionPixels = 200;				// 旧算法：变化像素数阈值（只做 A/B 对比用）
	double motionInterval = 1.0;
	double motionCooldown = 0.0;			// 0 = 不按时间冷却，靠"事件解除"去抖

	// 网格化侦测（海康/大华式）
	int gridBlockDiff = 12;				// 块平均亮度差阈值
	double gridRatio = 8.0;				// 变化块占比阈值（%）
	double gridHold = 1.5;				// 持续时间确认（秒）
	double gridScene = 80.0;			// 整屏剧变豁免（%）
	double gridWarmup = 3.0;
	double gridRelease = 4.0;			// 事件解除阈值（%）：低于它才算恢复平静
	double gridReleaseSec = 3.0;		// 低于解除阈值持续多久算事件结束
	std::vector<std::string> gridMasks;	// "x0,y0,x1,y1" 网格坐标遮蔽区

	// 报警录像：内存里常驻 pre 秒，触发后再录 post 秒
	int alertPreSeconds = 5;
	int alertPostSeconds = 55;

	// 飞书推送
	bool feishuEnable = true;
	std::string feishuTarget = "";	// 为空则依次读 FEISHU_CHAT_ID 环境变量、feishu_config.json 的 chat_id
	std::string pythonExe = "python";
	std::string ffmpegExe;
	std::string feishuScript;
	std::string localIp = "127.0.0.1";
	std::string mfRateControl = "";		// 空=不干预码控（推荐）；可填 cbr / quality / u_vbr
	int mfQuality = -1;
	bool mfForceHw = false;
	int encWidth = 0;		// 编码输出尺寸（0=跟随采集尺寸）
	int encHeight = 0;
	std::string inputFormat = "mjpeg";	// dshow 像素格式偏好：mjpeg(高帧率高画质) / yuyv422(无压缩但 720p 只有 10fps)

	// 运行目录（由 exe 所在目录推导）
	std::string recDir;
	std::string wwwDir;
	std::string hlsDir;
	std::string hlsM3u8;
	std::string hlsSegPattern;
};

// ===== 日志落盘（tee）：printf 照常打到控制台，同时带时间戳写 logs\media_server_YYYYMMDD.log =====
#include <io.h>
#include <fcntl.h>

static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static HANDLE g_conOut = INVALID_HANDLE_VALUE;	// 直接打开 CONOUT$：只能写控制台设备，绝不可能回进管道
static int g_pipeRead = -1;

static void LogPump()
{
	char buf[4096];
	std::string pending;
	while (true)
	{
		int n = _read(g_pipeRead, buf, sizeof(buf));
		if (n <= 0) break;
		if (g_conOut != INVALID_HANDLE_VALUE)
		{
			DWORD wr = 0;
			WriteFile(g_conOut, buf, (DWORD)n, &wr, NULL);	// 控制台照常显示（CONOUT$ 失败则只写文件）
		}
		pending.append(buf, (size_t)n);
		size_t start = 0;
		for (;;)
		{
			size_t nl = pending.find('\n', start);
			if (nl == std::string::npos) break;
			SYSTEMTIME st;
			GetLocalTime(&st);
			char ts[32];
			snprintf(ts, sizeof(ts), "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
			std::string line = pending.substr(start, nl - start + 1);
			if (line == "\n" || line == "\r\n") line = "\n";	// 空行不加时间戳
			std::string out = (line == "\n") ? line : (std::string(ts) + line);
			if (g_logFile != INVALID_HANDLE_VALUE)
			{
				DWORD wr = 0;
				WriteFile(g_logFile, out.data(), (DWORD)out.size(), &wr, NULL);
			}
			start = nl + 1;
		}
		if (start > 0) pending.erase(0, start);
	}
}

static void InitLogging()
{
	char exePath[MAX_PATH] = { 0 };
	GetModuleFileNameA(NULL, exePath, sizeof(exePath));
	std::string exeFull(exePath);
	size_t slash = exeFull.find_last_of("\\/");
	std::string exeDir = (slash == std::string::npos) ? std::string(".") : exeFull.substr(0, slash);
	std::string dir = exeDir + "\\logs";
	CreateDirectoryA(dir.c_str(), NULL);
	SYSTEMTIME st;
	GetLocalTime(&st);
	char name[96];
	snprintf(name, sizeof(name), "%s\\media_server_%04d%02d%02d.log", dir.c_str(), st.wYear, st.wMonth, st.wDay);
	// 简单轮转：超过 20MB 就把旧文件挪成 .bak（只留一份）
	WIN32_FILE_ATTRIBUTE_DATA fa;
	if (GetFileAttributesExA(name, GetFileExInfoStandard, &fa) &&
		(((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) > 20LL * 1024 * 1024)
	{
		std::string bak = std::string(name) + ".bak";
		MoveFileExA(name, bak.c_str(), MOVEFILE_REPLACE_EXISTING);
	}
	g_logFile = CreateFileA(name, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (g_logFile != INVALID_HANDLE_VALUE)
	{
		char head[128];
		int n = snprintf(head, sizeof(head), "\r\n===== start %04d-%02d-%02d %02d:%02d:%02d =====\r\n",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
		DWORD wr = 0;
		WriteFile(g_logFile, head, (DWORD)n, &wr, NULL);
	}
	// 回显句柄用 CONOUT$ 而不是 GetStdHandle(STD_OUTPUT_HANDLE)：
	// 后台/重定向运行时原 stdout 句柄可能是管道，往它回写会和 _pipe 读端形成回环（日志 200MB+ 膨胀）
	g_conOut = CreateFileA("CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
		OPEN_EXISTING, 0, NULL);
	int pfd[2];
	if (_pipe(pfd, 8192, _O_BINARY) == 0)
	{
		g_pipeRead = pfd[0];
		_dup2(pfd[1], 1);
		_dup2(pfd[1], 2);
		setvbuf(stdout, NULL, _IONBF, 0);
		setvbuf(stderr, NULL, _IONBF, 0);
		std::thread(LogPump).detach();
	}
}

static char g_watch = 0;
static LiveHub* g_hub = NULL;
static FFmpegHelper* g_helper = NULL;

static BOOL WINAPI ConsoleCtrlHandler(DWORD /*type*/)
{
	if (g_hub != NULL) g_hub->postQuit();
	return TRUE;
}

// 从简单的 JSON 配置文件里取一个字符串字段（"key": "value"），不引入 JSON 库
static std::string ReadJsonStringField(const std::string& path, const std::string& key)
{
	FILE* f = fopen(path.c_str(), "rb");
	if (f == NULL) return "";
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz <= 0 || sz > 1024 * 1024) { fclose(f); return ""; }
	fseek(f, 0, SEEK_SET);
	std::string text((size_t)sz, '\0');
	fread(&text[0], 1, (size_t)sz, f);
	fclose(f);

	std::string pat = "\"" + key + "\"";
	size_t pos = text.find(pat);
	if (pos == std::string::npos) return "";
	pos = text.find(':', pos + pat.size());
	if (pos == std::string::npos) return "";
	pos = text.find('"', pos + 1);
	if (pos == std::string::npos) return "";
	std::string out;
	for (size_t i = pos + 1; i < text.size(); ++i)
	{
		char ch = text[i];
		if (ch == '\\' && i + 1 < text.size()) { out += text[++i]; continue; }
		if (ch == '"') break;
		if (ch != '\r' && ch != '\n') out += ch;
	}
	return out;
}

// 打印时脱敏（日志/截图里不出现完整 chat_id）
static std::string MaskId(const std::string& s)
{
	if (s.size() <= 10) return "***";
	return s.substr(0, 6) + "..." + s.substr(s.size() - 4);
}

static std::string ExeDir()
{
	char buf[MAX_PATH];
	GetModuleFileNameA(NULL, buf, sizeof(buf));
	std::string p(buf);
	size_t pos = p.find_last_of("\\/");
	return (pos == std::string::npos) ? std::string(".") : p.substr(0, pos);
}

static void MkDir(const std::string& path)
{
	_mkdir(path.c_str());
}

static void CleanDir(const std::string& dir, const char* suffix)
{
	std::string pattern = dir + "\\*" + suffix;
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) return;
	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
		std::string f = dir + "\\" + fd.cFileName;
		DeleteFileA(f.c_str());
	} while (FindNextFileA(h, &fd));
	FindClose(h);
}

// 用 DirectShow 枚举视频设备的 FriendlyName（与 ffmpeg 的 "video=<名字>" 对应）
static std::vector<std::string> EnumVideoDevices()
{
	std::vector<std::string> names;
	HRESULT hrInit = CoInitializeEx(NULL, COINIT_MULTITHREADED);	// 已初始化时会返回 S_FALSE 或 RPC_E_CHANGED_MODE

	ICreateDevEnum* devEnum = NULL;
	if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, NULL, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(&devEnum))) || devEnum == NULL)
	{
		if (SUCCEEDED(hrInit)) CoUninitialize();
		return names;
	}

	IEnumMoniker* enumMoniker = NULL;
	if (devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMoniker, 0) == S_OK && enumMoniker != NULL)
	{
		IMoniker* moniker = NULL;
		while (enumMoniker->Next(1, &moniker, NULL) == S_OK)
		{
			IPropertyBag* bag = NULL;
			if (SUCCEEDED(moniker->BindToStorage(0, 0, IID_PPV_ARGS(&bag))) && bag != NULL)
			{
				VARIANT v;
				VariantInit(&v);
				if (SUCCEEDED(bag->Read(L"FriendlyName", &v, 0)) && v.vt == VT_BSTR)
				{
					char buf[512] = { 0 };
					WideCharToMultiByte(CP_UTF8, 0, v.bstrVal, -1, buf, sizeof(buf) - 1, NULL, NULL);
					names.push_back(buf);
				}
				VariantClear(&v);
				bag->Release();
			}
			moniker->Release();
		}
		enumMoniker->Release();
	}
	devEnum->Release();
	if (SUCCEEDED(hrInit)) CoUninitialize();
	return names;
}

// 返回指定序号的摄像头设备名（序号越界时用第一个）
static std::string PickCamera(const Options& opt)
{
	std::vector<std::string> devices = EnumVideoDevices();
	if (devices.empty())
	{
		printf("[camera] 没找到任何摄像头设备（检查 USB 摄像头是否插好/驱动是否正常）\n");
		return "";
	}
	printf("[camera] found %u video device(s):\n", (unsigned)devices.size());
	for (size_t i = 0; i < devices.size(); ++i)
		printf("   [%u] %s\n", (unsigned)i, devices[i].c_str());

	if (opt.cameraIndex >= 0 && (size_t)opt.cameraIndex < devices.size())
		return devices[opt.cameraIndex];
	return devices[0];
}

// 取本机局域网 IP（跳过回环/虚拟网卡，优先 192.168/10/172 段，方便手机访问）
static std::string LocalIp()
{
	IP_ADAPTER_ADDRESSES* addrs = NULL;
	ULONG size = 16 * 1024;
	std::string best;
	for (int attempt = 0; attempt < 3; ++attempt)
	{
		addrs = (IP_ADAPTER_ADDRESSES*)malloc(size);
		ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
			NULL, addrs, &size);
		if (ret == ERROR_SUCCESS) break;
		free(addrs);
		addrs = NULL;
		if (ret != ERROR_BUFFER_OVERFLOW) break;
	}

	if (addrs != NULL)
	{
		for (IP_ADAPTER_ADDRESSES* a = addrs; a != NULL; a = a->Next)
		{
			if (a->OperStatus != IfOperStatusUp) continue;
			if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;
			std::string desc;
			if (a->Description != NULL)
			{
				// 宽字符简单转窄字符，只用于关键字过滤
				char tmp[512] = { 0 };
				WideCharToMultiByte(CP_ACP, 0, a->Description, -1, tmp, sizeof(tmp) - 1, NULL, NULL);
				desc = tmp;
			}
			std::string low = desc;
			for (size_t i = 0; i < low.size(); ++i) low[i] = (char)tolower((unsigned char)low[i]);
			if (low.find("virtualbox") != std::string::npos || low.find("vmware") != std::string::npos ||
				low.find("hyper-v") != std::string::npos || low.find("loopback") != std::string::npos ||
				low.find("vethernet") != std::string::npos || low.find("tap-") != std::string::npos)
				continue;

			for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u != NULL; u = u->Next)
			{
				if (u->Address.lpSockaddr == NULL || u->Address.lpSockaddr->sa_family != AF_INET) continue;
				sockaddr_in* sa = (sockaddr_in*)u->Address.lpSockaddr;
				char buf[64];
				inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf));
				std::string ip(buf);
				if (ip.compare(0, 4, "127.") == 0 || ip.compare(0, 8, "169.254.") == 0) continue;
				if (ip.compare(0, 8, "192.168.") == 0) { best = ip; break; }
				if (best.empty()) best = ip;
			}
			if (!best.empty() && best.compare(0, 8, "192.168.") == 0) break;
		}
		free(addrs);
	}

	if (!best.empty()) return best;

	// 退回简单方式
	char host[256];
	if (gethostname(host, sizeof(host)) != 0) return "127.0.0.1";
	addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	if (getaddrinfo(host, NULL, &hints, &res) != 0 || res == NULL) return "127.0.0.1";
	std::string ip = "127.0.0.1";
	for (addrinfo* p = res; p != NULL; p = p->ai_next)
	{
		sockaddr_in* sa = (sockaddr_in*)p->ai_addr;
		char buf[64];
		inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf));
		std::string s(buf);
		if (s.compare(0, 4, "127.") != 0) { ip = s; break; }
	}
	freeaddrinfo(res);
	return ip;
}

// 采集帧 -> 编码 -> 分发（FFmpegHelper 的 YUV 回调里执行，属于采集线程）
class CapturePipeline : public FFmpegYUVInterface
{
public:
	CapturePipeline(LiveHub& hub, RtspServerHost& rtsp, FeishuAlerter& alerter, const Options& opt)
		: m_hub(hub), m_rtsp(rtsp), m_alerter(alerter), m_opt(opt)
	{
		m_motion.Configure(opt.motionDiff, opt.motionPixels, opt.motionInterval, opt.motionCooldown);
		m_motion.SetEnabled(opt.motionEnable);
		m_grid.Configure(opt.gridBlockDiff, opt.gridRatio, opt.gridHold, opt.motionCooldown,
			opt.gridWarmup, opt.gridScene, opt.gridRelease, opt.gridReleaseSec);
		m_grid.SetEnabled(opt.motionEnable);
		for (size_t i = 0; i < opt.gridMasks.size(); ++i)
		{
			int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
			if (sscanf_s(opt.gridMasks[i].c_str(), "%d,%d,%d,%d", &x0, &y0, &x1, &y1) == 4)
			{
				m_grid.AddMaskRect(x0, y0, x1, y1);
				printf("[motion] mask grid rect %d,%d - %d,%d\n", x0, y0, x1, y1);
			}
		}
	}

	~CapturePipeline()
	{
		Stop();
	}

	void Stop()
	{
		m_hls.Close();
		m_rec.CloseCurrent();
		m_event.Close();
		m_enc.Close();
	}

	void FFmpegGetYUVFrame(const char* pY, const char* pU, const char* pV,
		int nStrideY, int nStrideU, int nStrideV,
		int nWidth, int nHeight, double dPtsSec) override
	{
		if (m_failed) return;

		if (!m_enc.IsOpen())
		{
			std::string err;
			m_enc.SetMfTuning(m_opt.mfRateControl, m_opt.mfQuality, m_opt.mfForceHw);
			if (!m_enc.Open(nWidth, nHeight, m_opt.fps, m_opt.bitrateKbps, err))
			{
				printf("[fatal] encoder open failed: %s\n", err.c_str());
				m_failed = true;
				return;
			}
			m_rec.Configure(m_opt.recDir, m_opt.recSeconds, m_enc.Ctx());
			m_rec.SetEnabled(m_opt.record);
			m_event.Configure(m_opt.recDir, m_opt.alertPreSeconds, m_opt.alertPostSeconds, m_enc.Ctx());
			m_event.SetOnComplete([this](const std::string& path) { OnEventReady(path); });
			StartRtspIfPossible();
		}

		EncodedAccessUnit au;
		if (!m_enc.EncodeFrame((const uint8_t*)pY, (const uint8_t*)pU, (const uint8_t*)pV,
			nStrideY, nStrideU, nStrideV, dPtsSec, au))
		{
			return;
		}

		ByteBuf sps, pps;
		if (m_enc.GetParameterSets(sps, pps))
		{
			if (!m_psReady)
			{
				m_hub.setParameterSets(sps, pps);
				m_psReady = true;
				printf("[stream] SPS=%u bytes, PPS=%u bytes\n", (unsigned)sps.size(), (unsigned)pps.size());
				// HLS 切片要等参数集就绪（mpegts 需要 SPS/PPS 才能写出可解码的分片）
				if (!m_hls.IsOpen() && !m_hls.Open(m_opt.hlsM3u8, m_opt.hlsSegPattern, m_enc.Ctx(), sps, pps, 1, m_hlsErr))
					printf("[hls] open failed: %s\n", m_hlsErr.c_str());
				StartRtspIfPossible();
			}
		}

		// 0) 画面变化检测：网格宏块占比（海康式）负责判定，旧的像素计数只做 A/B 对比
		const int64_t nowMs = NowMs();
		m_motion.OnFrame((const uint8_t*)pY, nStrideY, nWidth, nHeight, nowMs);	// 仅统计
		if (m_grid.OnFrame((const uint8_t*)pY, nStrideY, nWidth, nHeight, nowMs))
		{
			m_lastAlertChanged = m_motion.LastChangedPixels();
			m_lastAlertRatio = m_grid.RatioPercent();
			printf("[motion] ALERT: %.1f%% blocks changed (%d/%d, threshold %.1f%%), starting event recording\n",
				m_lastAlertRatio, m_grid.BlocksChanged(), m_grid.BlocksTotal(), m_grid.RatioThreshold());
			if (!m_event.Trigger())
				printf("[motion] event recording skipped (buffer not ready)\n");
		}

		// 1) RTSP 分发
		m_hub.onAccessUnit(au.nals, au.key);

		// 2) HLS 直播切片
		m_hls.Write(au);

		// 3) 手动录像（网页点“录像”才写）
		m_rec.Write(au);

		// 4) 报警录像：常驻 5 秒缓冲，触发后写满 60 秒
		m_event.Push(au);

		// 统计
		m_frames.fetch_add(1);
		m_bytes.fetch_add(au.annexb.size());
		if (au.key) m_keyFrames.fetch_add(1);
	}

	int LastChangedPixels() const { return m_motion.LastChangedPixels(); }
	GridMotionDetector& Grid() { return m_grid; }
	double LastAlertRatio() const { return m_lastAlertRatio; }
	int64_t MotionAlerts() const { return m_grid.Alerts(); }
	bool MotionCooldown() const { return m_grid.InCooldown(NowMs()); }
	int64_t EventRecordings() const { return m_event.CompletedCount(); }
	size_t AlertBufferSeconds() const { return m_event.RingSecondsBuffered(); }
	bool AlertRecording() const { return m_event.IsRecording(); }

	uint64_t Frames() const { return m_frames.load(); }
	uint64_t Bytes() const { return m_bytes.load(); }
	uint64_t KeyFrames() const { return m_keyFrames.load(); }
	VideoEncoder& Encoder() { return m_enc; }
	Mp4Recorder& Recorder() { return m_rec; }
	bool Failed() const { return m_failed; }
	const std::string& HlsError() const { return m_hlsErr; }

private:
	static int64_t NowMs()
	{
		return (int64_t)GetTickCount64();
	}

	// 一个 60 秒报警视频写完了：拼一段说明，异步发飞书
	void OnEventReady(const std::string& path)
	{
		char when[64];
		SYSTEMTIME st;
		GetLocalTime(&st);
		snprintf(when, sizeof(when), "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

		char text[1600];
		snprintf(text, sizeof(text),
			"\xF0\x9F\x9A\xA8 画面变化报警\n"
			"时间：%s\n"
			"画面变化：%.1f%% 宏块（%d/%d，阈值 %.1f%%，持续 %.1f 秒确认）\n"
			"视频：前 %d 秒 + 后 %d 秒\n"
			"实时画面：http://%s:%d/\n"
			"RTSP：rtsp://%s:%d/cam\n"
			"本机文件：%s",
			when, m_lastAlertRatio, m_grid.BlocksChanged(), m_grid.BlocksTotal(),
			m_grid.RatioThreshold(), m_opt.gridHold,
			m_opt.alertPreSeconds, m_opt.alertPostSeconds,
			m_opt.localIp.c_str(), m_opt.httpPort,
			m_opt.localIp.c_str(), m_opt.rtspPort,
			path.c_str());

		if (m_opt.feishuEnable)
			m_alerter.Notify(path, text);
	}

	void StartRtspIfPossible()
	{
		if (m_rtspRequested) return;
		m_rtspRequested = true;
		m_hub.postToLoop([this]() {
			std::string err;
			if (!m_rtsp.Start(m_hub, (unsigned short)m_opt.rtspPort, "cam", err))
				printf("[rtsp] start failed: %s\n", err.c_str());
		});
	}

	LiveHub& m_hub;
	RtspServerHost& m_rtsp;
	FeishuAlerter& m_alerter;
	Options m_opt;
	VideoEncoder m_enc;
	HlsWriter m_hls;
	Mp4Recorder m_rec;
	MotionDetector m_motion;			// 旧算法，仅用于 A/B 对比展示
	GridMotionDetector m_grid;			// 新引擎：决定是否报警
	EventRecorder m_event;
	std::string m_hlsErr;
	std::atomic<uint64_t> m_frames{ 0 };
	std::atomic<uint64_t> m_bytes{ 0 };
	std::atomic<uint64_t> m_keyFrames{ 0 };
	bool m_failed = false;
	bool m_psReady = false;
	bool m_rtspRequested = false;
	int m_lastAlertChanged = 0;
	double m_lastAlertRatio = 0.0;
};

static void ParseArgs(int argc, char** argv, Options& opt)
{
	for (int i = 1; i < argc; ++i)
	{
		std::string a = argv[i];
		auto next = [&](const char* def) -> std::string {
			if (i + 1 < argc) return argv[++i];
			return def;
		};
		if (a == "--camera") { opt.camera = next(""); opt.haveCamera = true; }
		else if (a == "--index") { opt.cameraIndex = atoi(next("0").c_str()); }
		else if (a == "--size")
		{
			std::string s = next("1280x720");
			size_t x = s.find('x');
			if (x != std::string::npos)
			{
				opt.width = atoi(s.substr(0, x).c_str());
				opt.height = atoi(s.substr(x + 1).c_str());
			}
		}
		else if (a == "--fps") { opt.fps = atoi(next("30").c_str()); }
		else if (a == "--bitrate") { opt.bitrateKbps = atoi(next("6000").c_str()); }
		else if (a == "--rtsp") { opt.rtspPort = atoi(next("8554").c_str()); }
		else if (a == "--http") { opt.httpPort = atoi(next("8080").c_str()); }
		else if (a == "--rec-sec") { opt.recSeconds = atoi(next("300").c_str()); }
		else if (a == "--no-rec") { opt.record = false; }
		else if (a == "--list") { opt.listOnly = true; }
		else if (a == "--mf-rc") { opt.mfRateControl = next("cbr"); }
		else if (a == "--mf-q") { opt.mfQuality = atoi(next("95").c_str()); }
		else if (a == "--input-format") { opt.inputFormat = next("mjpeg"); }
		else if (a == "--raw-input") { opt.inputFormat.clear(); }
		else if (a == "--encode-size")
		{
			std::string v = next("");
			size_t x = v.find('x');
			if (x != std::string::npos)
			{
				opt.encWidth = atoi(v.substr(0, x).c_str());
				opt.encHeight = atoi(v.substr(x + 1).c_str());
			}
		}
		else if (a == "--mf-hw") { opt.mfForceHw = true; }
		else if (a == "--record") { opt.record = true; }
		else if (a == "--no-motion") { opt.motionEnable = false; }
		else if (a == "--motion-diff") { opt.motionDiff = atoi(next("20").c_str()); }
		else if (a == "--motion-pixels") { opt.motionPixels = atoi(next("200").c_str()); }
		else if (a == "--motion-interval") { opt.motionInterval = atof(next("1.0").c_str()); }
		else if (a == "--motion-cooldown") { opt.motionCooldown = atof(next("60").c_str()); }
		else if (a == "--grid-diff") { opt.gridBlockDiff = atoi(next("12").c_str()); }
		else if (a == "--grid-ratio") { opt.gridRatio = atof(next("8").c_str()); }
		else if (a == "--grid-hold") { opt.gridHold = atof(next("1.5").c_str()); }
		else if (a == "--grid-scene") { opt.gridScene = atof(next("80").c_str()); }
		else if (a == "--grid-mask") { opt.gridMasks.push_back(next("")); }
		else if (a == "--grid-release") { opt.gridRelease = atof(next("4").c_str()); }
		else if (a == "--grid-release-sec") { opt.gridReleaseSec = atof(next("3").c_str()); }
		else if (a == "--alert-pre") { opt.alertPreSeconds = atoi(next("5").c_str()); }
		else if (a == "--alert-post") { opt.alertPostSeconds = atoi(next("55").c_str()); }
		else if (a == "--feishu-to") { opt.feishuTarget = next(""); }
		else if (a == "--no-feishu") { opt.feishuEnable = false; }
		else if (a == "--python") { opt.pythonExe = next("python"); }
		else if (a == "--help" || a == "-h")
		{
			printf("usage: MediaServer.exe [--camera name] [--index N] [--size WxH] [--fps N]\n"
				"                     [--bitrate kbps] [--rtsp port] [--http port]\n"
				"                     [--record] [--rec-sec seconds]\n"
				"  画面变化报警:\n"
				"                     [--motion-diff 20] [--motion-pixels 200] [--motion-interval 1.0]\n"
				"                     [--motion-cooldown 60] [--no-motion]\n"
				"                     [--alert-pre 5] [--alert-post 55]\n"
				"  飞书推送:\n"
				"                     [--feishu-to chat_id] [--no-feishu] [--python python]\n"
				"                      (未传 --feishu-to 时读 FEISHU_CHAT_ID 或 exe 同目录 feishu_config.json 的 chat_id)\n");
			exit(0);
		}
	}
}

int main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	SetConsoleOutputCP(CP_UTF8);
	InitLogging();
	// 单实例：两个 MediaServer 同时写同一份日志文件会互相覆盖/乱码，且抢端口
	HANDLE hInst = CreateMutexA(NULL, TRUE, "Local\\MediaServer_SingleInstance");
	if (hInst != NULL && GetLastError() == ERROR_ALREADY_EXISTS)
	{
		printf("[fatal] 已有一个 MediaServer 在运行，本次退出（单实例保护）\n");
		return 1;
	}
	static std::mutex g_logMutex;
	av_log_set_callback([](void* avcl, int level, const char* fmt, va_list vl) {
		if (level > AV_LOG_ERROR) return;
		if (fmt != NULL && strstr(fmt, "failed to delete old segment") != NULL) return;	// hls 清理旧分片的噪声
		std::lock_guard<std::mutex> lk(g_logMutex);
		char buf[1024];
		vsnprintf(buf, sizeof(buf), fmt, vl);
		fputs(buf, stdout);		// 统一走 stdout：stdout/stderr 各自持锁，并发写同一管道会字节交错导致日志乱码
	});
	av_log_set_level(AV_LOG_ERROR);

	Options opt;
	ParseArgs(argc, argv, opt);

	if (opt.listOnly)
	{
		PickCamera(opt);
		return 0;
	}

	std::string exeDir = ExeDir();
	opt.recDir = exeDir + "\\rec";
	opt.wwwDir = exeDir + "\\www";
	opt.hlsDir = opt.wwwDir + "\\hls";
	opt.hlsM3u8 = opt.hlsDir + "\\live.m3u8";
	opt.hlsSegPattern = opt.hlsDir + "\\seg%05d.ts";

	opt.ffmpegExe = exeDir + "\\ffmpeg.exe";
	opt.feishuScript = exeDir + "\\feishu_alert.py";

	// 飞书接收目标优先级：--feishu-to > 环境变量 FEISHU_CHAT_ID > exe 同目录 feishu_config.json 的 chat_id
	if (opt.feishuEnable && opt.feishuTarget.empty())
	{
		const char* envTo = getenv("FEISHU_CHAT_ID");
		if (envTo != NULL && *envTo != 0) opt.feishuTarget = envTo;
	}
	if (opt.feishuEnable && opt.feishuTarget.empty())
	{
		const std::string cfgPath = exeDir + "\\feishu_config.json";
		opt.feishuTarget = ReadJsonStringField(cfgPath, "chat_id");
		if (opt.feishuTarget.empty())
			printf("[alert] %s 未找到 chat_id（或文件不存在）\n", cfgPath.c_str());
	}
	if (opt.feishuEnable && opt.feishuTarget.empty())
	{
		printf("[alert] 未配置飞书接收目标（--feishu-to / FEISHU_CHAT_ID / feishu_config.json）→ 飞书推送关闭\n");
		opt.feishuEnable = false;
	}

	MkDir(opt.recDir);
	MkDir(opt.wwwDir);
	MkDir(opt.hlsDir);
	CleanDir(opt.hlsDir, ".ts");		// 清掉上次运行的遗留分片，避免客户端看到旧画面
	CleanDir(opt.hlsDir, ".m3u8");
	CleanDir(opt.hlsDir, ".tmp");

	// live555：单线程事件循环，所有 Medium 都在这条线程里创建/销毁
	TaskScheduler* scheduler = BasicTaskScheduler::createNew();
	UsageEnvironment* env = BasicUsageEnvironment::createNew(*scheduler);
	OutPacketBuffer::maxSize = 2 * 1024 * 1024;		// 720p/1080p 关键帧可能超过默认 150KB

	LiveHub* hub = new LiveHub(*env);
	g_hub = hub;
	hub->setQuitHandler([]() { g_watch = 1; });

	RtspServerHost rtsp;

	FeishuAlerter alerter;
	alerter.SetEnabled(opt.feishuEnable);
	alerter.Configure(opt.pythonExe, opt.feishuScript, opt.feishuTarget, opt.ffmpegExe, 20);

	CapturePipeline pipeline(*hub, rtsp, alerter, opt);

	// HTTP 服务器（手机页面 + HLS + 录像回放）
	HttpServer http((unsigned short)opt.httpPort, opt.wwwDir, opt.recDir);
	auto startTime = std::chrono::steady_clock::now();
	http.SetStatusProvider([&]() -> std::string {
		double up = std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
		uint64_t frames = pipeline.Frames();
		double kbps = up > 0.5 ? (pipeline.Bytes() * 8.0 / 1000.0 / up) : 0.0;
		char buf[1024];
		snprintf(buf, sizeof(buf),
			"{\"ok\":true,\"encoder\":\"%s\",\"size\":\"%dx%d\",\"fps\":%.1f,\"bitrate_kbps\":%.0f,"
			"\"frames\":%llu,\"keyframes\":%llu,\"uptime\":%.0f,\"recording\":%s,\"rtsp\":\"%s\","
			"\"motion\":{\"engine\":\"grid\",\"enabled\":%s,\"state\":\"%s\","
			"\"blocks_changed\":%d,\"blocks_total\":%d,\"ratio_pct\":%.1f,\"ratio_threshold\":%.1f,"
			"\"active\":%s,\"block_diff\":%d,\"hold_sec\":%.1f,\"scene_pct\":%.1f,\"scene_skips\":%lld,"
			"\"alerts\":%lld,\"cooldown\":%s,\"buffer_sec\":%d,\"recording\":%s,\"saved\":%lld,"
			"\"legacy\":{\"changed\":%d,\"threshold\":%d}}}",
			pipeline.Encoder().CodecName().c_str(),
			pipeline.Encoder().Width(), pipeline.Encoder().Height(),
			up > 0.5 ? frames / up : 0.0, kbps,
			(unsigned long long)frames, (unsigned long long)pipeline.KeyFrames(), up,
			pipeline.Recorder().Enabled() ? "true" : "false",
			rtsp.url().c_str(),
			opt.motionEnable ? "true" : "false",
			pipeline.Grid().StateText((int64_t)GetTickCount64()),
			pipeline.Grid().BlocksChanged(), pipeline.Grid().BlocksTotal(), pipeline.Grid().RatioPercent(),
			pipeline.Grid().RatioThreshold(), pipeline.Grid().Active() ? "true" : "false",
			pipeline.Grid().BlockDiffThreshold(), opt.gridHold, opt.gridScene,
			(long long)pipeline.Grid().SceneSkips(),
			(long long)pipeline.MotionAlerts(), pipeline.MotionCooldown() ? "true" : "false",
			(int)pipeline.AlertBufferSeconds(), pipeline.AlertRecording() ? "true" : "false",
			(long long)pipeline.EventRecordings(),
			pipeline.LastChangedPixels(), opt.motionPixels);
		return std::string(buf);
	});
	http.SetRecordController(
		[&](bool on) { pipeline.Recorder().SetEnabled(on); },
		[&]() { return pipeline.Recorder().Enabled(); });

	std::string err;
	if (!http.Start(err))
	{
		printf("[fatal] http server: %s\n", err.c_str());
		return 1;
	}

	// 摄像头
	std::string camName = opt.haveCamera ? opt.camera : PickCamera(opt);
	if (camName.empty())
	{
		printf("[fatal] no camera found (use --camera \"device name\" or --index N)\n");
		return 1;
	}
	// 设备名 → dshow 的 "video=<名字>"；带扩展名的路径当文件源（便于拿录像做回归测试）
	std::string url = camName;
	if (url.compare(0, 6, "video=") != 0 && url.find('.') == std::string::npos)
		url = "video=" + camName;
	printf("[camera] opening %s\n", url.c_str());

	FFmpegHelper* helper = CreateFFmpegHelper();
	g_helper = helper;
	helper->SetURLOrFileName((char*)url.c_str());
	char sizeStr[64];
	snprintf(sizeStr, sizeof(sizeStr), "%dx%d", opt.width, opt.height);
	char fpsStr[16];
	snprintf(fpsStr, sizeof(fpsStr), "%d", opt.fps);
	helper->AddInputOption("video_size", sizeStr);
	helper->AddInputOption("framerate", fpsStr);
	if (!opt.inputFormat.empty())
		helper->AddInputOption("vcodec", opt.inputFormat.c_str());	// 摄像头像素格式：mjpeg 才能 720p@30
	helper->AddInputOption("rtbufsize", "256M");	// USB 摄像头缓冲，太小会直接丢帧

	int ret = helper->InitFFmpeg();
	if (ret != 0)
	{
		// 设备可能不支持所请求的分辨率/帧率，退回驱动默认参数再试一次
		printf("[camera] open with %s@%s failed (%d), retry with device defaults...\n", sizeStr, fpsStr, ret);
		delete helper;
		helper = CreateFFmpegHelper();
		g_helper = helper;
		helper->SetURLOrFileName((char*)url.c_str());
		helper->AddInputOption("rtbufsize", "256M");
		ret = helper->InitFFmpeg();
		if (ret != 0)
		{
			printf("[fatal] InitFFmpeg failed: %d (相机被占用? 设备名不对?)\n", ret);
			return 1;
		}
	}
	printf("[camera] %s  fps=%.2f\n", camName.c_str(), helper->GetFrameRate());

	if (opt.encWidth > 0 && opt.encHeight > 0)
	{
		helper->SetOutputSize(opt.encWidth, opt.encHeight);
		printf("[camera] encode size: %dx%d (经 sws 缩放)\n", opt.encWidth, opt.encHeight);
	}
	helper->SetYUVCallBack(&pipeline);
	helper->StartDecodec();

	SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

	std::string ip = LocalIp();
	opt.localIp = ip;
	printf("\n================ 服务已启动 ================\n");
	printf("  手机网页直播:  http://%s:%d/          (HLS, 2~4 秒延迟)\n", ip.c_str(), opt.httpPort);
	printf("  手机网页录像:  http://%s:%d/          (页面下方列表可回放)\n", ip.c_str(), opt.httpPort);
	printf("  RTSP 直播流 :  rtsp://%s:%d/cam      (VLC/PotPlayer/ffplay)\n", ip.c_str(), opt.rtspPort);
	printf("  ffplay 测试 :  ffplay -fflags nobuffer -flags low_delay rtsp://%s:%d/cam\n", ip.c_str(), opt.rtspPort);
	printf("  画面变化检测:  网格宏块 %dx%d，块差>%d 视为变化；占比>%.1f%% 持续 %.1f 秒才报警；"
		"回落到<%.1f%% 持续 %.1f 秒算事件结束（之后可再报）；整屏剧变>%.0f%% 豁免%s\n",
		GridMotionDetector::kCols, GridMotionDetector::kRows, opt.gridBlockDiff, opt.gridRatio,
		opt.gridHold, opt.gridRelease, opt.gridReleaseSec, opt.gridScene,
		opt.gridMasks.empty() ? "" : " [含遮蔽区]");
	printf("  旧算法(仅对比):  %s\n", opt.motionEnable
		? (std::string("每 ") + std::to_string(opt.motionInterval) + " 秒比对，|ΔY|>" + std::to_string(opt.motionDiff)
			+ " 的像素超过 " + std::to_string(opt.motionPixels) + " 个即报警（冷却 "
			+ std::to_string((int)opt.motionCooldown) + " 秒）").c_str()
		: "已关闭");
	printf("  报警录像:      内存常驻 %d 秒 + 报警后 %d 秒 → %s\\alert_*.mp4\n",
		opt.alertPreSeconds, opt.alertPostSeconds, opt.recDir.c_str());
	printf("  飞书推送:      %s\n", opt.feishuEnable ? MaskId(opt.feishuTarget).c_str() : "已关闭");
	printf("============================================\n\n");

	env->taskScheduler().doEventLoop(&g_watch);

	// ---- 收尾：先停采集（join 解码线程），再关 RTSP/HTTP ----
	printf("\n[exit] stopping...\n");
	if (helper != NULL)
	{
		delete helper;
		helper = NULL;
		g_helper = NULL;
	}
	pipeline.Stop();
	alerter.JoinAll();			// 等正在发送的报警消息发完
	http.Stop();
	rtsp.Stop();
	g_hub = NULL;
	delete hub;
	env->reclaim();
	delete scheduler;
	printf("[exit] done\n");
	return 0;
}
