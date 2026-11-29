#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include "logic/IAccountStore.h"


class MemoryAccountStore :public IAccountStore
{
public:
	void Register(std::string loginId, std::string password, RegisterCallback cb) override;
	void Login(std::string loginId, std::string password, LoginCallback cb) override;

private:

	struct Account
	{
		uint64_t id = 0;
		std::string password;
	};

	std::unordered_map<std::string, Account>accounts_;
	uint64_t nextId_ = 1;
};