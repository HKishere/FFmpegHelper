// VideoEncoder.h : 把 FFmpegHelper 送来的 YUV420P 原始帧编码成 H.264（Annex-B）
#pragma once

#include <stdint.h>
#include <string>
#include <vector>

#include "H264Util.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
}

// 一个完整的编码后访问单元（Access Unit），Annex-B 形式，附带拆好的 NAL 列表
struct EncodedAccessUnit
{
	ByteBuf annexb;					// Annex-B（含起始码），给 mpegts/mp4 封装与调试落盘用
	std::vector<ByteBufPtr> nals;	// 拆好的 NAL（不含起始码），给 RTSP 用
	int64_t pts = 0;				// 90kHz 时间戳
	int64_t dts = 0;
	bool key = false;
};

class VideoEncoder
{
public:
	VideoEncoder();
	~VideoEncoder();

	// Media Foundation 编码器的画质调节（h264_mf 专用；x264 会忽略）
	void SetMfTuning(const std::string& rateControl, int quality, bool forceHw = false)
	{
		m_mfRateControl = rateControl;
		m_mfQuality = quality;
		m_mfForceHw = forceHw;
	}

	// 打开编码器：优先 libx264（软编，质量好），失败再试硬件/系统编码器
	bool Open(int width, int height, int fps, int bitrateKbps, std::string& err);
	void Close();
	bool IsOpen() const { return m_ctx != NULL; }

	// 编码一帧 YUV420P；ptsSec 为源帧时间戳（秒，可为 -1，此时用墙钟）
	bool EncodeFrame(const uint8_t* y, const uint8_t* u, const uint8_t* v,
		int strideY, int strideU, int strideV,
		double ptsSec, EncodedAccessUnit& out);

	// 当前已知的 SPS / PPS（打开编码器后即可用；部分编码器要等第一帧关键帧）
	bool GetParameterSets(ByteBuf& sps, ByteBuf& pps);

	int Width() const { return m_width; }
	int Height() const { return m_height; }
	const AVCodecContext* Ctx() const { return m_ctx; }
	const std::string& CodecName() const { return m_codecName; }

private:
	void CaptureParameterSets(const std::vector<ByteBufPtr>& nals);
	void AppendAnnexB(const ByteBuf& nal, ByteBuf& out);

	AVCodecContext* m_ctx = NULL;
	AVFrame* m_frame = NULL;
	AVPacket* m_pkt = NULL;
	int m_width = 0;
	int m_height = 0;
	int m_fps = 25;
	int64_t m_lastPts = 0;
	std::string m_codecName;
	ByteBuf m_sps;
	ByteBuf m_pps;
	std::string m_mfRateControl = "";	// 空=不干预（交给 MF 用 bit_rate 控制）；可选 quality / cbr / u_vbr
	int m_mfQuality = -1;						// <0 = 不设置
	bool m_mfForceHw = false;					// h264_mf: 强制硬件编码器
};
