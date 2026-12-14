// GridMotionDetector.h : 网格化移动侦测（海康/大华 NVR 的做法）
//
// 与旧的"全局像素计数"相比，解决四个病根：
//   1. 分区统计：画面切成 22x18 宏块，每块用"块内平均亮度"判断是否变化（块内平均天然抗噪）
//   2. 占比判定：按有效区域统计"变化块占比"，而不是数全屏像素 —— 小抖动/噪点被平均掉
//   3. 时间确认：占比连续超过阈值 holdSeconds 秒才报警，单帧巧合不再触发
//   4. 整屏剧变豁免：占比 >= scenePercent（默认 70%）视为开灯/日夜切换/遮挡，直接丢弃并重校基准
// 另外支持遮蔽区（电视、窗户、风扇等固定干扰源），按 22x18 网格坐标配置。
#pragma once

#include <stdint.h>
#include <vector>

class GridMotionDetector
{
public:
	static const int kCols = 22;			// 与海康 DVR 的 22x18 宏块一致
	static const int kRows = 18;
	static const int kBlocks = kCols * kRows;

	void Configure(int blockDiff, double ratioPercent, double holdSeconds, double cooldownSec,
		double warmupSec, double scenePercent, double releaseRatioPercent, double releaseSeconds);
	void SetEnabled(bool on) { m_enabled = on; }
	bool Enabled() const { return m_enabled; }

	// 遮蔽区（网格坐标，闭区间），例如 15,2,21,9
	void AddMaskRect(int x0, int y0, int x1, int y1);
	void ClearMasks();

	// 每帧调用；返回 true = 本帧确认报警（已过冷却期与时间确认）
	bool OnFrame(const uint8_t* y, int strideY, int width, int height, int64_t nowMs);

	// ---- 状态（给 /api/status 与页面用）----
	int BlocksChanged() const { return m_lastChanged; }
	int BlocksTotal() const { return m_validBlocks; }
	double RatioPercent() const { return m_lastRatio; }
	double RatioThreshold() const { return m_ratioPct; }
	int BlockDiffThreshold() const { return m_blockDiff; }
	bool InCooldown(int64_t nowMs) const;
	bool Pending() const { return m_satisfiedSince >= 0; }
	int64_t Alerts() const { return m_alertCount; }
	bool Active() const { return m_active; }
	double ReleaseRatio() const { return m_releasePct; }
	int64_t SceneSkips() const { return m_sceneSkips; }
	int64_t LastAlertMs() const { return m_lastAlertMs; }
	const char* StateText(int64_t nowMs) const;

private:
	void RecountMask();
	void Sample(const uint8_t* y, int strideY, int width, int height);

	bool m_enabled = true;
	int m_blockDiff = 12;			// 块平均亮度差阈值（0~255）
	double m_ratioPct = 8.0;		// 变化块占比阈值（%）
	int64_t m_holdMs = 1500;		// 持续时间确认
	int64_t m_cooldownMs = 60000;
	int64_t m_warmupMs = 3000;
	double m_scenePct = 70.0;		// 整屏剧变豁免阈值（%）
	int64_t m_intervalMs = 1000;	// 采样间隔

	std::vector<uint8_t> m_prev;	// 上一秒的块平均亮度
	std::vector<uint8_t> m_cur;
	std::vector<uint8_t> m_mask;	// 1 = 参与统计
	bool m_hasPrev = false;

	int m_validBlocks = kBlocks;
	int m_lastChanged = 0;
	double m_lastRatio = 0.0;

	int64_t m_firstFrameMs = -1;
	int64_t m_nextSampleMs = 0;
	int64_t m_satisfiedSince = -1;
	int64_t m_belowSince = -1;
	bool m_active = false;			// 事件进行中：画面还在动，不重复报警
	double m_releasePct = 4.0;		// 解除阈值（%）：低于它并持续 releaseMs 才认为事件结束
	int64_t m_releaseMs = 3000;
	int64_t m_alertCount = 0;
	int64_t m_sceneSkips = 0;
	int64_t m_lastAlertMs = -1;
};
