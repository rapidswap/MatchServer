#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "PacketDefs.h"

struct AccountInfo
{
	uint64_t accountId = 0;
};

// characters 테이블 한 행. 순서와 타입은  V002 스키마를 따른다.
struct CharacterInfo
{
	uint64_t characterId = 0;
	uint8_t slot = 0;			// 0~3
	uint8_t classId = 0;		// 1~4
	std::string name;			// UTF-8
	uint16_t level = 1;			
};

class IAccountStore
{
public:
	using RegisterCallback = std::function<void(AuthResult)>;
	using LoginCallback = std::function<void(AuthResult, AccountInfo)>;
	using CharacterListCallback = std::function<void(AuthResult, std::vector<CharacterInfo>)>;

	virtual ~IAccountStore() = default;

	// 약속: cb는 반드시 로직 스레드에서 호출된다.
	virtual void Register(std::string loginId, std::string password, RegisterCallback cb) = 0;
	virtual void Login(std::string loginId, std::string password, LoginCallback cb) = 0;

	// accounId는 호출하는 쪽(GameServer)이 세션에서 꺼낸 값만 넘긴다.
	virtual void ListCharacters(uint64_t accountId, CharacterListCallback cb) = 0;
};
