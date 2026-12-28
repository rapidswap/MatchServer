#pragma once
#include <cstdint>
#include <optional>
#include <string>

// DB 접속 정보. config/local.json의 "db" 객체에서 읽는다 (커밋 안 하는 파일).
// password는 로그에 절대 찍지 않는다.
struct DbConfig
{
	std::string host;
	uint16_t port = 3306;
	std::string user;
	std::string password;
	std::string database;
};

// 파일이 없거나 형식이 틀리면 에러 로그를 남기고 nullopt.
std::optional<DbConfig> LoadDbConfig(const std::string& path);

// config/local.json의 "raidLauncher" 객체. exePath가 비어 있으면 자동 실행을 쓰지 않는다.
struct RaidLauncherConfig
{
	std::string exePath;											// ExpeditionKamen.exe 경로. 비어 있으면 자동 실행 안 함.
	std::string mapPath="/Game/ExpeditionKamen/Maps/L_Raid";
	std::string publicIp="127.0.0.1";								// 외부에서 접속할 수 있는 IP. 비어 있으면 자동 실행 안 함.
	std::string matchServerAddr = "127.0.0.1:7777";					// 매치 서버 주소. 비어 있으면 자동 실행 안 함.

	uint16_t portMin = 7780;										// 레이드 데디 포트 풀 시작 (마을 데디와 겹치지 않게).
	uint16_t portMax = 7789;										// 레이드 데디 포트 풀 끝(포함).
	uint32_t maxInstances = 4;										// 동시에 실행할 수 있는 레이드 데디 최대 개수. 0이면 제한 없음.
	uint32_t bootTimeoutSec = 60;									// 프로세스 실행 후 D2S_Register 대기 제한

	bool Enabled() const { return !exePath.empty(); }
};


// config/local.json의 게임 설정. 항목이 없으면 안전한 기본값을 쓴다 (서버는 뜬다).
struct GameConfig
{
	std::optional<std::string> dediKey;	// "dedi"."key". 없으면 데디 등록 전부 거절. 값은 로그에 찍지 않는다.
	uint32_t minMembersToStart = 2;		// "raid"."minMembersToStart" (1~4). 개발 중엔 1
	bool weeklyLock = true;				// "raid"."weeklyLock". 이번 주에 깬 캐릭터의 레이드 시작·매칭을 막는다. 개발 중 반복 테스트할 때 false
	uint32_t readyCheckSec = 0;			// "raid"."readyCheckSec" (0~600). 파티방 시작 때 멤버 수락 제한 시간. 0이면 묻지 않고 바로 시작.
	uint32_t matchQuickAfterSec = 10;	// "matching"."quickAfterSec". 이만큼 기다리면 빠른 매칭. 테스트용으로 줄인 값, 원래 120.
	uint32_t matchAcceptSec = 20;		// "matching"."acceptSec". 수락 제한 시간.

	RaidLauncherConfig raidLauncher;	// "raidLauncher". 비어 있으면 자동 실행 비활성.
};

GameConfig LoadGameConfig(const std::string& path);
