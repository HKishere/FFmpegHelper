// EventRecorder.cpp
#include "EventRecorder.h"

#include <stdio.h>
#include <string.h>
#include <windows.h>

void EventRecorder::Configure(const std::string& dir, int preSeconds, int postSeconds, const AVCodecContext* enc)
{
	m_dir = dir;
	m_preSeconds = preSeconds > 0 ? preSeconds : 5;
	m_postSeconds = postSeconds > 0 ? postSeconds : 55;
	m_enc = enc;
	m_tmpDir = dir + "\\.tmp";
	CreateDirectoryA(m_tmpDir.c_str(), NULL);
	printf("[alert] buffer=%d s pre + %d s post, dir=%s\n", m_preSeconds, m_postSeconds, dir.c_str());
}

size_t EventRecorder::RingSecondsBuffered() const
{
	if (m_ring.size() < 2) return 0;
	int64_t span = m_ring.back().pts - m_ring.front().pts;
	return (size_t)(span / 90000);
}

void EventRecorder::UpdateParameterSets(const std::vector<ByteBufPtr>& nals)
{
	for (size_t i = 0; i < nals.size(); ++i)
	{
		int t = h264::NalType(*nals[i]);
		if (t == 7 && m_sps.empty()) m_sps = *nals[i];
		else if (t == 8 && m_pps.empty()) m_pps = *nals[i];
	}
}

void EventRecorder::TrimRing(int64_t nowPts)
{
	int64_t keepFrom = nowPts - (int64_t)(m_preSeconds + 1) * 90000;
	while (!m_ring.empty() && m_ring.front().pts < keepFrom)
		m_ring.pop_front();

	// 字节数兜底
	size_t bytes = 0;
	for (size_t i = 0; i < m_ring.size(); ++i) bytes += m_ring[i].annexb.size();
	while (bytes > m_maxRingBytes && !m_ring.empty())
	{
		bytes -= m_ring.front().annexb.size();
		m_ring.pop_front();
	}
}

void EventRecorder::Push(const EncodedAccessUnit& au)
{
	UpdateParameterSets(au.nals);

	// ring 始终维护最近 preSeconds 秒：即使正在写当前段，也要为"下一次事件"备好前导缓冲
	m_ring.push_back(au);
	TrimRing(au.pts);

	if (m_writing) WriteAu(au);
}

bool EventRecorder::Trigger()
{
	if (m_enc == NULL) return false;
	if (m_sps.empty() || m_pps.empty()) return false;	// 参数集还没就绪（一般第一帧就有了）

	// 正在录上一段时又来了新事件（比如第二个人进来）：
	// 先把上一段收尾（会走 OnComplete 发一条飞书），再用同样带前导缓冲的方式开新段。
	if (m_writing)
	{
		printf("[alert] new event while recording: closing previous clip, starting a new one\n");
		FinishFile(true);
	}

	int64_t nowPts = m_ring.empty() ? 0 : m_ring.back().pts;

	// 从缓冲里找起点：尽量用满 preSeconds，但必须从关键帧开始（否则开头花屏）
	int64_t wantFrom = nowPts - (int64_t)m_preSeconds * 90000;
	size_t startIdx = 0;
	bool found = false;
	for (size_t i = 0; i < m_ring.size(); ++i)
	{
		if (m_ring[i].pts < wantFrom) continue;
		if (m_ring[i].key) { startIdx = i; found = true; }
	}
	if (!found)
	{
		// 缓冲里没有关键帧（刚启动或 GOP 太长）：这一轮放弃，等下一个关键帧
		m_ring.clear();
		printf("[alert] skipped: no key frame in buffer yet\n");
		return false;
	}

	int64_t startPts = m_ring[startIdx].pts;
	if (!OpenFile(startPts)) return false;

	m_endPts = startPts + (int64_t)(m_preSeconds + m_postSeconds) * 90000;
	++m_triggers;

	for (size_t i = startIdx; i < m_ring.size(); ++i) WriteAu(m_ring[i]);
	m_ring.clear();

	printf("[alert] triggered, writing %s (from pts %lld, until %lld)\n",
		m_curFile.c_str(), (long long)startPts, (long long)m_endPts);
	return true;
}

