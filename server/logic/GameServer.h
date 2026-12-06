#pragma once
#include "net/INetworkHandler.h"
#include "SessionManager.h"
#include "RoomManager.h"
#include "DediManager.h"
#include "db/DbConfig.h"

#include <optional>
#include <string>
#include <nlohmann/json.hpp>

class IAccountStore;

class GameServer :public INetworkHandler
{
public:
	explicit GameServer(IAccountStore& store, GameConfig gameConfig) :store_(store), gameConfig_(std::move(gameConfig)) {}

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

	// 방에서 빼는 공용 처리 (퇴장 패킷, 연결 끊김 둘 다 여기로). 본인에게는 아무것 보내지 않는다.
	void LeaveRoom(PlayerSession& playerSession);
	// 방 멤버 전원에게 보낸다. exceptSessionId는 빼고 (0이면 모두).
	void BroadcastRoom(const Room& room, PacketId packetId, const nlohmann::json& json, uint64_t exceptSessionId = 0);

	// 방,데디를 시작 상태로 묶는다. 두 링크(room.dediSessionId, dedi.roomId)는 여기와 ResetStart에서만 바꾼다.
	void BeginStart(Room& room, DediInfo& dedi);

private:
	IAccountStore& store_;

	GameConfig gameConfig_;		// dediKey가 nullopt면 데디 등록 전부 거절.

	DediManager dedis_;

	SessionManager sessions_;

	RoomManager rooms_;

	uint64_t nextMatchId_ = 1;	// 레이드 시작마다 발급 (1차-b)
};
