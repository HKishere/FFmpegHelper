// 下列 ifdef 块是创建使从 DLL 导出更简单的
// 宏的标准方法。此 DLL 中的所有文件都是用命令行上定义的 FFMPEGHELPER_EXPORTS
// 符号编译的。在使用此 DLL 的
#pragma once
#ifdef _WIN32
#ifdef FFMPEGHELPER_EXPORTS
#define FFMPEGHELPER_API __declspec(dllexport)
#else
#define FFMPEGHELPER_API __declspec(dllimport)
#endif
#else
#define FFMPEGHELPER_API
#endif
// 任何项目上不应定义此符号。这样，源文件中包含此文件的任何其他项目都会将
// FFMPEGHELPER_API 函数视为是从 DLL 导入的，而此 DLL 则将用此宏定义的
// 符号视为是被导出的。


#include <thread>
#include <condition_variable>

#define FH_NAME_MAX_LEN 256

struct FFMPEGHELPER_API FFmpegInterface {
	virtual void FFmpegGetDecodecFrame(char* pData, int nHeight, int nWidth);
	virtual void FFmpegGetRGBFrame(char* pData, int nHeight, int nWidth);
};

// 原始帧（YUV420P 三平面）回调接口，供编码/推流使用，避免 RGB 转换带来的额外开销
struct FFMPEGHELPER_API FFmpegYUVInterface {
	virtual ~FFmpegYUVInterface() {}
	// pY/pU/pV 为平面首地址，nStrideX 为各平面行字节数；dPtsSec 为该帧时间戳（秒，无时间戳时为 -1）
	virtual void FFmpegGetYUVFrame(const char* pY, const char* pU, const char* pV,
		int nStrideY, int nStrideU, int nStrideV,
		int nWidth, int nHeight, double dPtsSec) {}
};

// 此类是从 dll 导出的
class FFMPEGHELPER_API FFmpegHelper {
public:

	// 虚析构：上层delete基类指针时才能正确进入DLL内部析构，停止解码线程并释放资源
	virtual ~FFmpegHelper() {}

	virtual bool SetURLOrFileName(char* pUrl) = 0;

	virtual int InitFFmpeg() = 0;

	virtual int StartDecode() = 0;

	virtual void SetCallBack(FFmpegInterface* p) = 0;

	virtual void StartDecodec() = 0;

	virtual void DecdecThread() = 0;

	virtual double GetFrameRate() = 0;

	virtual void ListDevice() = 0;

	// ===== 以下接口为流媒体服务新增，追加在末尾，保证已有调用方的虚表顺序不变 =====

	// 追加 avformat 打开输入时的选项（如 "video_size"="1280x720"、"framerate"="30"、
	// 采集格式 "vcodec"="mjpeg"）。必须在 InitFFmpeg 之前调用。
	virtual void AddInputOption(const char* key, const char* value) = 0;

	// 设置 YUV420P 原始帧回调。设置后解码线程不再转 RGB32，而是转 YUV420P 交给编码器
	virtual void SetYUVCallBack(FFmpegYUVInterface* p) = 0;

	virtual int GetVideoWidth() = 0;

	virtual int GetVideoHeight() = 0;

	// 当前输入是否为采集设备（摄像头），用于区分直播源与文件源
	virtual bool IsDeviceSource() = 0;

	// 指定交给回调/编码器的输出尺寸（内部用 sws 缩放，0 或负数表示保持源尺寸）。
	// 编码器码率有限时缩小输出尺寸比直接压大图更清晰。必须在 StartDecodec 之前调用。
	virtual void SetOutputSize(int nWidth, int nHeight) = 0;

};

FFMPEGHELPER_API FFmpegHelper* CreateFFmpegHelper();
