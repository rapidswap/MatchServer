#pragma once

#include "PacketDefs.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>

// 등록한 데디 한 대. 키는 sessionId (패킷, 끊김이 sessionId와 함께 오기 때문).
struct DediInfo
{
	uint64_t sessionId = 0;
	uint64_t serverId = 0;									// 서버가 발급하는 번호.
	std::string instanceId;									// 데디가 스스로 만든 고유 번호. 3차 재접속에서 같은 데디를 알아보는 데 쓴다.
	std::string ip;											// 클라가 접속할 주소 (데디가 설정으로 받은 값).
	uint16_t port = 0;										// 클라가 접속할 게임 포트(TCP 접속 포트와 다르게).
	std::string build;
	DediState state = DediState::Idle;
	uint32_t players = 0;
	std::chrono::steady_clock::time_point lastStatusAt;		// 마지막 하트비트. OnTick이 이걸 읽는다.
	uint64_t roomId = 0;									// 할당된 방 (Room.dediSessionId와 짝). 0이면 비어 있음.
	DediRole role = DediRole::Raid;
	uint16_t worldId = 0;	// 0 = 모든 월드 공용. town 데디만 0이 아닐 수 있다 (DESIGN 4-3).
	uint64_t launchId = 0;	// 실행기(DediLauncher)가 띄운 프로세스 번호. 0이면 수동 실행 데디.
};

class DediManager
{
public:
	// serverId를 발급해서 넣는다.
	DediInfo& Add(DediInfo info);
	DediInfo* Find(uint64_t sessionId);
	void Remove(uint64_t sessionId);

	// 할당 가능한 첫 데디(Idle이고 방에 묶이지 않았고 usable(dedi)가 true). 없으면 nullptr.
	// usable: 끊기는 중인 데디처럼 DediManager가 모르는 조건을 호출하는 쪽에서 거른다.
	template<typename F>
	DediInfo* FindIdle(F&& usable)
	{
		for (auto& [id, dedi] : dedis_)
		{
			if (IsIdleRaid(dedi) && usable(dedi))
			{
				return &dedi;
			}
		}
		return nullptr;
	}

	// FindIdle로 고를 수 있는 데디 수.
	template<typename F>
	size_t CountIdle(F&& usable) const
	{
		size_t count = 0;
		for (const auto& [id, dedi] : dedis_)
		{
			if (IsIdleRaid(dedi) && usable(dedi))
			{
				++count;
			}
		}
		return count;
	}

	// 입장시킬 마을 데디 (role=Town, 공용(0) 또는 같은 월드, usable(dedi)가 true, players 최소), 없으면 nullptr
	// players는 D2S_Status 기준이라 막 티켓을 받은 인원은 빠져 있다.
	template <typename F>
	DediInfo* FindTown(uint64_t worldId, F&& usable)
	{
		DediInfo* best = nullptr;
		for (auto& [id, dedi] : dedis_)
		{
			if (dedi.role != DediRole::Town || !usable(dedi))
			{
				continue;
			}

			if (dedi.worldId != 0 && dedi.worldId != worldId) // 다른 월드 전용 데디는 건너뜀.
			{
				continue;
			}

			if (best == nullptr || dedi.players < best->players)
			{
				best = &dedi;
			}
		}
		return best;
	}


	// 원소를 보거나 고치는 것까지만 (추가/삭제 금지)
	template<typename F>
	void ForEach(F&& fn)
	{
		for (auto& [id, dedi] : dedis_)
		{
			fn(dedi);
		}
	}

private:
	static bool IsIdleRaid(const DediInfo& dedi)
	{
		return dedi.role == DediRole::Raid && dedi.state == DediState::Idle && dedi.roomId == 0;
	}

	std::unordered_map<uint64_t, DediInfo> dedis_;
	uint64_t nextServerId_ = 1;
};
