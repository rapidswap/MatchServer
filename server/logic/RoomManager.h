#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

constexpr size_t kMaxRoomMembers = 4;
constexpr size_t kMaxRoomTitleLen = 64; // 한글 21자.

// 방 멤버 한 명. 선택할 때 세션에 저장한 캐릭터 정보를 복사해 둔다.
struct RoomMember
{
	uint64_t sessionId = 0;			// 패킷 보낼 때 세션을 찾는 키. 클라에는 보내지 않는다.
	uint64_t characterId = 0;
	std::string name;
	uint8_t classId = 0;
	uint16_t level = 1;
	uint64_t worldId = 0;			// 표시용 (방은 월드 공용).
};

struct Room
{
	uint64_t roomId = 0;
	std::string title;
	uint64_t hostSessionId = 0;
	std::vector<RoomMember> members;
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

private:
	std::unordered_map<uint64_t, Room> rooms_;
	uint64_t nextRoomId_ = 1;
};