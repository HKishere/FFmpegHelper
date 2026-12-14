// TestEXE : 从FFmpegHelper获取解码帧并通过SDL2显示
//
// 数据流:
//   [FFmpegHelper解码线程] av_read_frame -> avcodec解码 -> sws转RGB32
//        -> 按帧PTS调度显示时刻 -> FFmpegGetRGBFrame回调 -> TestEXE缓存最新一帧并推送REFRESH_EVENT
//   [TestEXE主线程] SDL_WaitEvent收到REFRESH_EVENT
//        -> 锁内直接把共享帧缓冲上传纹理 -> SDL_RenderCopy -> SDL_RenderPresent
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>
#include <vector>
#include <chrono>
#include <thread>
#include <condition_variable>
#include "../FFmpegHelper/FFmpegHelper.h"

extern "C"
{
#define SDL_MAIN_HANDLED	// console app owns its entry, avoid SDL main redefine
#include "SDL.h"
};

#pragma comment(lib, "FFmpegHelper.lib")
#pragma comment(lib, "SDL2.lib")
#pragma comment(lib, "winmm.lib")	// timeBeginPeriod

// 自定义事件：通知主线程刷新画面
#define REFRESH_EVENT  (SDL_USEREVENT + 1)

// 解码线程与主线程之间共享的“最新一帧”RGB32数据
static std::mutex g_frameMutex;
static std::vector<unsigned char> g_frameBuf;
static int g_frameW = 0;
static int g_frameH = 0;
static bool g_newFrame = false;
static long g_cbFrameCount = 0;

class DoCB : public FFmpegInterface
{
public:
	bool bFirstFrame = true;

	// YUV解码帧回调：本例直接显示RGB帧，此处留空
	virtual void FFmpegGetDecodecFrame(char* pData, int nHeight, int nWidth) override {}

	// RGB32帧回调（在FFmpegHelper的解码线程中被调用，DLL内部已按PTS控制好节奏）
	virtual void FFmpegGetRGBFrame(char* pData, int nHeight, int nWidth) override
	{
		size_t nSize = (size_t)nWidth * nHeight * 4;	// RGB32每像素4字节
		{
			std::lock_guard<std::mutex> lock(g_frameMutex);
			g_frameBuf.resize(nSize);
			memcpy(g_frameBuf.data(), pData, nSize);
			g_frameW = nWidth;
			g_frameH = nHeight;
			g_newFrame = true;
		}

		g_cbFrameCount++;
		if (bFirstFrame) {
			bFirstFrame = false;
			printf("callback: get first decoded frame %d x %d\n", nWidth, nHeight);
		}
		if (g_cbFrameCount % 100 == 0) {
			printf("callback: %ld frames decoded\n", g_cbFrameCount);
		}

		// 通知主线程刷新
		SDL_Event event;
		event.type = REFRESH_EVENT;
		SDL_PushEvent(&event);
	}
};

// ===== 取图（快照）模式 =====
// 用法: TestEXE.exe "<url或video=设备名>" <输出.bmp> [曝光预热毫秒数]
// 不创建窗口：解码线程把RGB32帧交给回调，主线程等预热时间到后取“最新一帧”存成BMP。
// 之所以取预热后的帧而不是第一帧：USB摄像头(AE/AGC)前若干帧常常是全黑的。

// 快照回调：只缓存最新一帧，不做任何SDL操作
class SnapshotCB : public FFmpegInterface
{
public:
	std::mutex mtx;
	std::condition_variable cv;
	std::vector<unsigned char> buf;	// 最新一帧RGB32
	int w = 0;
	int h = 0;
	long frames = 0;

	virtual void FFmpegGetDecodecFrame(char* pData, int nHeight, int nWidth) override {}

	virtual void FFmpegGetRGBFrame(char* pData, int nHeight, int nWidth) override
	{
		std::lock_guard<std::mutex> lock(mtx);
		size_t nSize = (size_t)nWidth * nHeight * 4;
		buf.resize(nSize);
		memcpy(buf.data(), pData, nSize);
		w = nWidth;
		h = nHeight;
		frames++;
		cv.notify_all();
	}

	// 等第一帧到达（最多timeoutMs），返回是否等到
	bool WaitFirstFrame(int timeoutMs)
	{
		std::unique_lock<std::mutex> lock(mtx);
		return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return frames > 0; });
	}
};

