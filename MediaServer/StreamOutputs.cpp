// StreamOutputs.cpp : HLS 直播切片 + MP4 分段录像
#include "StreamOutputs.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <windows.h>

// ============================ HlsWriter ============================

HlsWriter::HlsWriter()
	: m_ctx(NULL), m_stream(NULL)
{
}

HlsWriter::~HlsWriter()
{
	Close();
}

bool HlsWriter::Open(const std::string& m3u8Path, const std::string& segPattern,
	const AVCodecContext* enc, const ByteBuf& sps, const ByteBuf& pps,
	int segmentSeconds, std::string& err)
{
	Close();
	if (enc == NULL) { err = "encoder not ready"; return false; }
	if (segmentSeconds <= 0) segmentSeconds = 1;

	int ret = avformat_alloc_output_context2(&m_ctx, NULL, "hls", m3u8Path.c_str());
	if (ret < 0 || m_ctx == NULL)
	{
		err = "avformat_alloc_output_context2(hls) failed";
		return false;
	}

	m_stream = avformat_new_stream(m_ctx, NULL);
	if (m_stream == NULL) { err = "avformat_new_stream failed"; Close(); return false; }
	if (avcodec_parameters_from_context(m_stream->codecpar, enc) < 0)
	{
		err = "avcodec_parameters_from_context failed";
		Close();
		return false;
	}
	m_stream->time_base = AVRational{ 1, 90000 };
	m_stream->avg_frame_rate = enc->framerate;

	// avcC 形式的 extradata，mpegts 封装器会自己转成 Annex-B 参数集
	ByteBuf avcc = h264::BuildAvcC(sps, pps);
	if (!avcc.empty())
	{
		av_freep(&m_stream->codecpar->extradata);
		m_stream->codecpar->extradata = (uint8_t*)av_mallocz(avcc.size() + AV_INPUT_BUFFER_PADDING_SIZE);
		memcpy(m_stream->codecpar->extradata, avcc.data(), avcc.size());
		m_stream->codecpar->extradata_size = (int)avcc.size();
	}

	AVDictionary* opts = NULL;
	av_dict_set(&opts, "hls_time", std::to_string(segmentSeconds).c_str(), 0);
	av_dict_set(&opts, "hls_list_size", "6", 0);					// 只保留最近 6 个分片
	av_dict_set(&opts, "hls_flags", "delete_segments+omit_endlist+independent_segments", 0);
	av_dict_set(&opts, "hls_segment_filename", segPattern.c_str(), 0);
	av_dict_set(&opts, "hls_segment_type", "mpegts", 0);
	av_dict_set(&opts, "mpegts_flags", "resend_headers", 0);
	av_dict_set(&opts, "hls_init_time", std::to_string(segmentSeconds).c_str(), 0);

	// hls 封装器是 AVFMT_NOFILE：它自己写 .tmp 再 rename。这里绝不能先 avio_open，
	// 否则 Windows 上 rename 会因为目标文件被占用而失败，播放列表永远是 0 字节。
	if (!(m_ctx->oformat->flags & AVFMT_NOFILE))
	{
		ret = avio_open(&m_ctx->pb, m3u8Path.c_str(), AVIO_FLAG_WRITE);
		if (ret < 0)
		{
			char buf[128]; av_strerror(ret, buf, sizeof(buf));
			err = std::string("avio_open failed: ") + buf + " path=" + m3u8Path;
			Close();
			return false;
		}
	}

	ret = avformat_write_header(m_ctx, &opts);
	av_dict_free(&opts);
	if (ret < 0)
	{
		char buf[128]; av_strerror(ret, buf, sizeof(buf));
		err = std::string("avformat_write_header(hls) failed: ") + buf;
		Close();
		return false;
	}

	printf("[hls] writing %s (%s)\n", m3u8Path.c_str(), segPattern.c_str());
	return true;
}

