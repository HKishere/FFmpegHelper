// RtspServerHost.cpp
#include "RtspServerHost.h"

#include <stdio.h>

H264LiveServerMediaSubsession* H264LiveServerMediaSubsession::createNew(UsageEnvironment& env, LiveHub& hub, unsigned estBitrateKbps)
{
	return new H264LiveServerMediaSubsession(env, hub, estBitrateKbps);
}

H264LiveServerMediaSubsession::H264LiveServerMediaSubsession(UsageEnvironment& env, LiveHub& hub, unsigned estBitrateKbps)
	: OnDemandServerMediaSubsession(env, False /* reuseFirstSource：每个客户端一条源 */),
	  fHub(hub), fEstBitrateKbps(estBitrateKbps)
{
}

H264LiveServerMediaSubsession::~H264LiveServerMediaSubsession()
{
}

FramedSource* H264LiveServerMediaSubsession::createNewStreamSource(unsigned /*clientSessionId*/, unsigned& estBitrate)
{
	estBitrate = fEstBitrateKbps;
	// 自己投递的是“一个 NAL 一次”的离散数据，所以用 DiscreteFramer 包一层
	H264LiveSource* src = H264LiveSource::createNew(envir(), fHub);
	return H264VideoStreamDiscreteFramer::createNew(envir(), src);
}

RTPSink* H264LiveServerMediaSubsession::createNewRTPSink(Groupsock* rtpGroupsock, unsigned char rtpPayloadTypeIfDynamic, FramedSource* /*inputSource*/)
{
	ByteBuf sps, pps;
	fHub.getParameterSets(sps, pps);
	if (sps.empty() || pps.empty())
	{
		printf("[rtsp] SPS/PPS not ready, client will start without sprop-parameter-sets\n");
	}
	return H264VideoRTPSink::createNew(envir(), rtpGroupsock, rtpPayloadTypeIfDynamic,
		sps.empty() ? NULL : sps.data(), (unsigned)sps.size(),
		pps.empty() ? NULL : pps.data(), (unsigned)pps.size());
}

RtspServerHost::RtspServerHost()
	: fServer(NULL), fSms(NULL)
{
}

RtspServerHost::~RtspServerHost()
{
	Stop();
}

bool RtspServerHost::Start(LiveHub& hub, unsigned short port, const char* streamName, std::string& err)
{
	UsageEnvironment& env = hub.envir();
	if (fServer != NULL) return true;

	fServer = RTSPServer::createNew(env, port, NULL, 65);
	if (fServer == NULL)
	{
		err = std::string("RTSPServer::createNew failed on port ") + std::to_string(port)
			+ " (port in use?) " + env.getResultMsg();
		return false;
	}

	fStreamName = streamName;
	fSms = ServerMediaSession::createNew(env, streamName, streamName,
		"Camera live stream (H.264)", False /* SSM */);
	// 必现一个问题：没有 subsession 时 DESCRIBE 会返回 404，先 AddTrack 再对外服务
	fSms->addSubsession(H264LiveServerMediaSubsession::createNew(env, hub, 2000));
	fServer->addServerMediaSession(fSms);

	char* url = fServer->rtspURL(fSms);
	if (url != NULL)
	{
		fUrl = url;
		delete[] url;
	}
	printf("[rtsp] serving %s (stream name: %s)\n", fUrl.c_str(), streamName);
	return true;
}

void RtspServerHost::Stop()
{
	if (fServer != NULL)
	{
		fServer->removeServerMediaSession(fSms);
		Medium::close(fServer);
		fServer = NULL;
		fSms = NULL;
	}
}
