// GridMotionDetector.cpp
#include "GridMotionDetector.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void GridMotionDetector::Configure(int blockDiff, double ratioPercent, double holdSeconds,
	double cooldownSec, double warmupSec, double scenePercent, double releaseRatioPercent, double releaseSeconds)
{
	m_blockDiff = blockDiff > 0 ? blockDiff : 12;
	m_ratioPct = ratioPercent > 0 ? ratioPercent : 8.0;
	m_holdMs = (int64_t)((holdSeconds > 0 ? holdSeconds : 1.5) * 1000);
	m_cooldownMs = (int64_t)((cooldownSec >= 0 ? cooldownSec : 0) * 1000);
	m_warmupMs = (int64_t)((warmupSec >= 0 ? warmupSec : 3) * 1000);
	m_scenePct = (scenePercent > 0 && scenePercent <= 100) ? scenePercent : 70.0;
	m_releasePct = (releaseRatioPercent > 0 ? releaseRatioPercent : m_ratioPct * 0.5);
	m_releaseMs = (int64_t)((releaseSeconds > 0 ? releaseSeconds : 3.0) * 1000);
	m_active = false;
	m_belowSince = -1;

	m_prev.assign(kBlocks, 0);
	m_cur.assign(kBlocks, 0);
	if (m_mask.empty()) m_mask.assign(kBlocks, 1);
	m_hasPrev = false;
	m_firstFrameMs = -1;
	m_nextSampleMs = 0;
	m_satisfiedSince = -1;
	RecountMask();
}

void GridMotionDetector::AddMaskRect(int x0, int y0, int x1, int y1)
{
	if (m_mask.empty()) m_mask.assign(kBlocks, 1);
	if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
	if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 >= kCols) x1 = kCols - 1;
	if (y1 >= kRows) y1 = kRows - 1;
	for (int gy = y0; gy <= y1; ++gy)
		for (int gx = x0; gx <= x1; ++gx)
			m_mask[gy * kCols + gx] = 0;
	RecountMask();
}

void GridMotionDetector::RecountMask()
{
	int v = 0;
	for (int i = 0; i < kBlocks; ++i) if (m_mask[i]) ++v;
	m_validBlocks = v > 0 ? v : kBlocks;
}

void GridMotionDetector::ClearMasks()
{
	m_mask.assign(kBlocks, 1);
	m_validBlocks = kBlocks;
}

void GridMotionDetector::Sample(const uint8_t* y, int strideY, int width, int height)
{
	for (int gy = 0; gy < kRows; ++gy)
	{
		int y0 = (int)((int64_t)gy * height / kRows);
		int y1 = (int)((int64_t)(gy + 1) * height / kRows);
		if (y1 <= y0) y1 = y0 + 1;
		if (y1 > height) y1 = height;
		for (int gx = 0; gx < kCols; ++gx)
		{
			int x0 = (int)((int64_t)gx * width / kCols);
			int x1 = (int)((int64_t)(gx + 1) * width / kCols);
			if (x1 <= x0) x1 = x0 + 1;
			if (x1 > width) x1 = width;

			// 块内 4x4 采样求平均（比逐像素快 30 倍，且天然抗高频噪点）
			int stepY = (y1 - y0) / 4; if (stepY < 1) stepY = 1;
			int stepX = (x1 - x0) / 4; if (stepX < 1) stepX = 1;
			int sum = 0, cnt = 0;
			for (int py = y0; py < y1; py += stepY)
			{
				const uint8_t* row = y + (size_t)py * strideY;
				for (int px = x0; px < x1; px += stepX)
				{
					sum += row[px];
					++cnt;
				}
			}
			m_cur[gy * kCols + gx] = cnt > 0 ? (uint8_t)(sum / cnt) : 0;
		}
	}
}

bool GridMotionDetector::InCooldown(int64_t nowMs) const
{
	return (m_lastAlertMs >= 0) && (nowMs - m_lastAlertMs < m_cooldownMs);
}

const char* GridMotionDetector::StateText(int64_t nowMs) const
{
	if (!m_enabled) return "已关闭";
	if (m_active) return "事件中";
	if (InCooldown(nowMs)) return "冷却中";
	if (m_satisfiedSince >= 0) return "确认中";
	return "正常";
}

