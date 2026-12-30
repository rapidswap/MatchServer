#pragma once

#include "IAccountStore.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>

class ISession;

enum class LoginState :uint8_t
{
	Connected,	// 접속만 함. Register/Login만 허용
	LoggingIn,	// 로그인 요청을 저장소에 보냄, 결과 대기 중
	LoggedIn,	// 로그인 완료, 게임 패킷 허용
	InWorld,	// 월드 선택 완료 (이후 방 패킷은 여기서만)
	Dedi,		// 데디 서버로 등록함. D2S_ 패킷만 허용, 로그인 타임아웃 제외.
};

// 플레이어가 어느 게임 서버(데디)에 있나. LoginState(로그인 단계)와 따로 본다.
enum class PlayerLocation : uint8_t
{
	None,			// 캐릭터 선택 화면 (어느 데디에도 없음).	
	TownPending,	// 마을 데디에 티켓을 넣는 중 ~ 도착 전.
	InTown,			// 마을 데디 PreLogin 통과 (D2S_PlayerJoined).
	InRaid,			// 레이드로 이동함.
	RaidRejoinPending,	// 끊겼던 레이드로 재입장 중 (레이드 데디 Ack 대기).
};

// 로그인이 끝난 상태인가 (LoggedIn 이후 단계 전부) 상태가 늘어나도 여기만 고친다.
inline bool IsLoggedIn(LoginState loginState)
{
	return loginState == LoginState::LoggedIn || loginState == LoginState::InWorld;
}

// 마을 안에서 다른 캐릭터로 바꾸는 중인 거래 (C2S_SwitchCharacter). requestId가 0이면 전환 중이 아니다.
// 전환 중 PlayerSession::character는 지금 향하는 캐릭터(대상, 복구 중에는 이전 캐릭터)이고, 이전 캐릭터와 마을 연결은 여기서 쥔다.
struct CharacterSwitch
{
	int32_t requestId = 0;
	CharacterInfo previous;							// 전환 전 캐릭터. 복구와 위치 갱신에 쓴다.
	uint64_t previousDediSessionId = 0;				// 이전 캐릭터가 있던 마을 데디.
	bool previousConnected = true;					// 이전 마을 연결이 살아 있다고 보는가 (D2S_PlayerLeft, 데디 끊김으로 false).
	bool travelIssued = false;						// 지금 목적지로 S2C_TravelToTown/Raid를 보냄.
	bool recovering = false;						// 이전 캐릭터를 새 마을 티켓으로 되돌리는 중. 여기서 실패하면 끝이다.
};

struct PlayerSession
{
	std::shared_ptr<ISession> session;
	LoginState state = LoginState::Connected;
	uint64_t accountId = 0;
	uint64_t worldId = 0;
	uint64_t roomId = 0;									// 0이면 방없음.
	CharacterInfo character;								// characterId == 0 이면 아직 안 고름.
	std::chrono::steady_clock::time_point connectedAt;		// 로그인 타임아웃 기준 (Add에서 기록)
	bool disconnecting = false;								// Disconnect 호출 후 OnDisconnected 전까지 후속 패킷 차단.
	bool authPending = false;								// 가입/로그인 결과 대기 중. 세션마다 한 번에 하나만 (해시가 느려서 DB 대기열이 쌓이지 않게).
	bool characterQueryPending = false;						// 캐릭터 목록/선택의 DB 결과 대기 중. 세션마다 한 번에 하나만.
	bool worldQueryPending = false;							// 월드 목록의 캐릭터 수를 DB에서 읽는 중.
	PlayerLocation location = PlayerLocation::None;
	PlayerLocation townFallbackLocation = PlayerLocation::None; // 마을 이동 실패 시 되돌아갈 위치 (캐릭선택=None, 레이드=InRaid).
	uint64_t townDediSessionId = 0;							// TownPending, InTown일 때의 마을 데디, 0이면 없음.
	bool townAcked = false;									// 마을 데디가 티켓 저장을 확인함 (TravelToTown 보냄).
	std::chrono::steady_clock::time_point townSentAt;		// ExpectPlayer 보낸 시각. Ack 뒤에는 TravelToTown 보낸 시각.
	std::string townTicket;									// Ack 전까지만 보관, TravelToTown에 실어 보내고 지운다.
	uint64_t raidDediSessionId = 0;							// InRaid일 때 들어간 레이드 데디. 클리어 후 방 링크가 지워져도 재입장할 곳.
	uint64_t raidMatchId = 0;								// InRaid일 때의 matchId. 클리어 후 방 matchId가 0이 돼도 재입장에 쓴다.
	std::string rejoinTicket;								// 재입장 Ack 전까지만 보관, TravelToRaid에 실어 보내고 지운다.
	std::chrono::steady_clock::time_point rejoinSentAt;		// 재입장 ExpectPlayer 보낸 시각. Ack 뒤에는 TravelToRaid 보낸 시각.
	bool rejoinAcked = false;								// 레이드 데디가 재입장 티켓을 받음 (TravelToRaid 보냄, 도착(D2S_PlayerJoined) 대기).
	std::deque<std::chrono::steady_clock::time_point> chatTimes; // 최근에 채팅을 보낸 시각 (도배 제한).
	uint64_t matchCheckId = 0;								// 수락 창이 떠 있는 매칭 (GameServer::matchChecks_의 키). 0이면 없음.
	CharacterSwitch characterSwitch;						// 마을 내 캐릭터 전환 거래.
};

class SessionManager
{
public:
	void Add(const std::shared_ptr<ISession>& session);
	void Remove(uint64_t sessionId);
	PlayerSession* Find(uint64_t sessionId); // 없으면 nullptr

	// 모든 세션을 돌며 fn(PlayerSession&) 호출. 원소를 보거나 고치는 것까지만 (추가/삭제 금지)
	// 템플릿이라 정의가 헤더에 있어야 한다
	template <typename F>
	void ForEach(F&& fn)
	{
		for (auto& [id, ps] : sessions_)
		{
			fn(ps);
		}
	}

	uint64_t FindSessionByAccount(uint64_t accountId); // 없으면 0
	void BindAccount(uint64_t sessionId, uint64_t accountId); // 같은 계정이 있으면 덮어쓴다.

private:
	std::unordered_map<uint64_t, PlayerSession> sessions_;
	
	std::unordered_map<uint64_t, uint64_t> byAccount_; // accountId->sessionId


};
