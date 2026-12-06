#include "DediManager.h"

DediInfo& DediManager::Add(DediInfo info)
{
	info.serverId = nextServerId_++;
	const uint64_t sessionId = info.sessionId;

	auto [it, inserted] = dedis_.insert_or_assign(sessionId, std::move(info));
	return it->second;
}

DediInfo* DediManager::Find(uint64_t sessionId)
{
	auto it = dedis_.find(sessionId);
	if (it == dedis_.end())
	{
		return nullptr;
	}

	return &it->second;
}

void DediManager::Remove(uint64_t sessionId)
{
	dedis_.erase(sessionId);
}

DediInfo* DediManager::FindIdle()
{
	for (auto& [id, dedi] : dedis_)
	{
		if (dedi.state == DediState::Idle && dedi.roomId == 0)
		{
			return &dedi;
		}
	}
	return nullptr;
}
