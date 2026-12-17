#pragma once
#include "net/INetworkHandler.h"
#include "SessionManager.h"
#include "RoomManager.h"
#include "DediManager.h"
#include "DediLauncher.h"
#include "db/DbConfig.h"

#include <optional>
#include <string>
#include <nlohmann/json.hpp>

class IAccountStore;

class GameServer :public INetworkHandler
{
public:
	explicit GameServer(IAccountStore& store, GameConfig gameConfig)
		: store_(store)
		, gameConfig_(std::move(gameConfig))
		, launcher_(gameConfig_.raidLauncher, gameConfig_.dediKey)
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

	void HandleRoomList(const std::shared_ptr<ISession>& session);
	void HandleCreateRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req);

	void HandleJoinRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req);
	void HandleLeaveRoom(const std::shared_ptr<ISession>& session);

	void HandleStartRaid(const std::shared_ptr<ISession>& session);

	// 데디 패킷 라우팅. 상태와 패킷이 맞지 않으면 끊는다.
	void HandleDediPacket(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, PacketId packetId, const std::vector<uint8_t>& body);
	void HandleDediRegister(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediStatus(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);

	void HandleDediAllocateAck(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediResult(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);

	void HandleEnterTown(const std::shared_ptr<ISession>& session);
	void HandleTownEnterFailed(const std::shared_ptr<ISession>& session);
	void HandleLeaveRaid(const std::shared_ptr<ISession>& session);

	void HandleDediExpectAck(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediPlayerJoined(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);
	void HandleDediPlayerLeft(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req);

	// 방에서 빼는 공용 처리 (퇴장 패킷, 연결 끊김 둘 다 여기로). 본인에게 따로 응답하지 않는다 (시작 중이면 CancelStart의 StartCancelled는 본인도 받는다).
	void LeaveRoom(PlayerSession& playerSession);
	// 레이드 중(InRaid) 끊기면 방에서 빼지 않고 자리를 남긴다. 남겼으면 true, 아니면 false (호출한 쪽이 LeaveRoom).
	bool KeepRaidMemberOnDisconnect(PlayerSession& playerSession);
	// 이 레이드 데디로 돌아갈 끊긴 멤버를 지운다 (데디가 끝났거나 끊겼을 때). 비면 방도 지운다.
	void RemoveDisconnectedMembers(uint64_t dediSessionId);
	// 끊긴 레이드 멤버 기록이 있으면 그 레이드 데디로 재입장을 시작하고 true. 없으면 false (호출한 쪽이 마을로).
	bool TryRejoinRaid(PlayerSession& playerSession);
	// 레이드 데디의 D2S_ExpectAck (재입장 응답).
	void HandleRaidRejoinAck(DediInfo& dedi, const nlohmann::json& req);
	// 재입장 실패: 방에서 빼고 원래 요청(EnterTown)대로 마을로 보낸다.
	void FailRaidRejoin(PlayerSession& playerSession);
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
	// 마을로 가는 중이거나 마을 안이면 그 마을 데디에 S2D_Kick을 보내고 위치를 비운다 (중복 로그인, TCP 끊김).
	void KickFromTown(PlayerSession& playerSession, KickReason reason);

private:
	IAccountStore& store_;

	GameConfig gameConfig_;		// dediKey가 nullopt면 데디 등록 전부 거절.

	DediLauncher launcher_;		// 레이드 데디 자동 실행기 (config.raidLauncher.exePath가 있을 때만 활성).

	DediManager dedis_;

	SessionManager sessions_;

	RoomManager rooms_;

	uint64_t nextMatchId_ = 1;	// 레이드 시작마다 발급 (1차-b)
};
