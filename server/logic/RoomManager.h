#pragma once

#include "PacketDefs.h"
#include "IAccountStore.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

constexpr size_t kMaxRoomMembers = 4;
constexpr size_t kMaxRoomTitleLen = 64; // 한글 21자.
constexpr size_t kMaxJoinRequest = 3;	// 한 사람이 동시에 신청할 수 있는 방 수.
constexpr size_t kMaxRoomJoinRequests = 20; // 방 하나의 대기 목록 최대 (RoomUpdate 본문 16KB 제한).
constexpr size_t kMaxRoomListCount = 50;	// 목록 한 번에 보내는 방 수.
constexpr size_t kMaxRoomListBytes = 15 * 1024; // 목록 본문 제한. 16KB(kMaxBodySize)를 넘으면 응답을 못 보내므로 여유를 둔다.

// 방 멤버 한 명. 선택할 때 세션에 저장한 캐릭터 정보를 복사해 둔다.
struct RoomMember
{
	uint64_t sessionId = 0;			// 패킷 보낼 때 세션을 찾는 키. 클라에는 보내지 않는다.
	uint64_t characterId = 0;
	std::string name;
	uint8_t classId = 0;
	uint16_t level = 1;
	uint64_t worldId = 0;			// 표시용 (방은 월드 공용).
	bool disconnected = false;		// 레이드 중 끊김. 이때 sessionId는 0.
	uint64_t raidDediSessionId = 0; // 끊길 때 있던 레이드 데디.
	uint64_t raidMatchId = 0;		// 끊길 때 있던 레이드의 matchId.
};

struct Room
{
	uint64_t roomId = 0;
	std::string title;
	uint64_t hostSessionId = 0;
	std::vector<RoomMember> members;
	std::vector<RoomMember> joinRequests; // 방장의 응답을 기다리는 신청자, 신청 순서. Waiting, ReadyCheck일 때만 있다 (ReadyCheck에서는 답할 수 없고, 시작되면 전부 거절).

	// 레이드 시작. BeginStart / ResetStart에서만 바꾼다.
	RoomState state = RoomState::Waiting;
	uint64_t matchId = 0;								// 0이면 진행 중인 시작 없음.
	uint64_t dediSessionId = 0;							// 할당한 데디 (DediInfo.roomId와 짝).
	uint64_t launchId = 0;								// 실행기가 띄운 레이드 데디 번호. dediSessionId == 0이면 부팅 대기 중. 0이면 수동 실행 데디.

	uint64_t readyCheckId = 0;							// 지금 준비 확인 번호. 0 = 없음. BeginReadyCheck / EndReadyCheck에서만 바꾼다.
	std::vector<uint64_t> readyAccepted;				// 수락한 characterId.

	std::chrono::steady_clock::time_point startedAt;	// 준비 확인 제한 시간, Ack 5초·도착 70초 기준
	bool acked = false;
	bool inCombat = false;								// 레이드 데디가 보고한 전투 여부 (D2S_Status "phase"). InGame일 때만 의미. false(정비소)면 나가기 허용.
	std::unordered_map<uint64_t, std::string> tickets;	// characterId -> ticket. Travel 보낸 뒤 비운다.
	std::vector<RaidClearMember> starters;				// 이번 레이드를 같이 시작한 사람. 도중에 끊기거나 나가도 남아 클리어로 기록된다.
};

class RoomManager
{
public:
	// 새 ID를 발급하고 방장은 첫 멤버로 넣는다.
	Room& Create(std::string title, RoomMember host);
	Room* Find(uint64_t roomId); // 없으면 nullptr
	void Remove(uint64_t roomId);

	template<typename F>
	void ForEach(F&& fn) const
	{
		for (const auto& [id, room] : rooms_)
		{
			fn(room);
		}
	}

	// OnTick에서 방 상태를 보고 고칠 때 (추가/삭제 금지).
	template<typename F>
	void ForEach(F&& fn)
	{
		for (auto& [id, room] : rooms_)
		{
			fn(room);
		}
	}

private:
	std::unordered_map<uint64_t, Room> rooms_;
	uint64_t nextRoomId_ = 1;
};