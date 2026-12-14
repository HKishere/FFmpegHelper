// LiveHub.cpp
#include "LiveHub.h"

#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <sys/time.h>
#endif
// live555 在 Windows 上自带 gettimeofday()（声明在 GroupsockHelper.hh，实现在 groupsock.lib）
#include "GroupsockHelper.hh"

LiveHub::LiveHub(UsageEnvironment& env, size_t maxNalQueue)
	: fEnv(env), fScheduler(env.taskScheduler()), fMaxNalQueue(maxNalQueue)
{
	fTrigger = fScheduler.createEventTrigger(&LiveHub::triggerHandler);
}

LiveHub::~LiveHub()
{
	if (fTrigger != 0)
	{
		fScheduler.deleteEventTrigger(fTrigger);
		fTrigger = 0;
	}
}

void LiveHub::triggerHandler(void* clientData)
{
	((LiveHub*)clientData)->onTrigger();
}

void LiveHub::addSource(H264LiveSource* s)
{
	std::lock_guard<std::mutex> lk(fSourceMutex);
	fSources.push_back(s);
}

void LiveHub::removeSource(H264LiveSource* s)
{
	std::lock_guard<std::mutex> lk(fSourceMutex);
	for (size_t i = 0; i < fSources.size(); ++i)
	{
		if (fSources[i] == s)
		{
			fSources.erase(fSources.begin() + i);
			return;
		}
	}
}

void LiveHub::onAccessUnit(const std::vector<ByteBufPtr>& nals, bool key)
{
	if (nals.empty()) return;
	{
		std::lock_guard<std::mutex> lk(fMutex);
		fPending = nals;
		fPendingKey = key;
	}
	std::lock_guard<std::mutex> tl(fTriggerMutex);
	fScheduler.triggerEvent(fTrigger, this);
}

void LiveHub::setParameterSets(const ByteBuf& sps, const ByteBuf& pps)
{
	std::lock_guard<std::mutex> lk(fPsMutex);
	if (!sps.empty()) fSps = sps;
	if (!pps.empty()) fPps = pps;
}

bool LiveHub::hasParameterSets()
{
	std::lock_guard<std::mutex> lk(fPsMutex);
	return !fSps.empty() && !fPps.empty();
}

void LiveHub::getParameterSets(ByteBuf& sps, ByteBuf& pps)
{
	std::lock_guard<std::mutex> lk(fPsMutex);
	sps = fSps;
	pps = fPps;
}

void LiveHub::postToLoop(std::function<void()> fn)
{
	{
		std::lock_guard<std::mutex> lk(fMutex);
		fQueued.push_back(fn);
	}
	std::lock_guard<std::mutex> tl(fTriggerMutex);
	fScheduler.triggerEvent(fTrigger, this);
}

void LiveHub::postQuit()
{
	{
		std::lock_guard<std::mutex> lk(fMutex);
		fQuitRequested = true;
	}
	std::lock_guard<std::mutex> tl(fTriggerMutex);
	fScheduler.triggerEvent(fTrigger, this);
}

void LiveHub::setQuitHandler(std::function<void()> fn)
{
	fQuitFn = fn;
}

void LiveHub::onTrigger()
{
	std::vector<std::function<void()>> fns;
	std::vector<ByteBufPtr> au;
	bool key = false, haveAu = false, quit = false;

	{
		std::lock_guard<std::mutex> lk(fMutex);
		if (!fPending.empty())
		{
			au.swap(fPending);
			key = fPendingKey;
			fPendingKey = false;
			haveAu = true;
		}
		fns.swap(fQueued);
		if (fQuitRequested && !fQuitDelivered)
		{
			fQuitDelivered = true;
			quit = true;
		}
	}

	for (size_t i = 0; i < fns.size(); ++i) fns[i]();
	if (quit && fQuitFn) fQuitFn();

	if (haveAu)
	{
		std::vector<H264LiveSource*> sources;
		{
			std::lock_guard<std::mutex> lk(fSourceMutex);
			sources = fSources;
		}
		for (size_t i = 0; i < sources.size(); ++i)
		{
			sources[i]->onAccessUnit(au, key);
			sources[i]->pump();
		}
	}
}

// ===================== H264LiveSource =====================

H264LiveSource* H264LiveSource::createNew(UsageEnvironment& env, LiveHub& hub)
{
	return new H264LiveSource(env, hub);
}

H264LiveSource::H264LiveSource(UsageEnvironment& env, LiveHub& hub)
	: FramedSource(env), fHub(hub), fMaxNalQueue(120)
{
	fHub.addSource(this);
}

H264LiveSource::~H264LiveSource()
{
	fHub.removeSource(this);
}

void H264LiveSource::onAccessUnit(const std::vector<ByteBufPtr>& nals, bool key)
{
	if (fAwaitingIdr)
	{
		if (!key) return;		// 关键帧之前的数据全部丢弃
		fAwaitingIdr = false;

		// 先补 SPS/PPS，保证解码器能初始化
		ByteBuf sps, pps;
		fHub.getParameterSets(sps, pps);
		bool hasSps = false, hasPps = false;
		for (size_t i = 0; i < nals.size(); ++i)
		{
			int t = h264::NalType(*nals[i]);
			if (t == 7) hasSps = true;
			else if (t == 8) hasPps = true;
		}
		if (!hasSps && !sps.empty()) fQueue.push_back(std::make_shared<ByteBuf>(sps));
		if (!hasPps && !pps.empty()) fQueue.push_back(std::make_shared<ByteBuf>(pps));
	}

	for (size_t i = 0; i < nals.size(); ++i) fQueue.push_back(nals[i]);

	// 慢客户端：队列过长时丢弃最旧的非关键帧，保持低延迟
	while (fQueue.size() > fMaxNalQueue)
	{
		size_t drop = fHead;
		fQueue.erase(fQueue.begin() + drop);
	}
}

void H264LiveSource::pump()
{
	if (!isCurrentlyAwaitingData()) return;
	deliverNext();
}

void H264LiveSource::doGetNextFrame()
{
	if (fHead >= fQueue.size())
	{
		return;		// 队列空，等下一帧数据到达时由 pump() 投递
	}
	deliverNext();
}

void H264LiveSource::deliverNext()
{
	if (fHead >= fQueue.size() || !isCurrentlyAwaitingData()) return;

	ByteBufPtr nal = fQueue[fHead++];
	if (fHead == fQueue.size())
	{
		fQueue.clear();
		fHead = 0;
	}

	size_t n = nal->size();
	if (n > fMaxSize)
	{
		fFrameSize = fMaxSize;
		fNumTruncatedBytes = (unsigned)(n - fMaxSize);
		printf("[live] NAL truncated: %u > %u (increase OutPacketBuffer::maxSize)\n", (unsigned)n, (unsigned)fMaxSize);
	}
	else
	{
		fFrameSize = (unsigned)n;
		fNumTruncatedBytes = 0;
	}
	memcpy(fTo, nal->data(), fFrameSize);

	gettimeofday(&fPresentationTime, NULL);
	fDurationInMicroseconds = 0;
	FramedSource::afterGetting(this);	// 2022.10 版 FramedSource 没有 deliverFrame()，改用静态 afterGetting()
}

void H264LiveSource::doStopGettingFrames()
{
	FramedSource::doStopGettingFrames();
	fQueue.clear();
	fHead = 0;
	fAwaitingIdr = true;	// 客户端重新 PLAY 时又从关键帧开始
}
