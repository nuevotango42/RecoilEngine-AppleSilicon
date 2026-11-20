/* This file is part of the Spring engine (GPL v2 or later), see LICENSE.html */

// included first due to "WinSock.h has already been included" error on Windows
#include "System/Net/UDPConnection.h"
#include "System/Net/LocalConnection.h"

#include "NetProtocol.h"
#include "Net/AICommandLatency.h"
#include "Game/ClientSetup.h"
#include "Game/GlobalUnsynced.h"
#include "Sim/Misc/GlobalConstants.h"
#include "System/LoadSave/DemoRecorder.h"
// #include "System/Net/LocalConnection.h"
// #include "System/Net/UDPConnection.h"
#include "System/Net/UnpackPacket.h"
#include "System/Platform/Threading.h"
#include "System/Config/ConfigHandler.h"
#include "System/GlobalConfig.h"
#include "System/Log/ILog.h"
#include "System/SafeUtil.h"
#include "System/SpringFormat.h"

#include <algorithm>
#include <array>
#include <deque>
#include <unordered_map>

CONFIG(int, SourcePort).defaultValue(0);
CONFIG(bool, AICommandLatencyLog).defaultValue(false)
	.description("Log how many sim frames after it was given each of this client's Skirmish AI orders landed (one infolog line per 1800 frames). Only logs.");


CNetProtocol* clientNet = nullptr;

CNetProtocol::CNetProtocol() {
	static_assert(sizeof(serverConnMem) >= sizeof(netcode::UDPConnection), "");
	static_assert(sizeof(serverConnMem) >= sizeof(netcode::CLocalConnection), "");
	static_assert(sizeof(demoRecordMem) >= sizeof(CDemoRecorder), "");

	memset(serverConnMem, 0, sizeof(serverConnMem));
	memset(demoRecordMem, 0, sizeof(demoRecordMem));

	demoRecordPtr = new (demoRecordMem) CDemoRecorder();
}

CNetProtocol::~CNetProtocol()
{
	AICommandLatency::Flush();

	// when the client-server connection is deleted, make sure
	// the server cleans up its corresponding connection to the
	// client
	Send(CBaseNetProtocol::Get().SendQuit(__func__));
	Close(true);

	LOG("[NetProto::%s] %s",__func__, serverConnPtr->Statistics().c_str());

	spring::SafeDestruct(serverConnPtr);
	spring::SafeDestruct(demoRecordPtr);
}


void CNetProtocol::InitClient(std::shared_ptr<ClientSetup> clientSetup, const std::string& clientVersion, const std::string& clientPlatform)
{
	userName = clientSetup->myPlayerName;
	userPasswd = clientSetup->myPasswd;

	serverConnPtr = new (serverConnMem) netcode::UDPConnection(configHandler->GetInt("SourcePort"), clientSetup->hostIP, clientSetup->hostPort);
	serverConnPtr->Unmute();
	serverConnPtr->SendData(CBaseNetProtocol::Get().SendAttemptConnect(userName, userPasswd, clientVersion, clientPlatform, globalConfig.networkLossFactor));
	serverConnPtr->Flush(true);

	LOG("[NetProto::%s] connecting to IP %s on port %i using name %s", __func__, clientSetup->hostIP.c_str(), clientSetup->hostPort, userName.c_str());
}

void CNetProtocol::InitLocalClient()
{
	serverConnPtr = new (serverConnMem) netcode::CLocalConnection();
	serverConnPtr->Flush();

	LOG("[NetProto::%s] connecting to local server", __func__);
}


void CNetProtocol::AttemptReconnect(const std::string& myVersion, const std::string& myPlatform)
{
	netcode::UDPConnection conn(*serverConnPtr);

	conn.Unmute();
	conn.SendData(CBaseNetProtocol::Get().SendAttemptConnect(userName, userPasswd, myVersion, myPlatform, globalConfig.networkLossFactor, true));
	conn.Flush(true);

	LOG("[NetProto::%s] reconnecting to server... %ds", __func__, dynamic_cast<decltype(conn)*>(serverConnPtr)->GetReconnectSecs());
}


bool CNetProtocol::NeedsReconnect() {
	return serverConnPtr->NeedsReconnect();
}

bool CNetProtocol::CheckTimeout(int nsecs, bool initial) const {
	return serverConnPtr->CheckTimeout(nsecs, initial);
}

bool CNetProtocol::Connected() const
{
	return (serverConnPtr->GetDataReceived() > 0);
}

std::string CNetProtocol::ConnectionStr() const
{
	return serverConnPtr->GetFullAddress();
}

std::shared_ptr<const netcode::RawPacket> CNetProtocol::Peek(unsigned ahead) const
{
	// not called while client is loading
	// std::lock_guard<spring::spinlock> lock(serverConnMutex);
	return serverConnPtr->Peek(ahead);
}

void CNetProtocol::DeleteBufferPacketAt(unsigned index)
{
	// not called while client is loading
	// std::lock_guard<spring::spinlock> lock(serverConnMutex);
	return serverConnPtr->DeleteBufferPacketAt(index);
}


float CNetProtocol::GetPacketTime(int frameNum) const
{
	// startTime is not yet defined pre-simframe
	if (frameNum < 0)
		return gu->gameTime;

	return (gu->startTime + frameNum * INV_GAME_SPEED);
}


std::shared_ptr<const netcode::RawPacket> CNetProtocol::GetData(int frameNum)
{
	std::lock_guard<spring::spinlock> lock(serverConnMutex);
	std::shared_ptr<const netcode::RawPacket> ret = serverConnPtr->GetData();

	if (ret == nullptr)
		return ret;
	if (ret->data[0] == NETMSG_GAMEDATA)
		return ret;

	if (demoRecordPtr->IsValid())
		demoRecordPtr->SaveToDemo(ret->data, ret->length, GetPacketTime(frameNum));

	return ret;
}


