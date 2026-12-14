// EventRecorder.h : 报警录像 —— 内存里常驻最近 N 秒，报警后再多录 M 秒，合成一个 mp4
#pragma once

#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "VideoEncoder.h"

extern "C"
{
#include <libavformat/avformat.h>
}

class EventRecorder
{
public:
	void Configure(const std::string& dir, int preSeconds, int postSeconds, const AVCodecContext* enc);
	void SetOnComplete(std::function<void(const std::string&)> fn) { m_onComplete = fn; }

	// 每编码出一帧就调用（未报警时只进环形缓冲，不落盘）
	void Push(const EncodedAccessUnit& au);

	// 报警：用缓冲里的最近 preSeconds 秒起步，再继续录 postSeconds 秒
	bool Trigger();
	int64_t Segments() const { return m_triggers; }
	bool IsRecording() const { return m_writing; }

	void Close();						// 退出时收尾（未写完的文件丢弃）
	size_t RingSecondsBuffered() const;	// 当前缓冲了多久（调试用）
	int64_t CompletedCount() const { return m_completed; }
	int64_t ActiveCount() const { return m_triggers; }

private:
	bool OpenFile(int64_t startPts);
	void WriteAu(const EncodedAccessUnit& au);
	void FinishFile(bool keep);
	void UpdateParameterSets(const std::vector<ByteBufPtr>& nals);
	void TrimRing(int64_t nowPts);

	std::string m_dir;
	std::string m_tmpDir;
	int m_preSeconds = 20;
	int m_postSeconds = 40;
	const AVCodecContext* m_enc = NULL;

	std::deque<EncodedAccessUnit> m_ring;	// 最近 m_preSeconds 秒的编码帧
	size_t m_maxRingBytes = 64u * 1024 * 1024;	// 兜底上限，防止码率异常时吃内存

	bool m_writing = false;
	AVFormatContext* m_ctx = NULL;
	AVStream* m_stream = NULL;
	int64_t m_startPts = 0;
	int64_t m_endPts = 0;
	std::string m_curFile;
	std::string m_finalFile;
	ByteBuf m_sps;
	ByteBuf m_pps;
	int m_seq = 0;
	int64_t m_completed = 0;
	int64_t m_triggers = 0;
	std::function<void(const std::string&)> m_onComplete;
};
