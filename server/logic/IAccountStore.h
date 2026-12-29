#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <optional>
#include "PacketDefs.h"

struct AccountInfo
{
	uint64_t accountId = 0;
};

// 마을 위치 (언리얼 좌표. cm / 도)
struct TownPosition
{
	float x = 0.0f;
	float y = 0.0f;
	float z = 0.0f;
	float yaw = 0.0f;
};

// characters 테이블 한 행. 순서와 타입은  V002 스키마를 따른다.
struct CharacterInfo
{
	uint64_t characterId = 0;
	uint16_t worldId = 0;				 // World.h의 kWorlds
	uint8_t slot = 0;					 // 0~3 (월드마다)
	uint8_t classId = 0;				 // 1~4
	std::string name;					 // UTF-8
	uint16_t level = 1;			
	std::optional<TownPosition> townPos; // 없으면 저장 위치 없음.
	int64_t lastClearAt = 0;			 // 마지막 레이드 클리어 시각 (유닉스 초). 0이면 없음.
};

// 클리어한 캐릭터. 이름과 클래스는 그때 값.
struct RaidClearMember
{
	uint64_t characterId = 0;
	uint8_t classId = 0;
	std::string name;
};

// 파티 한 번의 클리어.
struct RaidClearRecord
{
	int64_t clearedAt = 0; // 유닉스 초.
	std::vector<RaidClearMember> members;
};

struct RaidClearSaveResult
{
	bool saved = false;
	bool isFirst = false;		 // 이번 클리어가 전 서버 최초.
	RaidClearRecord firstClear;	 // 전 서버 최초 기록. 못 읽었으면 members가 비어 있다.
};

class IAccountStore
{
public:
	using RegisterCallback = std::function<void(AuthResult)>;
	using LoginCallback = std::function<void(AuthResult, AccountInfo)>;
	using CharacterListCallback = std::function<void(AuthResult, std::vector<CharacterInfo>)>;
	using RaidClearCallback = std::function<void(RaidClearSaveResult)>;

	virtual ~IAccountStore() = default;

	// 약속: cb는 반드시 로직 스레드에서 호출된다.
	virtual void Register(std::string loginId, std::string password, RegisterCallback cb) = 0;
	virtual void Login(std::string loginId, std::string password, LoginCallback cb) = 0;

	// accounId는 호출하는 쪽(GameServer)이 세션에서 꺼낸 값만 넘긴다.
	// worldId가 0이면 모든 월드의 캐릭터를 돌려준다. 0이 아니면 그 월드 것만 돌려주고, 하나도 없으면 4개를 만들어 돌려준다.
	virtual void ListCharacters(uint64_t accountId, uint16_t worldId, CharacterListCallback cb) = 0;

	// 결과를 돌려주지 않는다. 실패하면 DB 스레드에서 에러 로그만 남고 이전 위치가 유지된다.
	virtual void SaveTownPosition(uint64_t characterId, TownPosition pos) = 0;

	// 클리어를 저장하고 전 서버 최초 기록을 돌려준다.
	virtual void SaveRaidClear(RaidClearRecord record, RaidClearCallback cb) = 0;
};
