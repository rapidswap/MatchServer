#include "RoomManager.h"

Room& RoomManager::Create(std::string title, RoomMember host)
{
	const uint64_t roomId = nextRoomId_++;

	Room room;
	room.roomId = roomId;
	room.title = std::move(title);
	room.hostSessionId = host.sessionId;
	room.members.push_back(std::move(host));

	auto [it, inserted] = rooms_.emplace(roomId, std::move(room));
	return it->second;
}

Room* RoomManager::Find(uint64_t roomId)
{
	auto it = rooms_.find(roomId);
	if (it == rooms_.end())
	{
		return nullptr;
	}
	return &it->second;
}

void RoomManager::Remove(uint64_t roomId)
{
	rooms_.erase(roomId);
}
