/* This file is part of the Spring engine (GPL v2 or later), see LICENSE.html */

#ifndef AI_COMMAND_LATENCY_H
#define AI_COMMAND_LATENCY_H

namespace netcode
{
	class RawPacket;
}

/**
 * AICommandLatencyLog (default off): how many sim frames after it was given
 * each of this client's Skirmish AI orders landed. An order lands in frame F
 * when the client executes it just before simulating F; one given while
 * simulating frame N that lands in N+1 is 1 frame late, the least possible.
 * Written to the infolog as one line per 1800 frames and a total at the end.
 * Only logs.
 */
namespace AICommandLatency {
	/// an AI order packet this client sends while simulating frame frameNum
	void Sent(const netcode::RawPacket& pkt, int frameNum);
	/// an AI order packet read back from the server; landFrame is the frame it is executed before
	void Landed(const netcode::RawPacket& pkt, int landFrame);
	/// log what has not been logged yet
	void Flush();
}

#endif // AI_COMMAND_LATENCY_H
