// LiveHub.h : 采集线程 -> live555 事件循环 的 H.264 分发中枢
//
// 单一生产者（FFmpegHelper 解码/编码线程）向多个消费者（每个 RTSP 客户端的
// H264LiveSource）分发访问单元。live555 是单线程模型，所以所有 Medium 的
// 创建/销毁/投递都在事件循环线程内完成，采集线程只把数据投进队列并 triggerEvent。
#pragma once

#include <functional>
#include <mutex>
#include <vector>

#include "H264Util.h"

#include "BasicUsageEnvironment.hh"
#include "liveMedia.hh"

class H264LiveSource;

class LiveHub
{
public:
	LiveHub(UsageEnvironment& env, size_t maxNalQueue = 80);
	~LiveHub();

	UsageEnvironment& envir() { return fEnv; }
	TaskScheduler& scheduler() { return fScheduler; }

	// ===== 事件循环线程 =====
	void addSource(H264LiveSource* s);
	void removeSource(H264LiveSource* s);

	// ===== 采集线程（任意线程） =====
	void onAccessUnit(const std::vector<ByteBufPtr>& nals, bool key);
	void setParameterSets(const ByteBuf& sps, const ByteBuf& pps);
	bool hasParameterSets();
	void getParameterSets(ByteBuf& sps, ByteBuf& pps);

	void postToLoop(std::function<void()> fn);
	void postQuit();
	void setQuitHandler(std::function<void()> fn);

private:
	static void triggerHandler(void* clientData);
	void onTrigger();

	UsageEnvironment& fEnv;
	TaskScheduler& fScheduler;
	EventTriggerId fTrigger;

	std::mutex fTriggerMutex;	// triggerEvent 跨线程调用需要串行化
	std::mutex fMutex;
	std::vector<ByteBufPtr> fPending;
	bool fPendingKey = false;
	std::vector<std::function<void()>> fQueued;

	std::mutex fSourceMutex;
	std::vector<H264LiveSource*> fSources;

	std::mutex fPsMutex;
	ByteBuf fSps;
	ByteBuf fPps;

	std::function<void()> fQuitFn;
	bool fQuitRequested = false;
	bool fQuitDelivered = false;
	size_t fMaxNalQueue;
};

// 每个客户端一个的 H.264 帧源：本客户端未收到关键帧之前丢弃所有非关键帧，
// 收到后先补发 SPS/PPS，避免中途加入导致解码花屏。
class H264LiveSource : public FramedSource
{
public:
	static H264LiveSource* createNew(UsageEnvironment& env, LiveHub& hub);

	void onAccessUnit(const std::vector<ByteBufPtr>& nals, bool key);
	void pump();

protected:
	H264LiveSource(UsageEnvironment& env, LiveHub& hub);
	virtual ~H264LiveSource();

	virtual void doGetNextFrame();
	virtual void doStopGettingFrames();
	virtual unsigned maxFrameSize() const { return 1024 * 1024; }

private:
	void deliverNext();

	LiveHub& fHub;
	std::vector<ByteBufPtr> fQueue;
	size_t fHead = 0;
	bool fAwaitingIdr = true;
	size_t fMaxNalQueue;
};