void HlsWriter::Write(const EncodedAccessUnit& au)
{
	if (m_ctx == NULL || m_stream == NULL) return;

	AVPacket* pkt = av_packet_alloc();
	if (pkt == NULL) return;
	if (av_new_packet(pkt, (int)au.annexb.size()) < 0) { av_packet_free(&pkt); return; }
	memcpy(pkt->data, au.annexb.data(), au.annexb.size());
	pkt->pts = au.pts;
	pkt->dts = au.dts;
	pkt->stream_index = m_stream->index;
	if (au.key) pkt->flags |= AV_PKT_FLAG_KEY;

	av_packet_rescale_ts(pkt, AVRational{ 1, 90000 }, m_stream->time_base);
	if (av_interleaved_write_frame(m_ctx, pkt) < 0)
	{
		// 写失败一般是磁盘/权限问题，不要影响主流程
	}
	av_packet_free(&pkt);
}

void HlsWriter::Close()
{
	if (m_ctx != NULL)
	{
		if (m_ctx->pb != NULL)
		{
			av_write_trailer(m_ctx);
			avio_closep(&m_ctx->pb);
		}
		avformat_free_context(m_ctx);
		m_ctx = NULL;
		m_stream = NULL;
	}
}

// ============================ Mp4Recorder ============================

Mp4Recorder::Mp4Recorder()
	: m_segmentSeconds(300), m_enc(NULL), m_enabled(false),
	  m_ctx(NULL), m_stream(NULL), m_segStartPts(0), m_seq(0)
{
}

Mp4Recorder::~Mp4Recorder()
{
	CloseCurrent();
}

void Mp4Recorder::Configure(const std::string& dir, int segmentSeconds, const AVCodecContext* enc)
{
	m_dir = dir;
	m_segmentSeconds = segmentSeconds > 0 ? segmentSeconds : 300;
	m_enc = enc;
	// 未写完的 mp4 没有 moov，播放器打不开；先写到 .tmp 子目录，收尾后再移进 rec/，
	// 这样网页列表里只会出现能正常播放的完整录像
	m_tmpDir = dir + "\\.tmp";
	CreateDirectoryA(m_tmpDir.c_str(), NULL);

	// 上次若被强杀，会残留没写 moov 的残片，启动时清掉
	std::string pattern = m_tmpDir + "\\*.mp4";
	WIN32_FIND_DATAA fd;
	HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
			DeleteFileA((m_tmpDir + "\\" + fd.cFileName).c_str());
		} while (FindNextFileA(hFind, &fd));
		FindClose(hFind);
	}
}

void Mp4Recorder::SetEnabled(bool b)
{
	m_enabled = b;
	if (!b) CloseCurrent();
	printf("[rec] %s\n", b ? "enabled" : "disabled");
}

void Mp4Recorder::UpdateParameterSets(const std::vector<ByteBufPtr>& nals)
{
	for (size_t i = 0; i < nals.size(); ++i)
	{
		int t = h264::NalType(*nals[i]);
		if (t == 7 && m_sps.empty()) m_sps = *nals[i];
		else if (t == 8 && m_pps.empty()) m_pps = *nals[i];
	}
}

void Mp4Recorder::FillCodecParams(AVStream* st)
{
	avcodec_parameters_from_context(st->codecpar, m_enc);
	ByteBuf avcc = h264::BuildAvcC(m_sps, m_pps);
	if (!avcc.empty())
	{
		av_freep(&st->codecpar->extradata);
		st->codecpar->extradata = (uint8_t*)av_mallocz(avcc.size() + AV_INPUT_BUFFER_PADDING_SIZE);
		memcpy(st->codecpar->extradata, avcc.data(), avcc.size());
		st->codecpar->extradata_size = (int)avcc.size();
	}
	st->time_base = AVRational{ 1, 90000 };
	st->avg_frame_rate = m_enc->framerate;
}

