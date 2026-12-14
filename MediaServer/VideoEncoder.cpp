// VideoEncoder.cpp : YUV420P -> H.264 编码
#include "VideoEncoder.h"

#include <stdio.h>
#include <string.h>

// 候选编码器：软编优先（x264 生成的码流最通用），其次系统/硬件编码器
static const char* kEncoderCandidates[] = {
	"libx264",		// 需要 GPL 版 ffmpeg 构建
	"libopenh264",	// 只需程序目录放 openh264-2.dll（BSD 许可，Cisco 提供），码率控制可靠
	"h264_mf",		// Windows Media Foundation，任何 Win8+ 机器都有
	"h264_nvenc",
	"h264_qsv",
	"h264_amf",
};

VideoEncoder::VideoEncoder()
{
}

VideoEncoder::~VideoEncoder()
{
	Close();
}

void VideoEncoder::Close()
{
	if (m_pkt) av_packet_free(&m_pkt);
	if (m_frame) av_frame_free(&m_frame);
	if (m_ctx) avcodec_free_context(&m_ctx);
}

void VideoEncoder::AppendAnnexB(const ByteBuf& nal, ByteBuf& out)
{
	const uint8_t sc[4] = { 0, 0, 0, 1 };
	out.insert(out.end(), sc, sc + 4);
	out.insert(out.end(), nal.begin(), nal.end());
}

bool VideoEncoder::Open(int width, int height, int fps, int bitrateKbps, std::string& err)
{
	Close();
	err.clear();
	if (width <= 0 || height <= 0) { err = "invalid video size"; return false; }
	if (fps <= 0 || fps > 120) fps = 25;

	for (size_t i = 0; i < sizeof(kEncoderCandidates) / sizeof(kEncoderCandidates[0]); ++i)
	{
		const AVCodec* codec = avcodec_find_encoder_by_name(kEncoderCandidates[i]);
		if (codec == NULL) continue;
		const bool isMf = (strcmp(codec->name, "h264_mf") == 0);

		AVCodecContext* ctx = avcodec_alloc_context3(codec);
		if (ctx == NULL) continue;

		ctx->width = width;
		ctx->height = height;
		// 摄像头常见奇数尺寸，H.264 要求偶数对齐
		ctx->width &= ~1;
		ctx->height &= ~1;
		ctx->time_base = AVRational{ 1, 90000 };
		ctx->framerate = AVRational{ fps, 1 };
		ctx->pix_fmt = AV_PIX_FMT_YUV420P;
		ctx->gop_size = fps;				// 1 秒一个关键帧：HLS 分片能按关键帧切，RTSP 新客户端等得更短
		ctx->max_b_frames = 0;				// 不要 B 帧：低延迟，且 HLS/RTSP 都简单
		ctx->bit_rate = bitrateKbps * 1000;
		ctx->rc_max_rate = ctx->bit_rate;
		ctx->rc_buffer_size = (int)(ctx->bit_rate * 2);
		ctx->thread_count = 1;				// 编码线程数固定，避免和采集线程抢核

		// High profile：Baseline 只有 CAVLC、没有 8x8 变换，同码率下画质明显更差
#ifdef AV_PROFILE_H264_HIGH
		ctx->profile = AV_PROFILE_H264_HIGH;
#else
		ctx->profile = FF_PROFILE_H264_HIGH;
#endif

		// 低延迟 + 画质相关的私有参数（各个编码器只认自己支持的，失败无妨）
		if (ctx->priv_data != NULL)
		{
			av_opt_set(ctx->priv_data, "preset", "veryfast", 0);	// libx264
			av_opt_set_int(ctx->priv_data, "allow_skip_frames", 0, 0);	// libopenh264：别丢帧换码率
			av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);	// libx264
			av_opt_set(ctx->priv_data, "scenario", "live_streaming", 0);	// h264_mf

			if (isMf && m_mfForceHw)
			{
				int rh = av_opt_set_int(ctx->priv_data, "hw_encoding", 1, 0);
				printf("[encoder] h264_mf hw_encoding=1 (%d)\n", rh);
			}
			if (isMf && !m_mfRateControl.empty())
			{
				// 注意：实测 h264_mf 一旦显式设置 CodecAPI 的码控模式，反而拿不到 bit_rate 指定的
				// 码率（720p 掉到 1.4Mbps，画面糊）；不设时它按 MF_MT_AVG_BITRATE 正常工作。
				// 所以默认不干预，只在用户用 --mf-rc 明确要求时才设置。
				int r1 = av_opt_set(ctx->priv_data, "rate_control", m_mfRateControl.c_str(), 0);
				printf("[encoder] h264_mf rate_control=%s (%d)\n", m_mfRateControl.c_str(), r1);
				if (m_mfQuality >= 0)
				{
					int r2 = av_opt_set_int(ctx->priv_data, "quality", m_mfQuality, 0);
					printf("[encoder] h264_mf quality=%d (%d)\n", m_mfQuality, r2);
				}
			}
		}

		int ret = avcodec_open2(ctx, codec, NULL);
		if (ret < 0)
		{
			char buf[256];
			av_strerror(ret, buf, sizeof(buf));
			printf("[encoder] open %s failed: %s\n", kEncoderCandidates[i], buf);
			avcodec_free_context(&ctx);
			continue;
		}

		m_ctx = ctx;
		m_width = ctx->width;
		m_height = ctx->height;
		m_fps = fps;
		m_codecName = codec->name;

		m_frame = av_frame_alloc();
		m_frame->format = AV_PIX_FMT_YUV420P;
		m_frame->width = m_width;
		m_frame->height = m_height;
		if (av_frame_get_buffer(m_frame, 32) < 0)
		{
			err = "av_frame_get_buffer failed";
			Close();
			return false;
		}
		m_pkt = av_packet_alloc();
		m_lastPts = 0;

		// 部分编码器（x264）此时就有 extradata，先取一次 SPS/PPS
		if (ctx->extradata != NULL && ctx->extradata_size > 0)
		{
			std::vector<ByteBufPtr> nals;
			h264::ParseExtradata(ctx->extradata, (size_t)ctx->extradata_size, nals);
			CaptureParameterSets(nals);
		}

		printf("[encoder] using %s, %dx%d @%dfps, %dkbps\n", m_codecName.c_str(), m_width, m_height, fps, bitrateKbps);
		return true;
	}

	err = "no usable H.264 encoder found (libx264/h264_mf/nvenc/qsv/amf)";
	return false;
}

