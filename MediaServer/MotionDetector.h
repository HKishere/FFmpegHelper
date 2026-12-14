// MotionDetector.h : 画面变化率检测
//
// 算法（简单、够用）：
//   1. 每秒取一帧，把 Y（亮度）平面按最近邻降采样到 160x90；
//   2. 与上一秒的采样帧逐像素相减，统计 |ΔY| > diffThreshold 的像素个数；
//   3. 若个数超过 pixelCount 就判定"画面变化过大"；
//   4. 触发后进入冷却期（默认 60 秒），冷却期内仍统计但不重复报警。
// 亮度而非 RGB：编码/显示链路都以 Y 为主，算起来便宜，对光照抖动也不敏感。
#pragma once

#include <stdint.h>
#include <vector>

class MotionDetector
{
public:
	void Configure(int diffThreshold, int changedPixels, double intervalSec, double cooldownSec, double warmupSec = 3.0);
	void SetEnabled(bool on) { m_enabled = on; }
	bool Enabled() const { return m_enabled; }

	// 每帧调用；返回 true 表示本帧触发了报警（已过冷却期）
	bool OnFrame(const uint8_t* y, int strideY, int width, int height, int64_t nowMs);

	int LastChangedPixels() const { return m_lastChanged; }
	int64_t AlertCount() const { return m_alertCount; }
	int64_t LastAlertMs() const { return m_lastAlertMs; }
	bool InCooldown(int64_t nowMs) const;

private:
	void Sample(const uint8_t* y, int strideY, int width, int height);

	static const int kWidth = 160;			// 采样网格
	static const int kHeight = 90;

	bool m_enabled = true;
	int m_diffThreshold = 20;				// 亮度差阈值
	int m_changedPixels = 200;				// 判定阈值（像素个数）
	int64_t m_intervalMs = 1000;
	int64_t m_cooldownMs = 60000;

	std::vector<uint8_t> m_prev;			// 上一秒的采样帧
	std::vector<uint8_t> m_cur;
	bool m_hasPrev = false;

	int64_t m_nextSampleMs = 0;
	int m_lastChanged = 0;
	int64_t m_alertCount = 0;
	int64_t m_lastAlertMs = -1;
	int64_t m_warmupMs = 3000;				// 启动预热：摄像头 AE/AGC 稳定前不报警
	int64_t m_firstFrameMs = -1;
};