bool Mp4Recorder::OpenSegment()
{
	if (m_enc == NULL || m_sps.empty() || m_pps.empty()) return false;

	SYSTEMTIME st;
	GetLocalTime(&st);
	char base[128];
	snprintf(base, sizeof(base), "rec_%04d%02d%02d_%02d%02d%02d_%03d.mp4",
		st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, m_seq++);
	m_finalFile = m_dir + "\\" + base;
	std::string name = (m_tmpDir.empty() ? m_dir : m_tmpDir) + "\\" + base;
	m_currentFile = name;

	if (avformat_alloc_output_context2(&m_ctx, NULL, "mp4", name.c_str()) < 0 || m_ctx == NULL)
	{
		m_ctx = NULL;
		return false;
	}
	m_stream = avformat_new_stream(m_ctx, NULL);
	if (m_stream == NULL) { CloseCurrent(); return false; }
	FillCodecParams(m_stream);

	if (avio_open(&m_ctx->pb, name.c_str(), AVIO_FLAG_WRITE) < 0)
	{
		printf("[rec] cannot create %s\n", name.c_str());
		CloseCurrent();
		return false;
	}

	AVDictionary* opts = NULL;
	// faststart：写完把 moov 挪到文件头，手机浏览器不必下完整段就能起播/拖动
	av_dict_set(&opts, "movflags", "+faststart", 0);
	int ret = avformat_write_header(m_ctx, &opts);
	av_dict_free(&opts);
	if (ret < 0)
	{
		printf("[rec] write_header failed (%d)\n", ret);
		CloseCurrent();
		return false;
	}
	printf("[rec] start segment: %s\n", name.c_str());
	return true;
}

void Mp4Recorder::Write(const EncodedAccessUnit& au)
{
	UpdateParameterSets(au.nals);

	if (!m_enabled)
	{
		if (m_ctx != NULL) CloseCurrent();
		return;
	}

	// 到点且当前帧是关键帧 → 切新文件（保证每段都能独立播放）
	if (m_ctx != NULL && au.key && (au.pts - m_segStartPts) >= (int64_t)m_segmentSeconds * 90000)
	{
		CloseCurrent();
	}

	if (m_ctx == NULL)
	{
		if (!au.key) return;			// 等关键帧再开新段
		if (!OpenSegment()) return;
		m_segStartPts = au.pts;
	}

	ByteBuf avcc = h264::NalsToLengthPrefixed(au.nals, true);
	if (avcc.empty()) return;

	AVPacket* pkt = av_packet_alloc();
	if (pkt == NULL) return;
	if (av_new_packet(pkt, (int)avcc.size()) < 0) { av_packet_free(&pkt); return; }
	memcpy(pkt->data, avcc.data(), avcc.size());
	pkt->pts = au.pts - m_segStartPts;
	pkt->dts = au.dts - m_segStartPts;
	if (pkt->dts > pkt->pts) pkt->dts = pkt->pts;
	if (pkt->dts < 0) { pkt->dts = 0; pkt->pts = 0; }
	pkt->stream_index = m_stream->index;
	if (au.key) pkt->flags |= AV_PKT_FLAG_KEY;

	av_packet_rescale_ts(pkt, AVRational{ 1, 90000 }, m_stream->time_base);
	if (av_interleaved_write_frame(m_ctx, pkt) < 0)
	{
		printf("[rec] write frame failed, closing segment\n");
		av_packet_free(&pkt);
		CloseCurrent();
		return;
	}
	av_packet_free(&pkt);
}

void Mp4Recorder::CloseCurrent()
{
	if (m_ctx != NULL)
	{
		bool ok = false;
		if (m_ctx->pb != NULL)
		{
			ok = (av_write_trailer(m_ctx) >= 0);
			avio_closep(&m_ctx->pb);
		}
		avformat_free_context(m_ctx);
		m_ctx = NULL;
		m_stream = NULL;

		if (!m_currentFile.empty() && !m_finalFile.empty())
		{
			if (ok && MoveFileExA(m_currentFile.c_str(), m_finalFile.c_str(),
				MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			{
				printf("[rec] saved: %s\n", m_finalFile.c_str());
			}
			else if (!ok)
			{
				DeleteFileA(m_currentFile.c_str());		// 没写完的残片直接丢弃
			}
			else
			{
				printf("[rec] rename failed: %s\n", m_currentFile.c_str());
			}
			m_currentFile.clear();
		}
	}
}
