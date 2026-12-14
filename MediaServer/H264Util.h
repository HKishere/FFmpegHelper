// H264Util.h : H.264 码流小工具（NAL 切分 / Annex-B 转换 / avcC 解析）
#pragma once

#include <stdint.h>
#include <string.h>
#include <memory>
#include <vector>

typedef std::vector<uint8_t> ByteBuf;
typedef std::shared_ptr<ByteBuf> ByteBufPtr;

namespace h264
{
	// 该缓冲区是否以 Annex-B 起始码开头
	inline bool IsAnnexB(const uint8_t* p, size_t n)
	{
		if (p == NULL || n < 3) return false;
		if (p[0] == 0 && p[1] == 0 && p[2] == 1) return true;
		return (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1);
	}

	// 追加一个 NAL（去掉尾部的填充 0，空 NAL 丢弃）
	inline void PushNal(const uint8_t* p, size_t n, std::vector<ByteBufPtr>& out)
	{
		while (n > 0 && p[n - 1] == 0) --n;
		if (n == 0) return;
		out.push_back(std::make_shared<ByteBuf>(p, p + n));
	}

	// 按起始码切分 Annex-B 数据，输出每个 NAL（不含起始码）
	inline void SplitAnnexB(const uint8_t* p, size_t n, std::vector<ByteBufPtr>& out)
	{
		size_t i = 0, start = 0;
		bool inNal = false;
		while (i + 3 <= n)
		{
			if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)
			{
				if (inNal) PushNal(p + start, i - start, out);
				i += 3;
				start = i;
				inNal = true;
				continue;
			}
			++i;
		}
		if (inNal) PushNal(p + start, n - start, out);
	}

	// 4 字节长度前缀（AVCC）转 Annex-B
	inline bool LengthPrefixedToAnnexB(const uint8_t* p, size_t n, ByteBuf& out)
	{
		out.clear();
		size_t i = 0;
		while (i + 4 <= n)
		{
			uint32_t len = ((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) | ((uint32_t)p[i + 2] << 8) | p[i + 3];
			i += 4;
			if (len == 0 || i + len > n) return false;
			const uint8_t sc[4] = { 0, 0, 0, 1 };
			out.insert(out.end(), sc, sc + 4);
			out.insert(out.end(), p + i, p + i + len);
			i += len;
		}
		return !out.empty();
	}

	// 解析解码器/编码器的 extradata（Annex-B 或 avcC 两种形态），得到 SPS/PPS 等参数集
	inline void ParseExtradata(const uint8_t* p, size_t n, std::vector<ByteBufPtr>& out)
	{
		if (p == NULL || n < 4) return;
		if (IsAnnexB(p, n))
		{
			SplitAnnexB(p, n, out);
			return;
		}
		if (p[0] != 1) return;			// avcC 版本号必须为 1

		size_t i = 6;					// version/profile/compat/level/lengthSizeMinusOne/numOfSPS
		int numSps = p[5] & 0x1F;
		for (int s = 0; s < numSps && i + 2 <= n; ++s)
		{
			uint16_t len = (uint16_t)((p[i] << 8) | p[i + 1]);
			i += 2;
			if (i + len > n) return;
			PushNal(p + i, len, out);
			i += len;
		}
		if (i < n)
		{
			int numPps = p[i++];
			for (int s = 0; s < numPps && i + 2 <= n; ++s)
			{
				uint16_t len = (uint16_t)((p[i] << 8) | p[i + 1]);
				i += 2;
				if (i + len > n) return;
				PushNal(p + i, len, out);
				i += len;
			}
		}
	}

	// NAL 类型：5=IDR 7=SPS 8=PPS
	inline int NalType(const ByteBuf& b)
	{
		return b.empty() ? 0 : (b[0] & 0x1F);
	}

	// 单个 NAL 是否属于关键帧（IDR 或参数集）
	inline bool IsKeyNal(const ByteBuf& b)
	{
		int t = NalType(b);
		return t == 5 || t == 7 || t == 8;
	}

	// 生成 avcC（AVCDecoderConfigurationRecord），供 MP4 封装使用
	inline ByteBuf BuildAvcC(const ByteBuf& sps, const ByteBuf& pps)
	{
		ByteBuf out;
		if (sps.size() < 4 || pps.empty()) return out;
		out.push_back(1);
		out.push_back(sps[1]);	// profile
		out.push_back(sps[2]);	// profile compat
		out.push_back(sps[3]);	// level
		out.push_back(0xFF);	// lengthSizeMinusOne = 3
		out.push_back(0xE1);	// numOfSPS = 1
		out.push_back((uint8_t)(sps.size() >> 8));
		out.push_back((uint8_t)(sps.size() & 0xFF));
		out.insert(out.end(), sps.begin(), sps.end());
		out.push_back(1);		// numOfPPS
		out.push_back((uint8_t)(pps.size() >> 8));
		out.push_back((uint8_t)(pps.size() & 0xFF));
		out.insert(out.end(), pps.begin(), pps.end());
		return out;
	}

	// NAL 列表转 4 字节长度前缀（AVCC）。MP4 的参数集放在 avcC 里，包里要跳过
	inline ByteBuf NalsToLengthPrefixed(const std::vector<ByteBufPtr>& nals, bool skipParameterSets)
	{
		ByteBuf out;
		for (size_t i = 0; i < nals.size(); ++i)
		{
			const ByteBuf& n = *nals[i];
			int t = NalType(n);
			if (skipParameterSets && (t == 7 || t == 8 || t == 9)) continue;
			uint32_t len = (uint32_t)n.size();
			out.push_back((uint8_t)(len >> 24));
			out.push_back((uint8_t)(len >> 16));
			out.push_back((uint8_t)(len >> 8));
			out.push_back((uint8_t)len);
			out.insert(out.end(), n.begin(), n.end());
		}
		return out;
	}

	// Annex-B 的 Access Unit 转 4 字节长度前缀（AVCC）
	inline ByteBuf AnnexBToLengthPrefixed(const ByteBuf& annexb)
	{
		std::vector<ByteBufPtr> nals;
		SplitAnnexB(annexb.data(), annexb.size(), nals);
		return NalsToLengthPrefixed(nals, false);
	}
}