bool GridMotionDetector::OnFrame(const uint8_t* y, int strideY, int width, int height, int64_t nowMs)
{
	if (!m_enabled || y == NULL || width <= 0 || height <= 0) return false;
	if (m_prev.empty())
		Configure(m_blockDiff, m_ratioPct, m_holdMs / 1000.0, m_cooldownMs / 1000.0,
			m_warmupMs / 1000.0, m_scenePct, m_releasePct, m_releaseMs / 1000.0);

	if (m_firstFrameMs < 0) m_firstFrameMs = nowMs;
	if (nowMs - m_firstFrameMs < m_warmupMs) return false;		// 预热：AE/AGC 稳定前不判定
	if (nowMs < m_nextSampleMs) return false;
	m_nextSampleMs = nowMs + m_intervalMs;

	Sample(y, strideY, width, height);

	if (!m_hasPrev)
	{
		m_prev = m_cur;
		m_hasPrev = true;
		m_lastChanged = 0;
		m_lastRatio = 0.0;
		return false;
	}

	int changed = 0;
	double sum = 0.0, sum2 = 0.0;
	for (int b = 0; b < kBlocks; ++b)
	{
		if (!m_mask[b]) continue;
		int d = (int)m_cur[b] - (int)m_prev[b];
		if (d > m_blockDiff || d < -m_blockDiff)
		{
			++changed;
			sum += d;
			sum2 += (double)d * d;
		}
	}
	m_lastChanged = changed;
	m_lastRatio = 100.0 * changed / (double)m_validBlocks;

	// 整屏剧变豁免（必须在推进基准之前判定）：只有当大比例变化同时【方向一致、幅度接近】
	// （开灯/关灯/日夜切换会让整屏均匀变亮或变暗）才当光照突变丢弃并重校基准。
	// 人贴近镜头/物体遮挡造成的大面积变化不均匀（前景变、背景不变），照常走报警流程。
	if (m_lastRatio >= m_scenePct)
	{
		double mean = changed > 0 ? sum / changed : 0.0;
		double var = changed > 0 ? (sum2 / changed - mean * mean) : 0.0;
		double sd = var > 0 ? sqrt(var) : 0.0;
		double cv = (fabs(mean) > 0.001) ? fabs(sd / mean) : 99.0;
		if (cv < 0.45 && fabs(mean) >= m_blockDiff)
		{
			m_prev = m_cur;			// 光照突变：重校基准
			++m_sceneSkips;
			m_satisfiedSince = -1;
			printf("[motion] scene change skipped (%.1f%% blocks, uniform light mean=%.1f cv=%.2f)\n",
				m_lastRatio, mean, cv);
			return false;
		}
		printf("[motion] large motion accepted (%.1f%% blocks, non-uniform cv=%.2f)\n", m_lastRatio, cv);
	}

	m_prev = m_cur;		// 基准推进到最新一帧

	if (!m_active)
	{
		// 空闲：需要持续超标 holdMs 才算一个"新事件"
		if (m_lastRatio >= m_ratioPct)
		{
			if (m_satisfiedSince < 0) m_satisfiedSince = nowMs;
			if (nowMs - m_satisfiedSince >= m_holdMs && !InCooldown(nowMs))
			{
				m_active = true;
				m_lastAlertMs = nowMs;
				++m_alertCount;
				m_satisfiedSince = -1;
				m_belowSince = -1;
				return true;		// 新事件 → 新报警、新录像段
			}
		}
		else
		{
			m_satisfiedSince = -1;
		}
	}
	else
	{
		// 事件进行中：画面回落到解除阈值以下并持续 releaseMs → 事件结束
		// （之后再有变化就算新事件；这替代了固定冷却，避免第二个人在 60 秒内被吞掉）
		if (m_lastRatio < m_releasePct)
		{
			if (m_belowSince < 0) m_belowSince = nowMs;
			if (nowMs - m_belowSince >= m_releaseMs)
			{
				m_active = false;
				m_belowSince = -1;
				printf("[motion] event ended (ratio %.1f%% < %.1f%% for %.1fs)\n",
					m_lastRatio, m_releasePct, m_releaseMs / 1000.0);
			}
		}
		else
		{
			m_belowSince = -1;
		}
	}
	return false;
}
