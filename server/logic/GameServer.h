#pragma once
#include "net/INetworkHandler.h"
#include "SessionManager.h"
#include "RoomManager.h"
#include "MatchQueue.h"
#include "DediManager.h"
#include "DediLauncher.h"
#include "db/DbConfig.h"

#include <chrono>
#include <optional>
#include <string>
#include <unordered_map>
#include <nlohmann/json.hpp>

class IAccountStore;

class GameServer :public INetworkHandler
{
public:
	explicit GameServer(IAccountStore& store, GameConfig gameConfig)
		: store_(store)
		, gameConfig_(std::move(gameConfig))
		, launcher_(gameConfig_.raidLauncher, gameConfig_.dediKey)
		, matchQueue_(std::chrono::seconds(gameConfig_.matchQuickAfterSec))
	{}

	void OnConnected(std::shared_ptr<ISession> session) override;
	void OnPacket(std::shared_ptr<ISession> session, PacketId id, std::vector<uint8_t> body) override;
	void OnDisconnected(std::shared_ptr<ISession> session) override;

	void OnTick(std::chrono::steady_clock::time_point now);

private:
	void HandleLogin(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	void HandleRegister(const std::shared_ptr<ISession>& session, const nlohmann::json& req);

	void HandleCharacterList(const std::shared_ptr<ISession>& session);
	void HandleWorldList(const std::shared_ptr<ISession>& session);
	void HandleSelectWorld(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	void HandleSelectCharacter(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	// 마을 안 캐릭터 전환 요청 (C2S_SwitchCharacter).
	void HandleSwitchCharacter(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	// 처음 고르기(switchRequestId 0)와 마을 안 전환이 공유하는 검사와 DB 조회.
	void RequestCharacterSelect(const std::shared_ptr<ISession>& session, uint64_t characterId, int32_t switchRequestId);
	// 승인된 전환 시작: accepted를 보낸 뒤 방·매칭을 정리하고 대상 캐릭터로 이동을 시작한다. 이전 마을 연결은 도착이 확인된 뒤에만 내보낸다.
	void BeginCharacterSwitch(PlayerSession& playerSession, int32_t switchRequestId, CharacterInfo target);
	// 지금 목적지(마을 또는 레이드 재입장) 이동이 실패했다. 도착 전이고 이전 마을이 살아 있으면 그대로 되돌리고,
	// 아니면 이전 캐릭터를 새 마을 티켓으로 복구한다. 복구가 실패하면 종료(failed). 호출하는 쪽이 목적지 위치 상태(ClearTown, 레이드 자리)를 먼저 정리한다.
	void HandleSwitchTravelFailed(PlayerSession& playerSession, std::optional<TownEnterFailReason> townReason);
	// 목적지 도착(D2S_PlayerJoined) 확인: 이전 마을 연결을 내보내고 completed를 보낸다.
	void CompleteCharacterSwitch(PlayerSession& playerSession, uint64_t arrivalDediSessionId);
	// 클라 끊김·중복 로그인: 이전 마을 연결이 남아 있으면 내보내고 거래를 버린다 (응답 없음).
	void AbandonCharacterSwitch(PlayerSession& playerSession, KickReason reason);
	// 이 마을 데디에 이전 캐릭터를 두고 있는 전환 중인 세션. 없으면 nullptr.
	PlayerSession* FindSwitchPrevious(uint64_t dediSessionId, uint64_t characterId);

	void HandleRoomList(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	void HandleCreateRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req);

	void HandleJoinRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	void HandleLeaveRoom(const std::shared_ptr<ISession>& session);
	void HandleAnswerJoinRequest(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	void HandleCancelJoinRequest(const std::shared_ptr<ISession>& session, const nlohmann::json& req);

	void HandleStartRaid(const std::shared_ptr<ISession>& session);
	// 새 레이드를 맡길 수 있는 연결인가 (끊기는 중이 아닌가).
	bool IsDediUsable(const DediInfo& dedi);
	// 쓸 수 있는 빈 레이드 데디. 없으면 nullptr. 끊기는 중인 데디는 고르지 않는다.
	DediInfo* FindIdleRaidDedi();
	// 레이드 서버를 구해 방을 Starting으로 바꾼다. 방장 시작과 매칭 시작에서 공용. Ok가 아니면 방은 그대로다.
	// 클라에 알리는 것은 호출한 쪽이 한다.
	StartRaidResult TryStartRaid(Room& room);

	// 이번 주(수요일 06시 이후)에 이미 클리어한 캐릭터인가. 설정으로 껐으면 항상 false.
	bool IsRaidLocked(const CharacterInfo& character) const;
	// 이번 주에 이미 클리어한 접속 중인 멤버. 비어 있으면 시작해도 된다.
	std::vector<uint64_t> FindRaidLockedMembers(const Room& room);
	// 아직 앞선 레이드 안에 있거나 이동 중인 멤버가 있는가.
	bool HasBusyMember(const Room& room);
	// 클리어 기록: 같이 시작한 사람 모두를 잠그고 DB에 저장한다. 저장이 끝나면 레이드 안의 사람에게 S2C_RaidCleared.
	void RecordRaidClear(const Room& room);

	// 준비 확인: 방장이 시작하면 접속 중인 멤버에게 수락을 받는다 (raid.readyCheckSec가 0이면 쓰지 않는다).
	void HandleReadyResponse(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	// 방을 ReadyCheck로 바꾸고 전원에게 수락 창을 띄운다. 방장은 수락한 것으로 친다.
	void BeginReadyCheck(Room& room);
	// 준비 확인을 끝내고 방을 Waiting으로 되돌린다. 클라에는 알리지 않는다.
	void EndReadyCheck(Room& room);
	// 준비 확인 취소. characterIds는 취소의 원인이 된 멤버. 전원에게 StartCancelled + RoomUpdate(Waiting). ReadyCheck가 아니면 아무것도 안 한다.
	void CancelReadyCheck(Room& room, CancelReason reason, const std::vector<uint64_t>& characterIds);
	// 매 틱: 수락 시간 초과.
	void TickReadyChecks(std::chrono::steady_clock::time_point now);

	void HandleChat(const std::shared_ptr<ISession>& session, const nlohmann::json& req);

	void HandleStartMatching(const std::shared_ptr<ISession>& session);
	void HandleCancelMatching(const std::shared_ptr<ISession>& session);
	void HandleAnswerMatch(const std::shared_ptr<ISession>& session, const nlohmann::json& req);

	// 데디 패킷 라우팅. 상태와 패킷이 맞지 않으면 끊는다.
	void HandleDediPacket(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, PacketId packetId, const std::vector<uint8_t>& body);
	void HandleDediRegister(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediStatus(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);

	void HandleDediAllocateAck(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediResult(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);

	void HandleEnterTown(const std::shared_ptr<ISession>& session);
	// req: 본문 JSON (비었거나 없으면 널). 전환 중에는 {switchRequestId, characterId}가 현재 전환과 맞는 실패 보고만 받는다.
	void HandleTownEnterFailed(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	void HandleLeaveRaid(const std::shared_ptr<ISession>& session);

	void HandleDediExpectAck(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediPlayerJoined(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediPlayerLeft(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	
	void HandleDediPlayerPos(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void SaveTownPositionFrom(const DediInfo& dedi, uint64_t characterId, const nlohmann::json& req);

	// 방에서 빼는 공용 처리 (퇴장 패킷, 연결 끊김 둘 다 여기로). 본인에게 따로 응답하지 않는다 (시작 중이면 CancelStart의 StartCancelled는 본인도 받는다).
	void LeaveRoom(PlayerSession& playerSession);
	// 방 소속을 바꾸고(0 = 방 없음), 마을에 있으면 마을 데디에 알린다.
	void SetRoomId(PlayerSession& playerSession, uint64_t roomId);
	// 이 세션의 입장 신청을 모든 방에서 지우고 그 방들에 알린다 (방에 들어감, 끊김, 캐릭터 변경).
	void RemoveJoinRequests(uint64_t sessionId);
	// 방의 입장 신청을 전부 거절한다 (꽉 참, 레이드 시작, 방 사라짐).
	void RejectAllJoinRequests(Room& room, RoomResult reason);
	// 레이드 중(InRaid) 끊기면 방에서 빼지 않고 자리를 남긴다. 남겼으면 true, 아니면 false (호출한 쪽이 LeaveRoom).
	// 방을 먼저 나간 사람(자리 없음)도 레이드 데디에 S2D_Kick(reason)을 보내 게임 연결을 끊고, 빈 레이드면 끝낸다.
	bool KeepRaidMemberOnDisconnect(PlayerSession& playerSession, KickReason reason);
	// 레이드 중인 레이드 데디인가 (MatchServer 연결만 잃고 재접속을 기다리는 데디 포함).
	bool IsRaidDediInGame(uint64_t dediSessionId);
	// 방 안의 내 자리를 오프라인 자리(sessionId 0, disconnected)로 바꾸고 세션은 방 밖으로. 돌아갈 레이드(dedi, match)를 자리에 기록한다.
	// 방장이었으면 접속자 중 첫 멤버에게 넘긴다. 자리가 없으면 false.
	bool MakeMemberOffline(PlayerSession& playerSession, uint64_t raidDediSessionId, uint64_t raidMatchId);
	// 이 레이드 데디가 끝났다(Idle, 끊김): 그 데디를 가리키는 오프라인 자리의 레이드 링크만 지운다. 자리는 다시 들어올 때까지 남는다.
	// 접속자가 한 명도 없는 방은 지운다.
	void RemoveDisconnectedMembers(uint64_t dediSessionId);
	// 이 캐릭터의 오프라인 자리가 남아 있는가. 있으면 마을 입장(TryRejoinRaid)으로 되찾기 전에는 다른 방에 들어갈 수 없다.
	bool HasOfflineSeat(uint64_t characterId);
	// 이 캐릭터의 오프라인 자리가 있으면 되찾는다(방 소속 복구). 그 자리의 레이드가 진행 중(InGame)이면 재입장을 시작하고 true,
	// 아니면 false (호출한 쪽이 마을로, 파티에 포함된 채로). 자리가 없어도 false.
	bool TryRejoinRaid(PlayerSession& playerSession);
	// 레이드 데디의 D2S_ExpectAck (재입장 응답).
	void HandleRaidRejoinAck(DediInfo& dedi, const nlohmann::json& req);
	// 재입장 실패: 파티 자리는 둔 채 원래 요청(EnterTown)대로 마을로 보낸다.
	// sendToTown=false: 클라가 이동 실패(62)를 보고한 경우. 클라 UI는 이미 캐릭터 선택으로 돌아갔으므로 마을로 보내지 않고,
	// 오프라인 자리로 되돌려 다음 입장 때 다시 재입장을 시도하게 한다. 끊기는 중이어도 같다.
	void FailRaidRejoin(PlayerSession& playerSession, bool sendToTown = true);
	// 레이드 데디의 D2S_PlayerJoined (재입장한 플레이어 도착). 받아야 InRaid가 된다.
	void HandleRaidPlayerJoined(DediInfo& dedi, const nlohmann::json& req);
	// 이 레이드 데디 안에 접속한 사람(InRaid, 재입장 중, 마을로 가는 중)이 없으면 S2D_Cancel{matchId}를 보내 바로 끝낸다. 오프라인 자리는 세지 않는다.
	// exceptSessionId: 빼고 셀 세션 (지금 끊기거나 재입장에 실패한 세션). matchId는 방이 아니라 세션에서 받는다 (클리어 뒤 방은 matchId 0).
	void EndRaidIfEmpty(uint64_t raidDediSessionId, uint64_t raidMatchId, uint64_t exceptSessionId = 0);
	// 방 멤버 전원에게 보낸다. exceptSessionId는 빼고 (0이면 모두).
	void BroadcastRoom(const Room& room, PacketId packetId, const nlohmann::json& json, uint64_t exceptSessionId = 0);

	// 방,데디를 시작 상태로 묶는다. 두 링크(room.dediSessionId, dedi.roomId)는 여기와 ResetStart에서만 바꾼다.
	void BeginStart(Room& room, DediInfo& dedi);
	// 방과 데디를 묶고(BeginStart) S2D_Allocate를 보낸다. HandleStartRaid와 HandleDediRegister에서 공용.
	void AllocateRaidToDedi(Room& room, DediInfo& dedi, ISession& dediSession);
	// 링크를 끊고 방을 Waiting으로. 데디 state는 건드리지 않는다 (호출하는 쪽이 정한다).
	void ResetStart(Room& room);
	// 시작 처리 취소 (Starting에서만). notifyDedi는 S2D_Cancel 전송만 정하고, 데디가 살아 있으면 Idle·링크 해제는 항상.
	// 멤버 전원에게 StartCancelled + RoomUpdate(Waiting).
	void CancelStart(Room& room, CancelReason reason, bool notifyDedi);
	// 데디에 묶인 방 정리 (데디 끊김 E6). Starting이면 취소, InGame이면 1차 임시로 Waiting 복귀.
	void ReleaseDediRoom(DediInfo& dedi);

	// 마을로 보내는 공용 처리 (C2S_EnterTown, 레이드 복귀 둘 다 여기로). 실패 시 fallbackLocation으로 롤백.
	void SendToTown(PlayerSession& playerSession, PlayerLocation fallbackLocation = PlayerLocation::None);
	// 마을 입장 실패: 위치를 None으로 되돌리고 클라에 TownEnterFailed.
	void FailTownEnter(PlayerSession& playerSession, TownEnterFailReason reason);
	// 이 마을 데디로 가는 중이거나 그 안에 있는 캐릭터의 세션. 없으면 nullptr.
	PlayerSession* FindTownPlayer(uint64_t dediSessionId, uint64_t characterId);
	// 마을 데디가 아니면 끊고 nullptr(데디가 엉뚱한 패킷을 보냄).
	DediInfo* FindTownDedi(const std::shared_ptr<ISession>& session, PlayerSession& playerSession);
	// 마을 데디가 끊김. 그 데디로 가던/있던 플레이어 정리.
	void ReleaseTownPlayers(uint64_t dediSessionId);
	// 데디에 S2D_Kick을 보낸다. 데디 연결이 없거나 끊기는 중이면 아무것도 안 한다.
	void SendKick(uint64_t dediSessionId, uint64_t characterId, KickReason reason);
	// 마을로 가는 중이거나 마을 안이면 그 마을 데디에 S2D_Kick을 보내고 위치를 비운다 (중복 로그인, TCP 끊김).
	// 레이드에서 마을로 가던 중이면 레이드 데디에서도 내보낸다. 이미 나가기로 했으므로 오프라인 자리는 남기지 않는다.
	// 캐릭터 전환 중이면 거래를 버리고 이전 캐릭터의 마을 연결도 내보낸다.
	void KickFromTown(PlayerSession& playerSession, KickReason reason);

private:
	// 4명이 모여 수락을 기다리는 매칭 하나.
	struct MatchCheck
	{
		uint64_t checkId = 0;
		std::vector<MatchEntry> members;	// 오래 기다린 순서. [0]이 방장이 된다.
		std::vector<uint64_t> accepted;		// 수락한 sessionId.
		std::chrono::steady_clock::time_point startedAt;
	};

	// 대기 중이거나 수락 창이 떠 있는가.
	bool IsMatching(const PlayerSession& playerSession) const;
	// S2C_MatchingState. Queued면 대기열에서 mode, waitedSec을 읽으므로 먼저 대기열에 넣고 부른다.
	void SendMatchingState(PlayerSession& playerSession, MatchingState state, MatchingReason reason);
	// 매칭에서 뺀다. 수락 창이 떠 있었으면 거절과 같다. 매칭 중이 아니면 아무것도 안 한다.
	void StopMatching(PlayerSession& playerSession, MatchingReason reason);
	// 모인 4명에게 수락 창을 띄운다.
	void BeginMatchCheck(std::vector<MatchEntry> members);
	// 수락 확인 무산. quitters는 매칭 취소(quitReason), 나머지는 원래 순서로 다시 대기.
	void FailMatchCheck(uint64_t checkId, const std::vector<uint64_t>& quitters, MatchingReason quitReason);
	// 매칭이 깨진 멤버 정리. quitters는 매칭 취소(quitReason), 나머지는 원래 순서로 다시 대기(othersReason).
	void ReturnToQueue(const std::vector<MatchEntry>& members, const std::vector<uint64_t>& quitters,
		MatchingReason quitReason, MatchingReason othersReason);
	// 모두 수락함: 방을 만들고 레이드를 시작한다. 레이드 서버가 없으면 방을 지우고 다시 대기.
	void StartMatchedRaid(const MatchCheck& check);
	// 매 틱: 수락 시간 초과, 4명 모으기, 빠른 매칭 전환 알림.
	void TickMatching(std::chrono::steady_clock::time_point now);

	std::unordered_map<uint64_t, MatchCheck> matchChecks_; // checkId -> 수락 대기 중인 매칭.
	uint64_t nextMatchCheckId_ = 1;

	// MatchServer 연결이 끊긴 레이드 데디. 레이드 중(InGame)이면 lostRaidDedis_에 두고 기다린다.
	// 같은 instanceId로 다시 등록하면 방·멤버 링크를 새 세션으로 옮긴다.
	struct LostRaidDedi
	{
		uint64_t sessionId = 0;		// 끊긴 세션 (방, 플레이어가 아직 이 값을 가리킨다).
		uint64_t roomId = 0;
		uint64_t launchId = 0;
		DediState state = DediState::InGame;
		std::chrono::steady_clock::time_point lostAt;
	};

	// 다시 등록한 레이드 데디에 끊기기 전 링크(방, 플레이어, 끊긴 멤버)를 옮긴다.
	void RebindRaidDedi(DediInfo& dedi, const LostRaidDedi& lost);
	// 돌아오지 않은(유예 시간 초과, 프로세스 종료) 레이드 데디 정리 (예전 끊김 처리와 같다: 방 Waiting, 끊긴 멤버 삭제, 실행기 프로세스 종료).
	void ReleaseLostRaidDedi(const LostRaidDedi& lost);

	std::unordered_map<std::string, LostRaidDedi> lostRaidDedis_; // instanceId -> 끊긴 레이드 데디.

	IAccountStore& store_;

	GameConfig gameConfig_;		// dediKey가 nullopt면 데디 등록 전부 거절.

	DediLauncher launcher_;		// 레이드 데디 자동 실행기 (config.raidLauncher.exePath가 있을 때만 활성).

	DediManager dedis_;

	SessionManager sessions_;

	RoomManager rooms_;

	// 서버가 켜진 뒤의 클리어 시각 (characterId -> 유닉스 초). DB 저장이 늦거나 실패해도, 접속이 끊긴 사람도 바로 잠기게.
	std::unordered_map<uint64_t, int64_t> clearedAt_;

	uint64_t nextReadyCheckId_ = 1;

	uint64_t nextMatchId_ = 1;	// 레이드 시작마다 발급 (1차-b)

	MatchQueue matchQueue_;		// gameConfig_보다 뒤에 선언해야 한다 (생성자에서 설정값을 읽음).
};
