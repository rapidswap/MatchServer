#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include "logic/IAccountStore.h"


class MemoryAccountStore :public IAccountStore
{
public:
	virtual void Register(std::string loginId, std::string password, RegisterCallback cb) override;
	virtual void Login(std::string loginId, std::string password, LoginCallback cb) override;

	virtual void ListCharacters(uint64_t accountId, uint16_t worldId, CharacterListCallback cb) override;

	virtual void SaveTownPosition(uint64_t characterId, TownPosition pos) override;

	virtual void SaveRaidClear(RaidClearRecord record, RaidClearCallback cb) override;

private:

	struct Account
	{
		uint64_t id = 0;

		std::string password;
	};

	std::unordered_map<std::string, Account>accounts_;
	uint64_t nextId_ = 1;
};