bool EventRecorder::OpenFile(int64_t startPts)
{
	SYSTEMTIME st;
	GetLocalTime(&st);
	char base[160];
	snprintf(base, sizeof(base), "alert_%04d%02d%02d_%02d%02d%02d_%03d.mp4",
		st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, m_seq++);
	m_finalFile = m_dir + "\\" + base;
	m_curFile = m_tmpDir + "\\" + base;

	if (avformat_alloc_output_context2(&m_ctx, NULL, "mp4", m_curFile.c_str()) < 0 || m_ctx == NULL)
	{
		m_ctx = NULL;
		return false;
	}
	m_stream = avformat_new_stream(m_ctx, NULL);
	if (m_stream == NULL) { FinishFile(false); return false; }

	avcodec_parameters_from_context(m_stream->codecpar, m_enc);
	ByteBuf avcc = h264::BuildAvcC(m_sps, m_pps);
	if (!avcc.empty())
	{
		av_freep(&m_stream->codecpar->extradata);
		m_stream->codecpar->extradata = (uint8_t*)av_mallocz(avcc.size() + AV_INPUT_BUFFER_PADDING_SIZE);
		memcpy(m_stream->codecpar->extradata, avcc.data(), avcc.size());
		m_stream->codecpar->extradata_size = (int)avcc.size();
	}
	m_stream->time_base = AVRational{ 1, 90000 };
	m_stream->avg_frame_rate = m_enc->framerate;

	if (avio_open(&m_ctx->pb, m_curFile.c_str(), AVIO_FLAG_WRITE) < 0)
	{
		printf("[alert] cannot create %s\n", m_curFile.c_str());
		FinishFile(false);
		return false;
	}
	AVDictionary* opts = NULL;
	av_dict_set(&opts, "movflags", "+faststart", 0);
	int ret = avformat_write_header(m_ctx, &opts);
	av_dict_free(&opts);
	if (ret < 0)
	{
		printf("[alert] write_header failed (%d)\n", ret);
		FinishFile(false);
		return false;
	}

	m_writing = true;
	m_startPts = startPts;
	return true;
}

void EventRecorder::WriteAu(const EncodedAccessUnit& au)
{
	if (!m_writing || m_ctx == NULL) return;

	ByteBuf avcc = h264::NalsToLengthPrefixed(au.nals, true);
	if (!avcc.empty())
	{
		AVPacket* pkt = av_packet_alloc();
		if (pkt != NULL)
		{
			if (av_new_packet(pkt, (int)avcc.size()) >= 0)
			{
				memcpy(pkt->data, avcc.data(), avcc.size());
				int64_t p = au.pts - m_startPts;
				if (p < 0) p = 0;
				pkt->pts = p;
				pkt->dts = p;
				pkt->stream_index = m_stream->index;
				if (au.key) pkt->flags |= AV_PKT_FLAG_KEY;
				av_packet_rescale_ts(pkt, AVRational{ 1, 90000 }, m_stream->time_base);
				av_interleaved_write_frame(m_ctx, pkt);
			}
			av_packet_free(&pkt);
		}
	}

	if (au.pts >= m_endPts)
	{
		FinishFile(true);
	}
}

void EventRecorder::FinishFile(bool keep)
{
	std::string cur = m_curFile, fin = m_finalFile;
	if (m_ctx != NULL)
	{
		if (m_ctx->pb != NULL)
		{
			if (keep) av_write_trailer(m_ctx);
			avio_closep(&m_ctx->pb);
		}
		avformat_free_context(m_ctx);
		m_ctx = NULL;
		m_stream = NULL;
	}
	m_writing = false;
	m_curFile.clear();

	if (cur.empty()) return;
	if (!keep)
	{
		DeleteFileA(cur.c_str());
		return;
	}
	if (MoveFileExA(cur.c_str(), fin.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		++m_completed;
		printf("[alert] saved event video: %s\n", fin.c_str());
		if (m_onComplete) m_onComplete(fin);
	}
	else
	{
		printf("[alert] rename failed: %s\n", cur.c_str());
	}
}

void EventRecorder::Close()
{
	if (m_writing) FinishFile(false);	// 退出时未录完的事件视频丢弃
	m_ring.clear();
}
