// RtspServerHost.h : 基于 live555 的 RTSP 服务器（直播单路：rtsp://ip:port/streamName）
#pragma once

#include <string>

#include "LiveHub.h"

// 直播子会话：每个客户端一条独立的 H264LiveSource（reuseFirstSource=False），
// 慢客户端不会拖累其他客户端。
class H264LiveServerMediaSubsession : public OnDemandServerMediaSubsession
{
public:
	static H264LiveServerMediaSubsession* createNew(UsageEnvironment& env, LiveHub& hub, unsigned estBitrateKbps);

protected:
	H264LiveServerMediaSubsession(UsageEnvironment& env, LiveHub& hub, unsigned estBitrateKbps);
	virtual ~H264LiveServerMediaSubsession();

	virtual FramedSource* createNewStreamSource(unsigned clientSessionId, unsigned& estBitrate);
	virtual RTPSink* createNewRTPSink(Groupsock* rtpGroupsock, unsigned char rtpPayloadTypeIfDynamic, FramedSource* inputSource);

private:
	LiveHub& fHub;
	unsigned fEstBitrateKbps;
};

class RtspServerHost
{
public:
	RtspServerHost();
	~RtspServerHost();

	// 必须在 live555 事件循环线程中调用（Medium 只能在事件循环线程创建）
	bool Start(LiveHub& hub, unsigned short port, const char* streamName, std::string& err);
	void Stop();

	bool IsRunning() const { return fServer != NULL; }
	RTSPServer* server() { return fServer; }
	const std::string& url() const { return fUrl; }
	const std::string& streamName() const { return fStreamName; }

private:
	RTSPServer* fServer;
	ServerMediaSession* fSms;
	std::string fUrl;
	std::string fStreamName;
};
