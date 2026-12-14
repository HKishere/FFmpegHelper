// StreamOutputs.h : 把编码后的 H.264 同时写两份输出
//   1) HLS(m3u8 + ts 分片)：手机浏览器直接能播的直播流
//   2) MP4 分段录像：手机浏览器点开就能回放
#pragma once

#include <stdint.h>
#include <string>
#include <vector>

#include "VideoEncoder.h"

extern "C"
{
#include <libavformat/avformat.h>
}

class HlsWriter
{
public:
	HlsWriter();
	~HlsWriter();

	// m3u8Path 例如 <www>/hls/live.m3u8；segPattern 例如 <www>/hls/seg%05d.ts
	bool Open(const std::string& m3u8Path, const std::string& segPattern,
		const AVCodecContext* enc, const ByteBuf& sps, const ByteBuf& pps,
		int segmentSeconds, std::string& err);
	void Write(const EncodedAccessUnit& au);
	void Close();
	bool IsOpen() const { return m_ctx != NULL; }

private:
	AVFormatContext* m_ctx;
	AVStream* m_stream;
};

class Mp4Recorder
{
public:
	Mp4Recorder();
	~Mp4Recorder();

	void Configure(const std::string& dir, int segmentSeconds, const AVCodecContext* enc);
	void SetEnabled(bool b);
	bool Enabled() const { return m_enabled; }

	// 每帧调用；内部负责按 segmentSeconds 切分文件
	void Write(const EncodedAccessUnit& au);
	void CloseCurrent();
	std::string CurrentFile() const { return m_currentFile; }

private:
	bool OpenSegment();
	void FillCodecParams(AVStream* st);
	void UpdateParameterSets(const std::vector<ByteBufPtr>& nals);

	std::string m_dir;
	std::string m_tmpDir;
	std::string m_finalFile;
	int m_segmentSeconds;
	const AVCodecContext* m_enc;
	bool m_enabled;

	AVFormatContext* m_ctx;
	AVStream* m_stream;
	int64_t m_segStartPts;
	std::string m_currentFile;
	int m_seq;
	ByteBuf m_sps;
	ByteBuf m_pps;
};
