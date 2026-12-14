// MotionDetector.cpp
#include "MotionDetector.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void MotionDetector::Configure(int diffThreshold, int changedPixels, double intervalSec, double cooldownSec, double warmupSec)
{
	m_warmupMs = (int64_t)(warmupSec > 0 ? warmupSec * 1000 : 0);
	m_diffThreshold = diffThreshold > 0 ? diffThreshold : 20;
	m_changedPixels = changedPixels > 0 ? changedPixels : 200;
	m_intervalMs = (int64_t)(intervalSec > 0.1 ? intervalSec * 1000 : 1000);
	m_cooldownMs = (int64_t)(cooldownSec >= 0 ? cooldownSec * 1000 : 60000);
	m_prev.assign((size_t)kWidth * kHeight, 0);
	m_cur.assign((size_t)kWidth * kHeight, 0);
	m_hasPrev = false;
	m_nextSampleMs = 0;
}

void MotionDetector::Sample(const uint8_t* y, int strideY, int width, int height)
{
	// 最近邻降采样：每个网格点取源图对应位置的亮度
	for (int gy = 0; gy < kHeight; ++gy)
	{
		int sy = (int)((int64_t)gy * height / kHeight);
		if (sy >= height) sy = height - 1;
		const uint8_t* row = y + (size_t)sy * strideY;
		uint8_t* dst = m_cur.data() + (size_t)gy * kWidth;
		for (int gx = 0; gx < kWidth; ++gx)
		{
			int sx = (int)((int64_t)gx * width / kWidth);
			if (sx >= width) sx = width - 1;
			dst[gx] = row[sx];
		}
	}
}

bool MotionDetector::InCooldown(int64_t nowMs) const
{
	return (m_lastAlertMs >= 0) && (nowMs - m_lastAlertMs < m_cooldownMs);
}

bool MotionDetector::OnFrame(const uint8_t* y, int strideY, int width, int height, int64_t nowMs)
{
	if (!m_enabled || y == NULL || width <= 0 || height <= 0) return false;
	if (m_prev.empty()) Configure(m_diffThreshold, m_changedPixels, m_intervalMs / 1000.0, m_cooldownMs / 1000.0);

	if (m_firstFrameMs < 0) m_firstFrameMs = nowMs;
	if (nowMs - m_firstFrameMs < m_warmupMs) return false;	// 预热期只等，不判定
	if (nowMs < m_nextSampleMs) return false;
	m_nextSampleMs = nowMs + m_intervalMs;

	Sample(y, strideY, width, height);

	if (!m_hasPrev)
	{
		m_prev = m_cur;
		m_hasPrev = true;
		m_lastChanged = 0;
		return false;
	}

	const size_t n = (size_t)kWidth * kHeight;
	int changed = 0;
	for (size_t i = 0; i < n; ++i)
	{
		int d = (int)m_cur[i] - (int)m_prev[i];
		if (d < 0) d = -d;
		if (d > m_diffThreshold) ++changed;
	}
	m_lastChanged = changed;
	m_prev = m_cur;			// 无论是否报警都推进比较基准

	if (changed > m_changedPixels && !InCooldown(nowMs))
	{
		m_lastAlertMs = nowMs;
		++m_alertCount;
		return true;
	}
	return false;
}