void VideoEncoder::CaptureParameterSets(const std::vector<ByteBufPtr>& nals)
{
	for (size_t i = 0; i < nals.size(); ++i)
	{
		int t = h264::NalType(*nals[i]);
		if (t == 7 && m_sps.empty()) m_sps = *nals[i];
		else if (t == 8 && m_pps.empty()) m_pps = *nals[i];
	}
}

bool VideoEncoder::GetParameterSets(ByteBuf& sps, ByteBuf& pps)
{
	if (m_sps.empty() || m_pps.empty()) return false;
	sps = m_sps;
	pps = m_pps;
	return true;
}

bool VideoEncoder::EncodeFrame(const uint8_t* y, const uint8_t* u, const uint8_t* v,
	int strideY, int strideU, int strideV,
	double ptsSec, EncodedAccessUnit& out)
{
	if (m_ctx == NULL || m_frame == NULL) return false;

	if (av_frame_make_writable(m_frame) < 0) return false;

	// 逐行拷贝（源 stride 与编码器要求的对齐长度未必一致）
	for (int i = 0; i < m_height; ++i)
		memcpy(m_frame->data[0] + (size_t)i * m_frame->linesize[0], y + (size_t)i * strideY, (size_t)m_width);
	for (int i = 0; i < m_height / 2; ++i)
	{
		memcpy(m_frame->data[1] + (size_t)i * m_frame->linesize[1], u + (size_t)i * strideU, (size_t)m_width / 2);
		memcpy(m_frame->data[2] + (size_t)i * m_frame->linesize[2], v + (size_t)i * strideV, (size_t)m_width / 2);
	}

	// 时间戳：优先用墙钟（直播流时间轴必须跟真实时间一致），保证单调递增
	int64_t now90k = av_gettime_relative() * 9 / 100;
	if (now90k <= m_lastPts) now90k = m_lastPts + 90000 / m_fps;
	m_lastPts = now90k;
	m_frame->pts = now90k;

	int ret = avcodec_send_frame(m_ctx, m_frame);
	if (ret < 0) return false;

	bool got = false;
	while (true)
	{
		ret = avcodec_receive_packet(m_ctx, m_pkt);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
		if (ret < 0) return got;

		// 统一成 Annex-B
		out.annexb.clear();
		if (h264::IsAnnexB(m_pkt->data, (size_t)m_pkt->size))
			out.annexb.assign(m_pkt->data, m_pkt->data + m_pkt->size);
		else if (!h264::LengthPrefixedToAnnexB(m_pkt->data, (size_t)m_pkt->size, out.annexb))
		{
			av_packet_unref(m_pkt);
			continue;
		}

		out.nals.clear();
		h264::SplitAnnexB(out.annexb.data(), out.annexb.size(), out.nals);
		out.key = (m_pkt->flags & AV_PKT_FLAG_KEY) != 0;
		out.pts = m_pkt->pts;
		out.dts = m_pkt->dts;

		// 关键帧里通常带 SPS/PPS，顺手缓存，供 RTSP 的 SDP 与后加入的客户端使用
		CaptureParameterSets(out.nals);
		if (out.key && (m_sps.empty() || m_pps.empty()))
		{
			printf("[encoder] warning: key frame without SPS/PPS in band\n");
		}

		av_packet_unref(m_pkt);
		got = true;
		break;	// 目前只处理一个 AU/帧
	}
	(void)ptsSec;
	return got;
}