// 把RGB32（内存顺序 B,G,R,X）写成24位BMP（自底向上，每行4字节对齐）
static bool SaveRGB32ToBmp(const char* path, const unsigned char* rgb32, int w, int h)
{
	if (!path || !rgb32 || w <= 0 || h <= 0) return false;

	const int nRowBytes = w * 3;
	const int nPad = (4 - (nRowBytes % 4)) % 4;
	const int nStride = nRowBytes + nPad;
	const unsigned int nImageSize = (unsigned int)nStride * h;
	const unsigned int nFileSize = 54 + nImageSize;

	FILE* fp = NULL;
#ifdef _WIN32
	if (fopen_s(&fp, path, "wb") != 0) fp = NULL;	// SDL检查开启时fopen会被当成错误，用fopen_s
#else
	fp = fopen(path, "wb");
#endif
	if (!fp) return false;

	unsigned char fileHeader[14] = { 'B', 'M' };
	unsigned int tmp = 0;
	// bfSize / bfReserved1+2 / bfOffBits
	memcpy(fileHeader + 2, &nFileSize, 4);
	memset(fileHeader + 6, 0, 4);
	tmp = 54;
	memcpy(fileHeader + 10, &tmp, 4);
	fwrite(fileHeader, 1, 14, fp);

	unsigned char infoHeader[40];
	memset(infoHeader, 0, sizeof(infoHeader));
	tmp = 40; memcpy(infoHeader + 0, &tmp, 4);		// biSize
	tmp = (unsigned int)w; memcpy(infoHeader + 4, &tmp, 4);	// biWidth
	tmp = (unsigned int)h; memcpy(infoHeader + 8, &tmp, 4);	// biHeight（正数=自底向上）
	unsigned short tmpS = 1; memcpy(infoHeader + 12, &tmpS, 2);	// biPlanes
	tmpS = 24; memcpy(infoHeader + 14, &tmpS, 2);	// biBitCount
	tmp = nImageSize; memcpy(infoHeader + 20, &tmp, 4);	// biSizeImage
	tmp = 2835; memcpy(infoHeader + 24, &tmp, 4);	// biXPelsPerMeter
	memcpy(infoHeader + 28, &tmp, 4);			// biYPelsPerMeter
	fwrite(infoHeader, 1, 40, fp);

	std::vector<unsigned char> row(nStride, 0);
	for (int y = h - 1; y >= 0; y--)	// BMP自底向上
	{
		const unsigned char* src = rgb32 + (size_t)y * w * 4;
		for (int x = 0; x < w; x++)
		{
			row[x * 3 + 0] = src[x * 4 + 0];	// B
			row[x * 3 + 1] = src[x * 4 + 1];	// G
			row[x * 3 + 2] = src[x * 4 + 2];	// R
		}
		fwrite(row.data(), 1, nStride, fp);
	}
	fclose(fp);
	return true;
}

// 取图模式主流程：打开url/摄像头 -> 解码 -> 取预热后的最新一帧 -> 存BMP -> 退出
static int RunSnapshot(const char* url, const char* outPath, int warmupMs)
{
	FFmpegHelper* pHelper = CreateFFmpegHelper();
	if (pHelper == NULL) {
		printf("CreateFFmpegHelper failed\n");
		return -1;
	}

	if (!pHelper->SetURLOrFileName(const_cast<char*>(url))) {
		printf("URL too long: %s\n", url);
		delete pHelper;
		return -1;
	}

	int ret = pHelper->InitFFmpeg();
	if (ret != 0) {
		printf("InitFFmpeg error: %d, url: %s\n", ret, url);
		delete pHelper;
		return -1;
	}
	printf("url: %s, fps: %.2f\n", url, pHelper->GetFrameRate());

	SnapshotCB cb;
	pHelper->SetCallBack(&cb);
	pHelper->StartDecodec();

	if (!cb.WaitFirstFrame(5000)) {
		printf("no frame in 5s, abort\n");
		delete pHelper;
		return -1;
	}

	// 预热：让AE/AGC稳定，期间回调不断覆盖最新帧
	if (warmupMs > 0) {
		std::this_thread::sleep_for(std::chrono::milliseconds(warmupMs));
	}

	std::vector<unsigned char> frame;
	int w = 0, h = 0;
	long frames = 0;
	{
		std::lock_guard<std::mutex> lock(cb.mtx);
		frame = cb.buf;
		w = cb.w;
		h = cb.h;
		frames = cb.frames;
	}

	delete pHelper;	// 先停解码线程，再落盘

	if (frame.empty() || w <= 0 || h <= 0) {
		printf("no frame captured\n");
		return -1;
	}
	if (!SaveRGB32ToBmp(outPath, frame.data(), w, h)) {
		printf("save bmp failed: %s\n", outPath);
		return -1;
	}
	printf("snapshot saved: %s (%d x %d, %ld frames decoded)\n", outPath, w, h, frames);
	return 0;
}