void CNetProtocol::Send(const netcode::RawPacket* pkt) { Send(std::shared_ptr<const netcode::RawPacket>(pkt)); }
void CNetProtocol::Send(std::shared_ptr<const netcode::RawPacket> pkt)
{
	std::lock_guard<spring::spinlock> lock(serverConnMutex);
	serverConnPtr->SendData(pkt);
}


__FORCE_ALIGN_STACK__
void CNetProtocol::UpdateLoop()
{
	Threading::SetThreadName("heartbeat");

	while (keepUpdating) {
		Update();
		spring_msecs(100).sleep();
	}
}

void CNetProtocol::Update()
{
	// any call to clientNet->Send is unsafe while heartbeat thread exists, i.e. during loading
	std::lock_guard<spring::spinlock> lock(serverConnMutex);

	serverConnPtr->Update();
}

void CNetProtocol::Close(bool flush)
{
	std::lock_guard<spring::spinlock> lock(serverConnMutex);

	serverConnPtr->Close(flush);
}


// NOTE: has to use swap rather than assign because of Reset
void CNetProtocol::SetDemoRecorder(CDemoRecorder&& r) { std::swap(*demoRecordPtr, r); }
void CNetProtocol::ResetDemoRecorder() { SetDemoRecorder({}); }

unsigned int CNetProtocol::GetNumWaitingServerPackets() const { return (serverConnPtr->GetPacketQueueSize()); }
unsigned int CNetProtocol::GetNumWaitingPingPackets() const { return (serverConnPtr->GetNumQueuedPings()); }


namespace AICommandLatency {
	static constexpr int WINDOW_FRAMES = 1800;
	/// lateness in frames; the last bucket holds everything later
	static constexpr int MAX_LATE = 256;

	struct Histogram {
		std::array<uint64_t, MAX_LATE + 1> counts = {};
		uint64_t n = 0;
		uint64_t sum = 0;
		int max = 0;

		void Add(int late) {
			counts[std::clamp(late, 0, MAX_LATE)] += 1;
			n += 1;
			sum += std::max(late, 0);
			max = std::max(max, late);
		}
		int Quantile(double q) const {
			const uint64_t want = static_cast<uint64_t>(q * n);
			uint64_t seen = 0;
			for (int i = 0; i <= MAX_LATE; ++i) {
				if ((seen += counts[i]) > want)
					return i;
			}
			return MAX_LATE;
		}
		std::string Line() const {
			std::string hist;
			for (int i = 0; i <= MAX_LATE; ++i) {
				if (counts[i] == 0)
					continue;
				hist += spring::format("%s%d%s:%llu", hist.empty()? "": ",", i, (i == MAX_LATE)? "+": "", (unsigned long long) counts[i]);
			}
			return spring::format(
				"orders=%llu mean=%.2f p50=%d p90=%d p99=%d max=%d hist=%s",
				(unsigned long long) n, (n > 0)? (sum * 1.0 / n): 0.0, Quantile(0.5), Quantile(0.9), Quantile(0.99), max, hist.c_str()
			);
		}
	};

	static spring::mutex latencyMutex;
	static int enabled = -1; // -1: config not read yet
	/// the frames each packet still in flight was sent in, by its bytes (the
	/// server relays an AI order packet unchanged)
	static std::unordered_map<std::string, std::deque<int>> inFlight;
	static Histogram window;
	static Histogram total;
	static int windowStart = 0;
	static uint64_t unmatched = 0;

	static bool Enabled() {
		if (enabled < 0)
			enabled = configHandler->GetBool("AICommandLatencyLog")? 1: 0;
		return (enabled > 0);
	}

	static void LogWindow(int end) {
		if (window.n > 0)
			LOG("[AICommandLatency] frames %d-%d: %s", windowStart, end, window.Line().c_str());
		window = {};
	}

	void Sent(const netcode::RawPacket& pkt, int frameNum) {
		if (!Enabled())
			return;

		std::lock_guard<spring::mutex> lock(latencyMutex);
		inFlight[std::string(reinterpret_cast<const char*>(pkt.data), pkt.length)].push_back(frameNum);
	}

	void Landed(const netcode::RawPacket& pkt, int landFrame) {
		if (!Enabled())
			return;

		std::lock_guard<spring::mutex> lock(latencyMutex);
		const auto it = inFlight.find(std::string(reinterpret_cast<const char*>(pkt.data), pkt.length));
		if (it == inFlight.end()) {
			// another client's order (a player's own Lua-given AI order is not counted)
			unmatched += 1;
			return;
		}
		const int sentFrame = it->second.front();
		it->second.pop_front();
		if (it->second.empty())
			inFlight.erase(it);

		while (landFrame >= windowStart + WINDOW_FRAMES) {
			LogWindow(windowStart + WINDOW_FRAMES - 1);
			windowStart += WINDOW_FRAMES;
		}
		window.Add(landFrame - sentFrame);
		total.Add(landFrame - sentFrame);
	}

	void Flush() {
		if (enabled <= 0)
			return;

		std::lock_guard<spring::mutex> lock(latencyMutex);
		LogWindow(windowStart + WINDOW_FRAMES - 1);
		size_t pending = 0;
		for (const auto& p: inFlight)
			pending += p.second.size();
		LOG("[AICommandLatency] total: %s unmatched=%llu still_in_flight=%llu", total.Line().c_str(), (unsigned long long) unmatched, (unsigned long long) pending);
	}
}
