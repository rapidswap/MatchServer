#include "MemoryAccountStore.h"

void MemoryAccountStore::Register(std::string loginId, std::string password, RegisterCallback cb)
{
	if (accounts_.contains(loginId))
	{
		cb(AuthResult::IdTaken);
		return;
	}

	const uint64_t id = nextId_++;
	accounts_.emplace(std::move(loginId), Account{ id,std::move(password) });

	spdlog::info("[AccountStore] registered accountId={}", id);
	cb(AuthResult::Ok);
}

void MemoryAccountStore::Login(std::string loginId, std::string password, LoginCallback cb)
{
	auto it = accounts_.find(loginId);
	if (it == accounts_.end() || it->second.password != password)
	{
		cb(AuthResult::WrongCredentials, {});
		return;
	}

	const Account& acc = it->second;
	spdlog::info("[AccountStore] login accountId={}", acc.id);
	cb(AuthResult::Ok, AccountInfo{ acc.id });
}

void MemoryAccountStore::ListCharacters(uint64_t accountId, uint16_t worldId, CharacterListCallback cb)
{
	(void)accountId;
	(void)worldId;
	cb(AuthResult::Ok, {}); // 메모리 저장소는 캐릭터를 만들지 않는다(테스트용).
}

void MemoryAccountStore::SaveTownPosition(uint64_t characterId, TownPosition pos)
{
	(void)characterId;
	(void)pos; // 메모리 저장소는 캐릭터가 없으므로 위치도 저장하지 않는다(테스트용).
}

void MemoryAccountStore::SaveRaidClear(RaidClearRecord record, RaidClearCallback cb)
{
	(void)record;
	cb({}); // 저장하지 않는다(테스트용).
}