int main(int argc, char* argv[])
{
	setvbuf(stdout, NULL, _IONBF, 0);	// 输出不缓冲，便于重定向时观察日志
	const char* url = (argc > 1) ? argv[1] : "202403262221.mp4";

	// 带输出文件参数时进入取图模式（摄像头可用 "video=设备名"，设备名先跑一遍不带参数的ListDevice查看）
	if (argc > 2) {
		int warmupMs = (argc > 3) ? atoi(argv[3]) : 500;
		return RunSnapshot(url, argv[2], warmupMs);
	}

	SDL_SetMainReady();
	if (SDL_Init(SDL_INIT_VIDEO)) {
		printf("Could not initialize SDL - %s\n", SDL_GetError());
		return -1;
	}

	// [1] 创建并初始化FFmpegHelper
	FFmpegHelper* pHelper = CreateFFmpegHelper();
	if (pHelper == NULL) {
		printf("CreateFFmpegHelper failed\n");
		SDL_Quit();
		return -1;
	}
	pHelper->ListDevice();

	if (!pHelper->SetURLOrFileName(const_cast<char*>(url))) {
		printf("URL too long: %s\n", url);
		delete pHelper;
		SDL_Quit();
		return -1;
	}
	int ret = pHelper->InitFFmpeg();
	if (ret != 0) {
		printf("InitFFmpeg error: %d, url: %s\n", ret, url);
		delete pHelper;
		SDL_Quit();
		return -1;
	}

	printf("url: %s, fps: %.2f\n", url, pHelper->GetFrameRate());

	DoCB cb;

	// [2] 创建SDL窗口与渲染器（纹理等拿到第一帧尺寸后再创建）
	int screen_w = 640, screen_h = 480;
	SDL_Window* screen = SDL_CreateWindow("FFmpegHelper + SDL2 Player",
		SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
		screen_w, screen_h, SDL_WINDOW_RESIZABLE);
	if (!screen) {
		printf("SDL: could not create window - %s\n", SDL_GetError());
		delete pHelper;
		SDL_Quit();
		return -1;
	}
	SDL_Renderer* sdlRenderer = SDL_CreateRenderer(screen, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
	if (!sdlRenderer) {
		sdlRenderer = SDL_CreateRenderer(screen, -1, 0);	// 硬件渲染不可用则退回软件渲染
	}
	if (!sdlRenderer) {
		printf("SDL: could not create renderer - %s\n", SDL_GetError());
		delete pHelper;
		SDL_DestroyWindow(screen);
		SDL_Quit();
		return -1;
	}
	SDL_RendererInfo ri;
	if (SDL_GetRendererInfo(sdlRenderer, &ri) == 0) {
		printf("renderer: %s\n", ri.name);
	}
	SDL_Texture* sdlTexture = NULL;
	int texW = 0, texH = 0;

	// [3] 注册回调并启动解码
	pHelper->SetCallBack(&cb);
	pHelper->StartDecodec();
	printf("decode started, waiting frames...\n");

	// [4] 主线程事件循环：收到REFRESH_EVENT就取最新帧并渲染
	SDL_Event event;
	SDL_Rect sdlRect;
	long nRenderCount = 0;
	bool bQuit = false;
	while (!bQuit) {
		SDL_WaitEvent(&event);

		if (event.type == REFRESH_EVENT) {
			bool bHasFrame = false;
			{
				std::lock_guard<std::mutex> lock(g_frameMutex);
				if (g_newFrame) {
					// 首帧或视频尺寸变化时（重）建纹理
					if (!sdlTexture || texW != g_frameW || texH != g_frameH) {
						if (sdlTexture) {
							SDL_DestroyTexture(sdlTexture);
						}
						// FFmpeg的RGB32在内存中的字节序与SDL_PIXELFORMAT_ARGB8888匹配
						sdlTexture = SDL_CreateTexture(sdlRenderer, SDL_PIXELFORMAT_ARGB8888,
							SDL_TEXTUREACCESS_STREAMING, g_frameW, g_frameH);
						if (!sdlTexture) {
							printf("SDL_CreateTexture failed - %s\n", SDL_GetError());
						}
						else {
							texW = g_frameW;
							texH = g_frameH;
							printf("create texture: %d x %d\n", texW, texH);
						}
					}
					// 锁内直接上传纹理，避免4K大帧再拷贝一份（回调线程短暂等待即可）
					if (sdlTexture && SDL_UpdateTexture(sdlTexture, NULL, g_frameBuf.data(), g_frameW * 4) != 0) {
						printf("SDL_UpdateTexture failed - %s\n", SDL_GetError());
					}
					g_newFrame = false;
					bHasFrame = (sdlTexture != NULL);
				}
			}
			if (!bHasFrame) {
				continue;
			}

			// 拉伸铺满窗口（窗口缩放时跟随）
			SDL_GetWindowSize(screen, &screen_w, &screen_h);
			sdlRect.x = 0;
			sdlRect.y = 0;
			sdlRect.w = screen_w;
			sdlRect.h = screen_h;

			SDL_RenderClear(sdlRenderer);
			SDL_RenderCopy(sdlRenderer, sdlTexture, NULL, &sdlRect);
			SDL_RenderPresent(sdlRenderer);

			nRenderCount++;
			if (nRenderCount % 100 == 0) {
				printf("render: %ld frames presented\n", nRenderCount);
			}
		}
		else if (event.type == SDL_QUIT) {
			bQuit = true;
		}
	}

	// [5] 释放：先停解码线程，再销毁SDL资源
	delete pHelper;
	if (sdlTexture) SDL_DestroyTexture(sdlTexture);
	SDL_DestroyRenderer(sdlRenderer);
	SDL_DestroyWindow(screen);
	SDL_Quit();
	printf("exit, rendered %ld frames, decoded %ld frames\n", nRenderCount, g_cbFrameCount);
	return 0;
}
