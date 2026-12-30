#include "GameServer.h"
#include "net/ISession.h"
#include "logic/IAccountStore.h"
#include "logic/World.h"
#include "logic/WeeklyReset.h"

#include <algorithm>
#include <string>
#include <vector>
#include <sodium.h>
#include <cmath>
#include <optional>
#include <unordered_set>

namespace
{
	constexpr size_t kMaxChatTextLen = 300;					// 바이트. 한글 약 100자.
	constexpr size_t kMaxChatNameLen = 128;					// 바이트. DB의 name VARCHAR(32) x UTF8 최대 4바이트.
	constexpr size_t kChatBurst = 5;						// kChatWindow 안에 보낼 수 있는 개수.
	constexpr std::chrono::milliseconds kChatWindow{ 5000 };

	void SendJson(ISession& session, PacketId id, const nlohmann::json& j)
	{
		const std::string s = j.dump();
		if (s.size() > kMaxBodySize)
		{
			spdlog::error("[Logic] session {} SendJson too large {}", session.Id(), s.size());
			return;
		}
		session.Send(id, reinterpret_cast<const uint8_t*>(s.data()), static_cast<uint16_t>(s.size()));
	}

	bool GetString(const nlohmann::json& req, const char* key, size_t maxLen, std::string& out)
	{
		auto it = req.find(key);
		if (it == req.end() || !it->is_string())
		{
			return false;
		}

		const auto& s = it->get_ref<const std::string&>();
		if (s.empty() || s.size() > maxLen)
		{
			return false;
		}
		out = s;

		return true;
	}

	// 영어 대문자만 소문자로 바꾼다. 한글(UTF-8)의 바이트는 모두 0x80 이상이라 건드리지 않는다.
	std::string ToLowerAscii(std::string s)
	{
		for (char& c : s)
		{
			if (c >= 'A' && c <= 'Z')
			{
				c = static_cast<char>(c - 'A' + 'a');
			}
		}
		return s;
	}
	
	// 종료 예약. 실제 맵 정리는 OnDisconnected에서만 하되, 그 사이 큐에 남은 패킷은 OnPacket에서 무시한다.
	void DisconnectSession(PlayerSession& playerSession)
	{
		if (playerSession.disconnecting)
		{
			return;
		}
		playerSession.disconnecting = true;
		playerSession.session->Disconnect();
	}

	// 본문을 Json 객체로 파싱. 깨졌으면 연결을 끊고 false (응답은 보내지 않는다.)
	bool ParseObject(PlayerSession& playerSession, PacketId packetId, const std::vector<uint8_t>& body, nlohmann::json& out)
	{
		out = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
		if (out.is_discarded() || !out.is_object())
		{
			spdlog::warn("[Logic] session {} bad json (id={})", playerSession.session->Id(), static_cast<uint16_t>(packetId));
			DisconnectSession(playerSession);
			return false;
		}

		return true;
	}

	// 방 기능을 쓸 수 있는 상태: 월드에 들어갔고 캐릭터를 골랐다. 캐릭터 전환 중에는 방·매칭·레이드 이동 요청을 받지 않는다.
	bool CanUseRoom(const PlayerSession& playerSession)
	{
		return playerSession.state == LoginState::InWorld && playerSession.character.characterId != 0
			&& playerSession.characterSwitch.requestId == 0;
	}

	// 달력 시각 (유닉스 초). 주간 초기화처럼 서버를 껐다 켜도 이어져야 하는 시각에만 쓴다.
	int64_t UnixNow()
	{
		return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	}

	RoomMember MakeMember(const PlayerSession& playerSession)
	{
		return RoomMember{ playerSession.session->Id(), playerSession.character.characterId,playerSession.character.name,playerSession.character.classId,playerSession.character.level,playerSession.worldId };
	}

	// 방 전체 상태 (생성/일정 결과, RoomUpdate에서 같이 쓴다). sessionId는 내보내지 않는다.
	nlohmann::json RoomToJson(const Room& room)
	{
		nlohmann::json members = nlohmann::json::array();
		for (const RoomMember& member : room.members)
		{
			members.push_back({
				{"characterId", member.characterId},
				{"name", member.name},
				{"classId", member.classId},
				{"level", member.level},
				{"worldId", member.worldId},
				{"isHost", member.sessionId != 0 && member.sessionId == room.hostSessionId}, // 끊긴 멤버(sessionId 0)는 방장이 아니다
				{"online", member.sessionId != 0} // false: 레이드 중 끊긴 오프라인 자리 (다시 들어오면 파티에 돌아온다)
				});
		}

		nlohmann::json joinRequests = nlohmann::json::array();
		for (const RoomMember& request : room.joinRequests)
		{
			joinRequests.push_back({ {"characterId", request.characterId}, {"name", request.name},
				{"classId", request.classId}, {"level", request.level}, {"worldId", request.worldId} });
		}

		return  { {"roomId", room.roomId}, {"title", room.title}, {"state", room.state},
			{"maxMembers", kMaxRoomMembers}, {"members", std::move(members)}, {"joinRequests", std::move(joinRequests)} };
	}

	// 전체 채팅이 서로 들리는 곳인가: 같은 월드의 마을, 또는 같은 레이드.
	bool IsSameChatArea(const PlayerSession& a, const PlayerSession& b)
	{
		if (a.location != b.location)
		{
			return false;
		}

		if (a.location == PlayerLocation::InTown)
		{
			return a.worldId == b.worldId;
		}
		return a.location == PlayerLocation::InRaid && a.raidMatchId != 0 && a.raidMatchId == b.raidMatchId;
	}

	// 접속 중인(오프라인 자리가 아닌) 첫 멤버의 세션. 없으면 0.
	uint64_t FirstConnectedSessionId(const Room& room)
	{
		for (const RoomMember& member : room.members)
		{
			if (member.sessionId != 0)
			{
				return member.sessionId;
			}
		}
		return 0;
	}

	// 100 ~ 199 범위는 전부 데디 -> 서버 패킷.
	bool IsDediPacket(PacketId packetId)
	{
		const uint16_t packetNumber = static_cast<uint16_t>(packetId);
		return packetNumber >= 100 && packetNumber < 200;
	}

	// 0 이상 max 이하의 정수 필드. 없거나, 음수, 소수, 문자열이면 false.
	bool GetUInt(const nlohmann::json& req, const char* key, uint64_t max, uint64_t& out)
	{
		auto it = req.find(key);
		if (it == req.end() || !it->is_number_unsigned())
		{
			return false;
		}

		out = it->get<uint64_t>();
		return out <= max;
	}

	bool GetBool(const nlohmann::json& req, const char* key, bool& out)
	{
		auto it = req.find(key);
		if (it == req.end() || !it->is_boolean())
		{
			return false;
		}

		out = it->get<bool>();
		return true;
	}

	constexpr double kMaxTownCoord = 1e6; // |x|,|y|,|z| 상한 (cm). 데디 버그로 쓰레기 값이 DB에 남지 않게.

	// "pos":{"x","y","z","yaw"} 파싱.
	// - 필드가 없으면: nullopt, outInvalid = false  (첫 접속, 옛 데디: 정상)
	// - 있는데 잘못됐으면: nullopt, outInvalid = true (경고 로그용)
	std::optional<TownPosition> GetTownPosition(const nlohmann::json& req, bool& outInvalid)
	{
		outInvalid = false;
		auto it = req.find("pos");
		if (it == req.end())
		{
			return std::nullopt;
		}

		// 아래에서 하나라도 실패하면 잘못된 값.
		outInvalid = true;
		if (!it->is_object())
		{
			return std::nullopt;
		}

		const char* keys[4] = { "x","y","z","yaw" };
		double values[4] = {};
		for (int i = 0; i < 4;++i)
		{
			auto field = it->find(keys[i]);

			// is_number: 정수도 받는다. 언리얼 JSON을 100.0을 "100"으로 쓸 수 있다.
			if (field == it->end() || !field->is_number())
			{
				return std::nullopt;
			}

			values[i] = field->get<double>();
			if (!std::isfinite(values[i]) || (i < 3 && std::abs(values[i]) > kMaxTownCoord))
			{
				return std::nullopt;
			}
		}

		outInvalid = false;
		return TownPosition{ static_cast<float>(values[0]), static_cast<float>(values[1]),
			static_cast<float>(values[2]), static_cast<float>(values[3]) };
	}

	nlohmann::json TownPositionToJson(const TownPosition& pos)
	{
		return { {"x",pos.x},{"y",pos.y},{"z",pos.z},{"yaw",pos.yaw} };
	}

	// 레이드 안에 있는 것으로 치는가. 마을로 떠나는 중이어도 도착 전에는 실패해서 돌아올 수 있으므로 포함한다.
	bool IsInsideRaid(const PlayerSession& playerSession)
	{
		return playerSession.location == PlayerLocation::InRaid || playerSession.location == PlayerLocation::RaidRejoinPending
			|| (playerSession.location == PlayerLocation::TownPending && playerSession.townFallbackLocation == PlayerLocation::InRaid);
	}

	// 비밀 키 상수 시간 비교 (앞 바이트부터 조기 종료되는 타이밍 누출 방지).
	bool ConstantTimeEquals(const std::string& a, const std::string& b)
	{
		if (a.size() != b.size())
		{
			return false;
		}
		return sodium_memcmp(a.data(), b.data(), a.size()) == 0;
	}

	// D2S_ExpectAck의 선택 필드 "ticket"이 현재 대기 중인 티켓과 맞는가. 없으면 required가 아닐 때만 통과.
	bool AckTicketMatches(const nlohmann::json& req, const std::string& pendingTicket, bool required)
	{
		auto it = req.find("ticket");
		if (it == req.end())
		{
			return !required;
		}
		return it->is_string() && !pendingTicket.empty() && ConstantTimeEquals(it->get_ref<const std::string&>(), pendingTicket);
	}

	constexpr uint32_t kTicketExpireSec = 30; // 데디가 Ack를 보낸 시점(= 서버가 TravelToRaid를 보내는 시점)부터 잰다.

	// 레이드 중 MatchServer 연결이 끊긴 레이드 데디를 기다리는 시간. 데디는 3초마다 재접속한다.
	constexpr auto kRaidDediReconnectGrace = std::chrono::seconds(30);

	// 입장권: 128비트 암호용 난수 -> hex 32자 추측할 수 없어야 한다.
	std::string MakeTicket()
	{
		unsigned char bytes[16];
		randombytes_buf(bytes, sizeof(bytes));

		char hex[sizeof(bytes) * 2 + 1];
		sodium_bin2hex(hex, sizeof(hex), bytes, sizeof(bytes));
		return hex;
	}

	bool ParseDediRole(const std::string& str, DediRole& out)
	{
		if (str == "raid")
		{
			out = DediRole::Raid;
			return true;
		}
		if (str == "town")
		{
			out = DediRole::Town;
			return true;
		}
		return false;
	}

	const char* ToString(DediRole role)
	{
		return role == DediRole::Town ? "town" : "raid";
	}

	// 마을 관련 필드를 비운다(응답은 보내지 않는다.)
	void ClearTown(PlayerSession& playerSession)
	{
		playerSession.location = PlayerLocation::None;
		playerSession.townFallbackLocation = PlayerLocation::None;
		playerSession.townDediSessionId = 0;
		playerSession.townAcked = false;
		playerSession.townTicket.clear();
	}

	// 캐릭터를 고르거나 마을에서 바꿀 수 없는 이유. 가능하면 nullptr. DB를 기다리는 사이 상태가 바뀔 수 있어 조회 전후에 모두 쓴다.
	// inTownSwitch: C2S_SwitchCharacter 요청. 마을 안 전환은 이 요청으로만 받고, 처음 고르기(C2S_SelectCharacter)는 마을 밖에서만 받는다.
	const char* SelectCharacterRejectReason(const PlayerSession* playerSession, RoomManager& rooms, uint64_t characterId, bool inTownSwitch)
	{
		if (!playerSession || playerSession->state != LoginState::InWorld)
		{
			return "월드를 먼저 선택해 주세요.";
		}
		if (playerSession->characterQueryPending)
		{
			return "이전 캐릭터 요청을 처리 중입니다.";
		}
		if (playerSession->characterSwitch.requestId != 0)
		{
			return "캐릭터 전환을 처리 중입니다.";
		}

		switch (playerSession->location)
		{
		case PlayerLocation::InRaid:
		case PlayerLocation::RaidRejoinPending:
			return "레이드 중에는 다른 캐릭터로 전환할 수 없습니다.";
		case PlayerLocation::TownPending:
			return "이동 중에는 캐릭터를 전환할 수 없습니다.";
		case PlayerLocation::InTown:
			if (!inTownSwitch)
			{
				return "마을에서는 캐릭터 전환 요청을 사용해야 합니다.";
			}
			if (playerSession->roomId != 0)
			{
				const Room* room = rooms.Find(playerSession->roomId);
				if (!room || room->state != RoomState::Waiting)
				{
					return "레이드 시작 중에는 캐릭터를 전환할 수 없습니다.";
				}
			}
			if (characterId == playerSession->character.characterId)
			{
				return "이미 접속 중인 캐릭터입니다.";
			}
			break;
		case PlayerLocation::None:
			if (inTownSwitch)
			{
				return "마을 안에서만 캐릭터를 전환할 수 있습니다.";
			}
			if (playerSession->roomId != 0)
			{
				return "파티에 소속된 상태에서는 캐릭터를 변경할 수 없습니다.";
			}
			break;
		}
		return nullptr;
	}

	void SendSelectCharacterRejected(ISession& session, const char* reason)
	{
		SendJson(session, PacketId::S2C_SelectCharacterResult, { {"result", AuthResult::InvalidRequest}, {"reason", reason} });
	}

	// S2C_SwitchCharacterResult. extra의 필드(reason, townReason, restored, keptPrevious)를 덧붙인다.
	void SendSwitchResult(ISession& session, int32_t switchRequestId, const char* stage, uint64_t characterId, const nlohmann::json& extra = nlohmann::json::object())
	{
		nlohmann::json j = { {"switchRequestId", switchRequestId}, {"stage", stage}, {"characterId", characterId} };
		j.update(extra);
		SendJson(session, PacketId::S2C_SwitchCharacterResult, j);
	}

	// 음수, 문자열, 0은 거른다 (0으로 남는다). 양수 Json 정수는 unsigned로 파싱된다.
	uint64_t GetCharacterIdField(const nlohmann::json& req)
	{
		auto it = req.find("characterId");
		return (it != req.end() && it->is_number_unsigned()) ? it->get<uint64_t>() : 0;
	}

	// 요청 번호: 1 ~ int32 최대의 양의 정수. 아니면 0.
	int32_t GetSwitchRequestId(const nlohmann::json& req, const char* key)
	{
		uint64_t value = 0;
		return GetUInt(req, key, INT32_MAX, value) ? static_cast<int32_t>(value) : 0;
	}
}

void GameServer::OnConnected(std::shared_ptr<ISession> session)
{
	sessions_.Add(session);
	spdlog::info("[Logic] session {} connected", session->Id());
}

void GameServer::OnPacket(std::shared_ptr<ISession> session, PacketId id, std::vector<uint8_t> body)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || playerSession->disconnecting)
	{
		return; // 이미 해제 처리(또는 종료 예약)된 연결.
	}

	// 데디는 플레이어 검사(로그인 여부)와 상관없는 다른 종류의 연결. 먼저 가른다.
	if (IsDediPacket(id) || playerSession->state == LoginState::Dedi)
	{
		HandleDediPacket(session, *playerSession, id, body);
		return;
	}

	const bool isAuthPacket = (id == PacketId::C2S_Register || id == PacketId::C2S_Login);
	if (!IsLoggedIn(playerSession->state) && !isAuthPacket)
	{
		spdlog::warn("[Logic] session {} packet id={} before a login, disconnect", session->Id(),static_cast<uint16_t>(id));
		DisconnectSession(*playerSession);
		return;
	}

	switch (id)
	{
	case PacketId::C2S_Echo:
		session->Send(PacketId::S2C_Echo, body.data(), static_cast<uint16_t>(body.size()));
		break;

	case PacketId::C2S_Register:
	case PacketId::C2S_Login:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		if (id == PacketId::C2S_Register)
		{
			HandleRegister(session, req);
		}
		else
		{
			HandleLogin(session, req);
		}
		break;
	}

	case PacketId::C2S_CharacterList:
	{
		HandleCharacterList(session); // 본문은 읽지 않는다 (계정은 세션에서 꺼냄).
		break;
	}

	case PacketId::C2S_SelectWorld:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleSelectWorld(session, req);
		break;
	}

	case PacketId::C2S_WorldList:
		HandleWorldList(session);
		break;

	case PacketId::C2S_SelectCharacter:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleSelectCharacter(session, req);
		break;
	}

	case PacketId::C2S_SwitchCharacter:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleSwitchCharacter(session, req);
		break;
	}

	case PacketId::C2S_RoomList:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleRoomList(session, req);
		break;
	}

	case PacketId::C2S_CreateRoom:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleCreateRoom(session, req);
		break;
	}

	case PacketId::C2S_JoinRoom:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleJoinRoom(session, req);
		break;
	}

	case PacketId::C2S_AnswerJoinRequest:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleAnswerJoinRequest(session, req);
		break;
	}

	case PacketId::C2S_CancelJoinRequest:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleCancelJoinRequest(session, req);
		break;
	}

	case PacketId::C2S_Chat:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleChat(session, req);
		break;
	}

	case PacketId::C2S_ReadyResponse:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleReadyResponse(session, req);
		break;
	}

	case PacketId::C2S_StartMatching:
		HandleStartMatching(session);
		break;

	case PacketId::C2S_CancelMatching:
		HandleCancelMatching(session);
		break;

	case PacketId::C2S_AnswerMatch:
	{
		nlohmann::json req;
		if (!ParseObject(*playerSession, id, body, req))
		{
			return;
		}

		HandleAnswerMatch(session, req);
		break;
	}

	case PacketId::C2S_LeaveRoom:
	{
		HandleLeaveRoom(session);
		break;
	}

	case PacketId::C2S_StartRaid:
	{
		HandleStartRaid(session);
		break;
	}

	case PacketId::C2S_EnterTown:
	{
		HandleEnterTown(session);
		break;
	}

	case PacketId::C2S_TownEnterFailed:
	{
		// 기존 클라는 본문이 없다. 태그(전환 번호)만 읽고 깨진 본문으로 끊지는 않는다.
		nlohmann::json req;
		if (!body.empty())
		{
			req = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
		}
		HandleTownEnterFailed(session, req);
		break;
	}

	case PacketId::C2S_LeaveRaid:
	{
		HandleLeaveRaid(session);
		break;
	}

	default:
		spdlog::warn("[Logic] session {} unknown packet id={}", session->Id(), static_cast<uint16_t>(id));
		break;
	}
}

void GameServer::OnDisconnected(std::shared_ptr<ISession> session)
{
	if (PlayerSession* playerSession = sessions_.Find(session->Id()))
	{
		RemoveJoinRequests(session->Id());
		// 레이드 중(InRaid)이면 자리를 남기고(재입장용), 아니면 방에서 뺀다.
		if (!KeepRaidMemberOnDisconnect(*playerSession, KickReason::Disconnected))
		{
			LeaveRoom(*playerSession); // 방장이면 다음 멤버에게 위임, 마지막 멤버면 방 파괴. 남은 사람에게 RoomUpdate.
		}
		KickFromTown(*playerSession, KickReason::Disconnected); // 마을에 있던 클라가 끊기면 게임 연결도 끊는다.
	}

	if (DediInfo* dedi = dedis_.Find(session->Id()))
	{
		spdlog::info("[Dedi] serverId={} role={} removed", dedi->serverId,ToString(dedi->role));

		const uint64_t launchId = dedi->launchId;
		const bool processGone = launchId != 0 && !launcher_.IsManaged(launchId); // 이미 종료된 프로세스는 다시 접속하지 않는다.
		bool waitForReconnect = false;

		if (dedi->role == DediRole::Town)
		{
			// 끊긴 데디가 정리 중 복구용 마을로 다시 뽑히지 않게 (Remove 전이라 목록에 남아 있다).
			if (PlayerSession* dediSession = sessions_.Find(session->Id()))
			{
				dediSession->disconnecting = true;
			}
			ReleaseTownPlayers(session->Id());
		}
		else if (dedi->state == DediState::InGame && !dedi->instanceId.empty() && !processGone)
		{
			// 레이드 중인 데디는 MatchServer 연결만 잃었을 수 있다 (데디는 3초마다 재접속해 다시 등록한다).
			// 방·끊긴 멤버 링크를 바로 지우지 않고 기다린다. 돌아오면 RebindRaidDedi, 안 오면 OnTick에서 ReleaseLostRaidDedi.
			lostRaidDedis_[dedi->instanceId] = LostRaidDedi{ session->Id(), dedi->roomId, launchId, dedi->state, std::chrono::steady_clock::now() };
			waitForReconnect = true;
			spdlog::warn("[Dedi] serverId={} raid dedi lost in game (room {}), wait {}s for reconnect",
				dedi->serverId, dedi->roomId, std::chrono::duration_cast<std::chrono::seconds>(kRaidDediReconnectGrace).count());
		}
		else
		{
			ReleaseDediRoom(*dedi); // 방을 먼저 정리해야 링크가 남지 않는다.
			RemoveDisconnectedMembers(session->Id()); // 이 데디로 돌아갈 곳이 없어졌다.
		}
		dedis_.Remove(session->Id());

		// 실행기가 띄운 레이드 데디라면 멈춘 프로세스 정리 및 포트 반납. 재접속을 기다리는 데디는 프로세스가 살아 있을 수 있어 두고 본다.
		if (!waitForReconnect)
		{
			launcher_.Stop(launchId);
		}
	}

	sessions_.Remove(session->Id());
	spdlog::info("[Logic] session {} disconnected", session->Id());
}

void GameServer::OnTick(std::chrono::steady_clock::time_point now)
{
	constexpr auto kLoginTimeout = std::chrono::seconds(10);
	constexpr auto kDediTimeout = std::chrono::seconds(6); // Status 2초 x 3번 놓침.

	std::vector<uint64_t> expired;
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (!playerSession.disconnecting && !IsLoggedIn(playerSession.state) && playerSession.state != LoginState::Dedi && now - playerSession.connectedAt >= kLoginTimeout)
			{
				expired.push_back(playerSession.session->Id());
			}
		});

	for (uint64_t sessionId : expired)
	{
		if (PlayerSession* playerSession = sessions_.Find(sessionId); playerSession && !playerSession->disconnecting)
		{
			spdlog::info("[Logic] session {} login timeout, disconnect", sessionId);
			DisconnectSession(*playerSession);
		}
	}

	// 데디 하트비트. 여기서는 끊기만 한다. (정리는 OnDisconnected)
	std::vector<uint64_t> deadDedis;
	dedis_.ForEach([&](DediInfo& dedi)
		{
			if (now - dedi.lastStatusAt >= kDediTimeout)
			{
				deadDedis.push_back(dedi.sessionId);
			}
		});
	for (uint64_t sessionId : deadDedis)
	{
		if (PlayerSession* playerSession = sessions_.Find(sessionId); playerSession && !playerSession->disconnecting)
		{
			spdlog::warn("[Dedi] session {} heartbeat timeout, disconnect", sessionId);
			DisconnectSession(*playerSession);
		}
	}

	// 레이드 중 끊긴 레이드 데디가 유예 시간 안에 다시 등록하지 않았다 -> 예전 끊김 처리.
	for (auto it = lostRaidDedis_.begin(); it != lostRaidDedis_.end();)
	{
		if (now - it->second.lostAt < kRaidDediReconnectGrace)
		{
			++it;
			continue;
		}
		const LostRaidDedi lost = it->second;
		it = lostRaidDedis_.erase(it);
		ReleaseLostRaidDedi(lost);
	}

	// 실행기가 띄운 데디 중 이미 종료된 프로세스 수거 (부팅 중 크래시 즉시 감지).
	for (uint64_t exitedLaunchId : launcher_.PollExited())
	{
		// 재접속을 기다리던 데디의 프로세스가 죽었다 -> 유예 시간을 기다리지 않는다.
		auto lostIt = std::find_if(lostRaidDedis_.begin(), lostRaidDedis_.end(),
			[exitedLaunchId](const auto& entry) { return entry.second.launchId == exitedLaunchId; });
		if (lostIt != lostRaidDedis_.end())
		{
			const LostRaidDedi lost = lostIt->second;
			lostRaidDedis_.erase(lostIt);
			ReleaseLostRaidDedi(lost);
		}

		uint64_t failedRoomId = 0;
		rooms_.ForEach([&](Room& room)
			{
				if (room.state == RoomState::Starting && room.dediSessionId == 0 && room.launchId == exitedLaunchId)
				{
					failedRoomId = room.roomId;
				}
			});

		if (Room* room = rooms_.Find(failedRoomId))
		{
			spdlog::warn("[Raid] room {} raid dedi exited during boot (launchId={})", room->roomId, exitedLaunchId);
			CancelStart(*room, CancelReason::ServerFailed, false);
		}
	}

	// 레이드 시작 타임아웃 (E4). 다른 프로세스를 기다리는 상태에는 서버 쪽 시간 제한이 있어야 한다.
	const auto bootTimeout = std::chrono::seconds(launcher_.BootTimeoutSec());
	constexpr auto kAckTimeout = std::chrono::seconds(5);
	constexpr auto kArrivalTimeout = std::chrono::seconds(70); // startedAt부터. 티켓 30초 + 로딩 여유.

	std::vector<uint64_t> bootTimeoutRooms;
	std::vector<uint64_t> ackTimeoutDedis;
	std::vector<uint64_t> arrivalTimeoutRooms;
	rooms_.ForEach([&](Room& room)
		{
			if (room.state != RoomState::Starting)
			{
				return;
			}

			if (room.dediSessionId == 0)
			{
				if (now - room.startedAt >= bootTimeout)
				{
					bootTimeoutRooms.push_back(room.roomId);
				}
			}
			else if (!room.acked && now - room.startedAt >= kAckTimeout)
			{
				ackTimeoutDedis.push_back(room.dediSessionId);
			}
			else if (room.acked && now - room.startedAt >= kArrivalTimeout)
			{
				arrivalTimeoutRooms.push_back(room.roomId);
			}
		});

	// 부팅 타임아웃 -> CancelStart 안에서 부팅 중이던 프로세스 종료.
	for (uint64_t roomId : bootTimeoutRooms)
	{
		if (Room* room = rooms_.Find(roomId); room && room->state == RoomState::Starting && room->dediSessionId == 0)
		{
			spdlog::warn("[Raid] room {} raid dedi boot timeout (launchId={})", room->roomId, room->launchId);
			CancelStart(*room, CancelReason::ServerFailed, false);
		}
	}

	// Ack 5초 초과 → 멈춘 데디. 끊기만 하고 방 정리는 OnDisconnected(E6)에서 한 번에.
	for (uint64_t dediSessionId : ackTimeoutDedis)
	{
		if (PlayerSession* dediSession = sessions_.Find(dediSessionId); dediSession && !dediSession->disconnecting)
		{
			spdlog::warn("[Raid] dedi session {} allocate ack timeout, disconnect", dediSessionId);
			DisconnectSession(*dediSession);
		}
	}

	for (uint64_t roomId : arrivalTimeoutRooms)
	{
		if (Room* room = rooms_.Find(roomId); room && room->state == RoomState::Starting)
		{
			spdlog::warn("[Raid] room {} matchId={} players missing (arrival timeout)", room->roomId, room->matchId);
			CancelStart(*room, CancelReason::PlayersMissing, true);
		}
	}

	// 전환의 출발 마을은 다른 입장의 ACK가 만료돼도 끊지 않는다.
	constexpr auto kTownArrivalTimeOut = std::chrono::seconds(kTicketExpireSec + 5);

	std::vector<uint64_t> townAckTimeoutSessions;
	std::vector<uint64_t> townArrivalTimeoutSessions;
	std::unordered_set<uint64_t> switchOriginDedis;
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			const CharacterSwitch& sw = playerSession.characterSwitch;
			if (sw.requestId != 0 && sw.previousConnected)
			{
				switchOriginDedis.insert(sw.previousDediSessionId);
			}
			if (playerSession.location != PlayerLocation::TownPending)
			{
				return;
			}

			if (!playerSession.townAcked && now - playerSession.townSentAt >= kAckTimeout)
			{
				townAckTimeoutSessions.push_back(playerSession.session->Id());
			}
			else if (playerSession.townAcked && now - playerSession.townSentAt >= kTownArrivalTimeOut)
			{
				townArrivalTimeoutSessions.push_back(playerSession.session->Id());
			}
		});

	for (uint64_t sessionId : townAckTimeoutSessions)
	{
		PlayerSession* playerSession = sessions_.Find(sessionId);
		if (!playerSession || playerSession->location != PlayerLocation::TownPending)
		{
			continue;
		}
		const uint64_t dediSessionId = playerSession->townDediSessionId;
		if (playerSession->characterSwitch.requestId != 0 || switchOriginDedis.contains(dediSessionId))
		{
			FailTownEnter(*playerSession, TownEnterFailReason::TimeOut);
		}
		else if (PlayerSession* dediSession = sessions_.Find(dediSessionId); dediSession && !dediSession->disconnecting)
		{
			spdlog::warn("[Town] dedi session {} expect ack timeout, disconnect", dediSessionId);
			DisconnectSession(*dediSession);
		}
	}

	for (uint64_t sessionId : townArrivalTimeoutSessions)
	{
		if (PlayerSession* playerSession = sessions_.Find(sessionId); playerSession && playerSession->location == PlayerLocation::TownPending)
		{
			FailTownEnter(*playerSession, TownEnterFailReason::TimeOut);
		}
	}

	// 재입장 Ack 5초 초과, 또는 Ack 뒤 도착(D2S_PlayerJoined)이 티켓 만료 + 여유 안에 없음 -> 마을로.
	// 레이드 데디는 다른 플레이어가 싸우는 중이라 끊지 않는다.
	constexpr auto kRejoinArrivalTimeout = std::chrono::seconds(kTicketExpireSec + 10);
	std::vector<uint64_t> rejoinTimeoutSessions;
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (playerSession.location != PlayerLocation::RaidRejoinPending)
			{
				return;
			}
			const auto limit = playerSession.rejoinAcked ? kRejoinArrivalTimeout : kAckTimeout;
			if (now - playerSession.rejoinSentAt >= limit)
			{
				rejoinTimeoutSessions.push_back(playerSession.session->Id());
			}
		});

	for (uint64_t sessionId : rejoinTimeoutSessions)
	{
		if (PlayerSession* playerSession = sessions_.Find(sessionId); playerSession && playerSession->location == PlayerLocation::RaidRejoinPending)
		{
			spdlog::warn("[Raid] session {} rejoin {} timeout", sessionId, playerSession->rejoinAcked ? "arrival" : "ack");
			FailRaidRejoin(*playerSession);
		}
	}

	TickReadyChecks(now);
	TickMatching(now);
}

void GameServer::HandleLogin(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* ps = sessions_.Find(session->Id());
	if (!ps || ps->state != LoginState::Connected || ps->authPending)
	{
		// 가입·로그인 결과를 기다리는 중이거나 완료(LoggedIn) → 거절
		SendJson(*session, PacketId::S2C_LoginResult, { {"result", AuthResult::InvalidRequest} });
		return;
	}

	std::string loginId, password;

	if (!GetString(req, "id", 32, loginId) || !GetString(req, "password", 64, password))
	{
		SendJson(*session, PacketId::S2C_LoginResult, { {"result", AuthResult::InvalidRequest} });
		return;
	}

	spdlog::info("[Logic] session {} login request id={}", session->Id(), loginId);

	// 입력 검사를 통과하고 저장소로 요청이 실제로 나가는 순간이 LoggingIn의 시작
	ps->state = LoginState::LoggingIn;
	ps->authPending = true;

	const uint64_t sessionId = session->Id();
	store_.Login(std::move(loginId), std::move(password),
		[this,sessionId](AuthResult result, AccountInfo info)
		{
			PlayerSession* ps = sessions_.Find(sessionId);
			if (!ps)
			{
				return; // 결과 오기 전에 끊김.
			}
			ps->authPending = false;
			if (ps->disconnecting)
			{
				return; // 종료 예약됨. 끊기는 세션이 기존 세션을 킥하면 안 된다.
			}

			if (result != AuthResult::Ok)
			{
				ps->state = LoginState::Connected;
				SendJson(*ps->session, PacketId::S2C_LoginResult, { {"result", result} });
				return;
			}
		
			const uint64_t oldSessionId = sessions_.FindSessionByAccount(info.accountId);
			if (oldSessionId != 0 && oldSessionId != sessionId)
			{
				if (PlayerSession* old = sessions_.Find(oldSessionId))
				{
					spdlog::info("[Logic] account {} duplicate login: kick session {} (new session {})", info.accountId, oldSessionId, sessionId);
					// 방에서는 지금 바로 뺀다. OnDisconnected까지 기다리면 새 세션이 같은 캐릭터로 방에 들어가 두 번 들어갈 수 있다.
					// 단, 레이드 중이면 자리는 남긴다 (게임을 다시 켠 경우 재입장용).
					RemoveJoinRequests(oldSessionId);
					if (!KeepRaidMemberOnDisconnect(*old, KickReason::DuplicateLogin))
					{
						LeaveRoom(*old);
					}
					KickFromTown(*old, KickReason::DuplicateLogin); // 마을도 지금 바로. 다른 캐릭터로 들어오면 데디의 CharacterId 중복 검사에 안 걸린다.
					old->state = LoginState::Connected;
					DisconnectSession(*old);
				}
			}

			ps->state = LoginState::LoggedIn;
			ps->accountId = info.accountId;
			sessions_.BindAccount(sessionId, info.accountId);

			spdlog::info("[Logic] session {} login ok accountId={}", sessionId, info.accountId);
			SendJson(*ps->session, PacketId::S2C_LoginResult,
				{ {"result", result}, {"accountId", info.accountId} });
		});
}

void GameServer::HandleRegister(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	constexpr size_t kMaxIdLen = 32;
	constexpr size_t kMaxPasswordLen = 64;

	// 가입은 로그인 전(Connected)에만. 로그인 중이거나 이미 로그인한 연결은 거절
	PlayerSession* ps = sessions_.Find(session->Id());
	if (!ps || ps->state != LoginState::Connected || ps->authPending)
	{
		SendJson(*session, PacketId::S2C_RegisterResult, { {"result", AuthResult::InvalidRequest} });
		return;
	}

	// "nickname" 필드는 더 이상 읽지 않는다 (예전 클라가 보내도 무시되므로 서버를 먼저 배포해도 된다)
	std::string loginId, password;
	if (!GetString(req, "id", kMaxIdLen, loginId) || !GetString(req, "password", kMaxPasswordLen, password))
	{
		SendJson(*session, PacketId::S2C_RegisterResult, { {"result",AuthResult::InvalidRequest} });
		return;
	}

	spdlog::info("[Logic] session {} register request id={}", session->Id(), loginId);

	ps->authPending = true;
	const uint64_t sessionId = session->Id();
	store_.Register(std::move(loginId), std::move(password),
		[this, sessionId](AuthResult result)
		{
			PlayerSession* ps = sessions_.Find(sessionId);
			if (!ps)
			{
				return; // 결과 오기 전에 끊김
			}
			ps->authPending = false;
			SendJson(*ps->session, PacketId::S2C_RegisterResult, { {"result", result} });
		});
}

void GameServer::HandleCharacterList(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || !IsLoggedIn(playerSession->state))
	{
		return; // OnPacket에서 이미 걸렀지만, 이 함수만 따로 불러도 안전.
	}
	if (playerSession->characterQueryPending)
	{
		SendJson(*session, PacketId::S2C_CharacterListResult, { {"result",AuthResult::InvalidRequest} });
		return;
	}

	const uint64_t sessionId = session->Id();
	const uint64_t accountId = playerSession->accountId; // 클라가 보낸 값이 아니라 로그인 때 세션에 붙인 값.

	const uint16_t worldId = static_cast<uint16_t>(playerSession->worldId); // 월드를 고르기 전이면 0 (모든 월드).

	spdlog::info("[Logic] session {} character list request accountId={} world={}", sessionId, accountId, worldId);

	playerSession->characterQueryPending = true;
	store_.ListCharacters(accountId, worldId,
		[this, sessionId, accountId, worldId](AuthResult result, std::vector<CharacterInfo>characters)
		{
			PlayerSession* playerSession = sessions_.Find(sessionId);
			if (!playerSession)
			{
				return; // 결과가 오기 전에 끊겼다.
			}
			playerSession->characterQueryPending = false;
			if (playerSession->accountId != accountId)
			{
				return; // 이 세션의 계정이 바뀌었다.
			}
			if (playerSession->worldId != worldId)
			{
				// DB를 기다리는 사이에 월드를 다시 골랐다. 이전 월드의 캐릭터를 보여주지 않는다.
				SendJson(*playerSession->session, PacketId::S2C_CharacterListResult, { {"result",AuthResult::InvalidRequest} });
				return;
			}

			if (result != AuthResult::Ok)
			{
				SendJson(*playerSession->session, PacketId::S2C_CharacterListResult, { {"result",result} });
				return;
			}

			nlohmann::json list = nlohmann::json::array();
			for (const CharacterInfo& c : characters)
			{
				list.push_back({
					{"characterId",c.characterId},
					{"worldId",c.worldId},
					{"slot",c.slot},
					{"classId",c.classId},
					{"name",c.name},
					{"level",c.level}
					});
			}

			SendJson(*playerSession->session, PacketId::S2C_CharacterListResult, { {"result",result},{"characters",std::move(list)} });
		});
}

void GameServer::HandleWorldList(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || playerSession->worldQueryPending)
	{
		return; // 이미 조회 중이면 곧 나갈 응답 하나로 답한다.
	}

	const uint64_t sessionId = session->Id();
	const uint64_t accountId = playerSession->accountId;

	playerSession->worldQueryPending = true;
	store_.ListCharacters(accountId, 0, // 0: 모든 월드. 읽기만 하고 만들지 않는다.
		[this, sessionId, accountId](AuthResult result, std::vector<CharacterInfo> characters)
		{
			PlayerSession* playerSession = sessions_.Find(sessionId);
			if (!playerSession)
			{
				return; // 결과가 오기 전에 끊겼다.
			}
			playerSession->worldQueryPending = false;
			if (playerSession->accountId != accountId)
			{
				return; // 이 세션의 계정이 바뀌었다.
			}

			nlohmann::json list = nlohmann::json::array();
			for (const WorldDef& world : kWorlds)
			{
				int population = 0;
				sessions_.ForEach([&](PlayerSession& other)
					{
						if (other.state == LoginState::InWorld && other.worldId == world.id)
						{
							++population;
						}
					});

				nlohmann::json entry = { {"worldId",world.id},{"name",std::string(world.name)},{"population",population} };
				if (result == AuthResult::Ok) // DB가 실패해도 월드는 고를 수 있게 하고 캐릭터 수만 뺀다.
				{
					entry["characterCount"] = std::count_if(characters.begin(), characters.end(),
						[&world](const CharacterInfo& c) { return c.worldId == world.id; });
				}
				list.push_back(std::move(entry));
			}
			SendJson(*playerSession->session, PacketId::S2C_WorldList, { {"result",AuthResult::Ok},{"worlds",std::move(list)} });
		});
}

void GameServer::HandleSelectWorld(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());

	// 처음 고르기(LoggedIn) 또는 다시 고르기 (InWorld, 방 마을 밖에서만)
	const bool canSelect = playerSession && (playerSession->state == LoginState::LoggedIn
		|| (playerSession->state == LoginState::InWorld && playerSession->roomId == 0 && playerSession->location == PlayerLocation::None));
	if (!canSelect)
	{
		SendJson(*session, PacketId::S2C_SelectWorldResult, { {"result",AuthResult::InvalidRequest} });
		return;
	}

	auto it = req.find("worldId");
	const WorldDef* world = nullptr;
	if (it != req.end() && it->is_number_integer())
	{
		world = FindWorld(it->get<int64_t>());
	}

	if (!world)
	{
		spdlog::warn("[Logic] session {} select unknown world", session->Id());
		SendJson(*session, PacketId::S2C_SelectWorldResult, { {"result",AuthResult::InvalidRequest} });
		return;
	}

	// 월드를 다시 고르면 캐릭터도 다시 고르게 된다.
	if (playerSession->state == LoginState::InWorld)
	{
		playerSession->character = CharacterInfo();
	}

	playerSession->state = LoginState::InWorld;
	playerSession->worldId = world->id;
	spdlog::info("[Logic] session {} accountId={} entered world {}", session->Id(), playerSession->accountId, world->id);

	SendJson(*session, PacketId::S2C_SelectWorldResult, { {"result",AuthResult::Ok},{"worldId",world->id} });
}

void GameServer::HandleSelectCharacter(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	RequestCharacterSelect(session, GetCharacterIdField(req), 0);
}

void GameServer::HandleSwitchCharacter(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	const uint64_t characterId = GetCharacterIdField(req);
	const int32_t switchRequestId = GetSwitchRequestId(req, "switchRequestId");
	if (switchRequestId == 0)
	{
		SendSwitchResult(*session, 0, "rejected", characterId, { {"reason", "잘못된 전환 요청 번호입니다."} });
		return;
	}

	RequestCharacterSelect(session, characterId, switchRequestId);
}

void GameServer::RequestCharacterSelect(const std::shared_ptr<ISession>& session, uint64_t characterId, int32_t switchRequestId)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());

	const auto reject = [switchRequestId, characterId](ISession& target, const char* reason)
	{
		if (switchRequestId != 0)
		{
			SendSwitchResult(target, switchRequestId, "rejected", characterId, { {"reason", reason} });
		}
		else
		{
			SendSelectCharacterRejected(target, reason);
		}
	};

	if (const char* reason = SelectCharacterRejectReason(playerSession, rooms_, characterId, switchRequestId != 0))
	{
		reject(*session, reason);
		return;
	}
	if (characterId == 0)
	{
		reject(*session, "잘못된 캐릭터 요청입니다.");
		return;
	}
	const uint64_t sessionId = session->Id();
	const uint64_t accountId = playerSession->accountId;
	const uint16_t worldId = static_cast<uint16_t>(playerSession->worldId);

	playerSession->characterQueryPending = true;
	store_.ListCharacters(accountId, worldId, // 이 월드 것만 온다. 다른 월드의 내 캐릭터도 아래에서 못 찾아 거절된다.
		[this, sessionId, accountId, worldId, characterId, switchRequestId, reject](AuthResult result, std::vector<CharacterInfo>characters)
		{
			PlayerSession* playerSession = sessions_.Find(sessionId);
			if (!playerSession)
			{
				return; // 결과가 오기전에 끊김.
			}
			playerSession->characterQueryPending = false;
			if (playerSession->accountId != accountId)
			{
				return; // 계정이 바뀜.
			}

			if (result != AuthResult::Ok)
			{
				if (switchRequestId != 0)
				{
					reject(*playerSession->session, "캐릭터 정보를 불러오지 못했습니다.");
				}
				else
				{
					SendJson(*playerSession->session, PacketId::S2C_SelectCharacterResult, { {"result",result} });
				}
				return;
			}
			
			// DB를 기다리는 사이에 월드를 다시 골랐거나 레이드가 시작됐다면 캐릭터를 바꾸면 안된다.
			if (playerSession->worldId != worldId)
			{
				reject(*playerSession->session, "월드를 먼저 선택해 주세요.");
				return;
			}
			if (const char* reason = SelectCharacterRejectReason(playerSession, rooms_, characterId, switchRequestId != 0))
			{
				reject(*playerSession->session, reason);
				return;
			}

			auto found = std::find_if(characters.begin(), characters.end(),
				[characterId](const CharacterInfo& characterInfo)
				{
					return characterInfo.characterId == characterId;
				});

			if (found == characters.end())
			{
				spdlog::warn("[Logic] session {} accountId={} select not-owned character {}", sessionId, accountId, characterId);
				reject(*playerSession->session, "선택할 수 없는 캐릭터입니다.");
				return;
			}

			RemoveJoinRequests(sessionId); // 방장이 본 캐릭터와 다른 캐릭터가 들어가지 않게.
			if (switchRequestId != 0)
			{
				if (!playerSession->disconnecting) // 끊기는 세션은 OnDisconnected가 정리한다. 티켓을 새로 만들지 않는다.
				{
					BeginCharacterSwitch(*playerSession, switchRequestId, std::move(*found));
				}
				return;
			}

			playerSession->character = std::move(*found);
			spdlog::info("[Logic] session {} accountId={} selected character {} ({})",
				sessionId, accountId, characterId, playerSession->character.name);

			SendJson(*playerSession->session, PacketId::S2C_SelectCharacterResult,
				{ {"result", AuthResult::Ok}, {"characterId", characterId}, {"switchedInTown", false} });
		});
}

void GameServer::BeginCharacterSwitch(PlayerSession& playerSession, int32_t switchRequestId, CharacterInfo target)
{
	CharacterSwitch& sw = playerSession.characterSwitch;
	sw = CharacterSwitch{};
	sw.requestId = switchRequestId;
	sw.previous = playerSession.character;
	sw.previousDediSessionId = playerSession.townDediSessionId;

	spdlog::info("[Switch] session {} request {} character {} -> {}", playerSession.session->Id(), switchRequestId, sw.previous.characterId, target.characterId);
	SendSwitchResult(*playerSession.session, switchRequestId, "accepted", target.characterId);

	// 이전 캐릭터의 방·매칭은 character를 바꾸기 전에 정리한다 (파티는 복구해도 되돌리지 않는다). 마을 연결은 도착이 확인될 때까지 둔다.
	StopMatching(playerSession, MatchingReason::Unavailable);
	LeaveRoom(playerSession);

	playerSession.character = std::move(target);
	ClearTown(playerSession); // 이전 마을은 sw가 들고 있다. 이제부터 세션의 위치는 대상 캐릭터의 이동이다.
	if (!TryRejoinRaid(playerSession))
	{
		SendToTown(playerSession);
	}
}

void GameServer::HandleRoomList(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || playerSession->state != LoginState::InWorld)
	{
		SendJson(*session, PacketId::S2C_RoomListResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	// keyword는 선택이다. 없거나 비면 전체 목록. (GetString은 빈 문자열을 거절해서 쓰지 않는다)
	std::string keyword;
	if (auto it = req.find("keyword"); it != req.end())
	{
		if (!it->is_string() || it->get_ref<const std::string&>().size() > kMaxRoomTitleLen)
		{
			SendJson(*session, PacketId::S2C_RoomListResult, { {"result",RoomResult::InvalidRequest} });
			return;
		}
		keyword = ToLowerAscii(it->get<std::string>());
	}

	// 1) 제목에 검색어가 있는 방만 고른다
	std::vector<const Room*> found;
	rooms_.ForEach([&](const Room& room)
		{
			if (keyword.empty() || ToLowerAscii(room.title).find(keyword) != std::string::npos)
			{
				found.push_back(&room);
			}
		});

	// 2) 최근에 만든 방부터. unordered_map은 순서가 없어서, 정렬하지 않으면 잘릴 때 아무 방이나 빠진다
	std::sort(found.begin(), found.end(), [](const Room* a, const Room* b) { return a->roomId > b->roomId; });

	// 3) 개수와 크기 제한까지만 담는다
	nlohmann::json list = nlohmann::json::array();
	size_t bytes = 0;
	for (const Room* room : found)
	{
		std::string hostName;
		for (const RoomMember& member : room->members)
		{
			if (member.sessionId == room->hostSessionId)
			{
				hostName = member.name;
				break;
			}
		}

		nlohmann::json entry = { {"roomId", room->roomId}, {"title", room->title}, {"hostName", hostName}, {"memberCount", room->members.size()}, {"maxMembers", kMaxRoomMembers} };
		bytes += entry.dump().size() + 1; // +1은 쉼표
		if (list.size() >= kMaxRoomListCount || bytes > kMaxRoomListBytes)
		{
			break;
		}
		list.push_back(std::move(entry));
	}

	SendJson(*session, PacketId::S2C_RoomListResult, { {"result",RoomResult::Ok},{"rooms",std::move(list)} });
}

void GameServer::HandleCreateRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());

	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->roomId != 0 || IsMatching(*playerSession)
		|| HasOfflineSeat(playerSession->character.characterId))
	{
		// 월드, 캐릭터를 아직 안 골랐거나 이미 방에 있음(오프라인 자리 포함), 매칭 중.
		SendJson(*session, PacketId::S2C_CreateRoomResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	std::string title;
	if (!GetString(req, "title", kMaxRoomTitleLen, title))
	{
		SendJson(*session, PacketId::S2C_CreateRoomResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	Room& room = rooms_.Create(std::move(title), MakeMember(*playerSession));
	SetRoomId(*playerSession, room.roomId);

	spdlog::info("[Logic] session {} character {} created room {}", session->Id(), playerSession->character.characterId, room.roomId);
	SendJson(*session, PacketId::S2C_CreateRoomResult, { {"result",RoomResult::Ok},{"room",RoomToJson(room)}});
}

void GameServer::HandleJoinRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->roomId != 0 || IsMatching(*playerSession)
		|| HasOfflineSeat(playerSession->character.characterId))
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	auto it = req.find("roomId");
	if (it == req.end() || !it->is_number_unsigned())
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	Room* room = rooms_.Find(it->get<uint64_t>());
	if (!room)
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::RoomNotFound},{"roomId",it->get<uint64_t>()} });
		return;
	}
	if (room->state != RoomState::Waiting)
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::RoomInGame},{"roomId",it->get<uint64_t>()} });
		return;
	}
	if (room->members.size() >= kMaxRoomMembers)
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::RoomFull},{"roomId",it->get<uint64_t>()} });
		return;
	}

	const uint64_t sessionId = session->Id();
	const auto isMine = [sessionId](const RoomMember& request) { return request.sessionId == sessionId; };

	// 이미 신청한 방이면 다시 알리지 않는다 (버튼 연타).
	if (std::any_of(room->joinRequests.begin(), room->joinRequests.end(), isMine))
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::JoinPending},{"roomId",room->roomId} });
		return;
	}

	size_t myRequests = 0;
	rooms_.ForEach([&](const Room& other)
		{
			myRequests += std::count_if(other.joinRequests.begin(), other.joinRequests.end(), isMine);
		});
	if (myRequests >= kMaxJoinRequest || room->joinRequests.size() >= kMaxRoomJoinRequests)
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::TooManyJoinRequests},{"roomId",room->roomId} });
		return;
	}

	room->joinRequests.push_back(MakeMember(*playerSession));
	spdlog::info("[Logic] session {} character {} requested to join room {}", sessionId, playerSession->character.characterId, room->roomId);

	SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::JoinPending},{"roomId",room->roomId} });
	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room",RoomToJson(*room)} });
}

void GameServer::HandleAnswerJoinRequest(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	uint64_t characterId = 0;
	bool accept = false;
	const bool validFields = GetUInt(req, "characterId", UINT64_MAX, characterId) && GetBool(req, "accept", accept);

	const auto reply = [&](RoomResult result)
		{
			SendJson(*session, PacketId::S2C_AnswerJoinResult, { {"result", result}, {"characterId", characterId} });
		};

	// 목록은 방 전원이 보지만 응답은 방장만. 클라가 버튼을 숨겨도 서버가 반드시 확인한다.
	PlayerSession* host = sessions_.Find(session->Id());
	Room* room = (host && host->roomId != 0) ? rooms_.Find(host->roomId) : nullptr;
	if (!validFields || !room || room->hostSessionId != session->Id())
	{
		reply(RoomResult::InvalidRequest);
		return;
	}

	auto it = std::find_if(room->joinRequests.begin(), room->joinRequests.end(),
		[characterId](const RoomMember& request) { return request.characterId == characterId; });
	if (it == room->joinRequests.end())
	{
		reply(RoomResult::JoinRequestNotFound);
		return;
	}

	// 신청할 때 한 검사를 다시 한다. 그 사이 방 상태가 바뀌었을 수 있다.
	if (accept && room->state != RoomState::Waiting)
	{
		reply(RoomResult::RoomInGame);
		return;
	}
	if (accept && room->members.size() >= kMaxRoomMembers)
	{
		reply(RoomResult::RoomFull);
		return;
	}

	const uint64_t applicantSessionId = it->sessionId;
	room->joinRequests.erase(it); // 여기서부터 it은 무효.

	PlayerSession* applicant = sessions_.Find(applicantSessionId);
	const bool applicantValid = applicant && !applicant->disconnecting && CanUseRoom(*applicant) && applicant->roomId == 0;
	if (!applicantValid || !accept)
	{
		if (applicantValid)
		{
			SendJson(*applicant->session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::JoinRejected},{"roomId",room->roomId} });
		}
		spdlog::info("[Logic] room {} join request of character {} removed (accept={})", room->roomId, characterId, accept);
		reply(applicantValid ? RoomResult::Ok : RoomResult::JoinRequestNotFound);
		BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room",RoomToJson(*room)} });
		return;
	}

	room->members.push_back(MakeMember(*applicant));
	SetRoomId(*applicant, room->roomId); // 다른 방에 한 신청도 여기서 지워진다.
	spdlog::info("[Logic] session {} character {} joined room {} ({}/{})", applicantSessionId, characterId, room->roomId, room->members.size(), kMaxRoomMembers);

	const nlohmann::json roomJson = RoomToJson(*room);
	SendJson(*applicant->session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::Ok},{"roomId",room->roomId},{"room",roomJson} });
	reply(RoomResult::Ok);
	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room",roomJson} }, applicantSessionId); // 들어온 본인은 제외.

	if (room->members.size() >= kMaxRoomMembers)
	{
		RejectAllJoinRequests(*room, RoomResult::RoomFull);
	}
}

void GameServer::HandleCancelJoinRequest(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	uint64_t roomId = 0;
	RoomResult result = RoomResult::InvalidRequest;

	if (GetUInt(req, "roomId", UINT64_MAX, roomId))
	{
		result = RoomResult::JoinRequestNotFound;
		const uint64_t sessionId = session->Id();
		Room* room = rooms_.Find(roomId);
		if (room && std::erase_if(room->joinRequests, [sessionId](const RoomMember& request) { return request.sessionId == sessionId; }) > 0)
		{
			result = RoomResult::Ok;
			BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room",RoomToJson(*room)} });
		}
	}
	SendJson(*session, PacketId::S2C_CancelJoinResult, { {"result",result},{"roomId",roomId} });
}

void GameServer::HandleLeaveRoom(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	// 캐릭터 전환 중에는 플레이어가 요청한 탈퇴만 막는다. 서버 내부 정리(LeaveRoom)는 그대로 동작한다.
	if (!playerSession || playerSession->roomId == 0 || playerSession->characterSwitch.requestId != 0)
	{
		SendJson(*session, PacketId::S2C_LeaveRoomResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	// 전투 중에 방만 나가면 레이드에 방 없는 사람이 남는다. 레이드 나가기(HandleLeaveRaid)와 같은 조건으로 막는다. 재입장 중도 같다.
	if (const Room* room = rooms_.Find(playerSession->roomId);
		room && (playerSession->location == PlayerLocation::InRaid || playerSession->location == PlayerLocation::RaidRejoinPending)
		&& room->state == RoomState::InGame && room->inCombat)
	{
		SendJson(*session, PacketId::S2C_LeaveRoomResult, { {"result",RoomResult::RoomInGame} });
		return;
	}

	LeaveRoom(*playerSession);
	SendJson(*session, PacketId::S2C_LeaveRoomResult, { {"result",RoomResult::Ok} });
}

bool GameServer::IsRaidLocked(const CharacterInfo& character) const
{
	if (!gameConfig_.weeklyLock)
	{
		return false;
	}
	const auto it = clearedAt_.find(character.characterId);
	const int64_t clearedAt = std::max(character.lastClearAt, it != clearedAt_.end() ? it->second : int64_t{ 0 });
	return clearedAt >= LastWeeklyReset(UnixNow());
}

std::vector<uint64_t> GameServer::FindRaidLockedMembers(const Room& room)
{
	std::vector<uint64_t> locked;
	for (const RoomMember& member : room.members)
	{
		const PlayerSession* memberSession = sessions_.Find(member.sessionId);
		if (memberSession && IsRaidLocked(memberSession->character))
		{
			locked.push_back(member.characterId);
		}
	}
	return locked;
}

bool GameServer::HasBusyMember(const Room& room)
{
	return std::any_of(room.members.begin(), room.members.end(),
		[this](const RoomMember& member)
		{
			const PlayerSession* memberSession = sessions_.Find(member.sessionId);
			return memberSession && (memberSession->location == PlayerLocation::TownPending
				|| memberSession->location == PlayerLocation::RaidRejoinPending
				|| (memberSession->location == PlayerLocation::InRaid && IsRaidDediInGame(memberSession->raidDediSessionId)));
		});
}

void GameServer::RecordRaidClear(const Room& room)
{
	RaidClearRecord record;
	record.clearedAt = UnixNow();
	record.members = room.starters;

	const int64_t weekStart = LastWeeklyReset(record.clearedAt);
	std::erase_if(clearedAt_, [weekStart](const auto& entry) { return entry.second < weekStart; }); // 지난주 기록은 더 볼 일이 없다.
	for (const RaidClearMember& member : record.members)
	{
		clearedAt_[member.characterId] = record.clearedAt;
	}

	store_.SaveRaidClear(std::move(record), [this, matchId = room.matchId, roomId = room.roomId](RaidClearSaveResult result)
		{
			spdlog::info("[Raid] room {} matchId={} clear saved={} firstClear={}", roomId, matchId, result.saved, result.isFirst);

			nlohmann::json body = { {"matchId", matchId}, {"firstClear", result.isFirst} };
			if (!result.firstClear.members.empty())
			{
				nlohmann::json members = nlohmann::json::array();
				for (const RaidClearMember& member : result.firstClear.members)
				{
					members.push_back({ {"characterId", member.characterId}, {"name", member.name}, {"classId", member.classId} });
				}
				body["record"] = { {"clearedAt", result.firstClear.clearedAt}, {"members", std::move(members)} };
			}

			// 방을 나갔어도 그 레이드 안에 있으면 받는다. 마을이나 다른 레이드로 간 사람에게는 보내지 않는다.
			sessions_.ForEach([&](PlayerSession& playerSession)
				{
					if (!playerSession.disconnecting && playerSession.raidMatchId == matchId
						&& (playerSession.location == PlayerLocation::InRaid || playerSession.location == PlayerLocation::RaidRejoinPending))
					{
						SendJson(*playerSession.session, PacketId::S2C_RaidCleared, body);
					}
				});
		});
}

void GameServer::HandleStartRaid(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->roomId == 0)
	{
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::InvalidRequest} });
		return;
	}

	Room* room = rooms_.Find(playerSession->roomId);
	if (!room)
	{
		// roomId는 있는데 방이 없다 == 코드 버그.
		spdlog::error("[Raid] session {} has roomId {} but room not found", session->Id(), playerSession->roomId);
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::ServerError} });
		return;
	}

	if (room->hostSessionId != session->Id())
	{
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::NotHost} });
		return;
	}

	if (room->state != RoomState::Waiting)
	{
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::AlreadyStarting} });
		return;
	}

	// 오프라인 자리는 이번 레이드에 넣지 않는다 (도중에 돌아오면 재입장으로 들어온다).
	const size_t connectedMembers = std::count_if(room->members.begin(), room->members.end(),
		[](const RoomMember& member) { return member.sessionId != 0; });
	if (connectedMembers < gameConfig_.minMembersToStart)
	{
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::NotEnoughMembers} });
		return;
	}

	// 이번 주에 깬 멤버가 있으면 누구 때문인지 알려 주고 시작하지 않는다. 오프라인 자리는 안 가므로 보지 않는다.
	const std::vector<uint64_t> locked = FindRaidLockedMembers(*room);
	if (!locked.empty())
	{
		spdlog::info("[Raid] room {} start rejected: {} member(s) already cleared this week", room->roomId, locked.size());
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::RaidLocked},
			{"characterIds", locked}, {"resetInSec", SecondsToNextReset(UnixNow())} });
		return;
	}

	// 아직 앞선 레이드 안에 있거나(클리어 후 대기) 이동 중인 멤버가 있으면 시작하지 않는다.
	// InRaid여도 그 데디가 Idle을 보고해 레이드가 끝났으면 막지 않는다.
	if (HasBusyMember(*room))
	{
		spdlog::info("[Raid] room {} start rejected: a member is still in raid or traveling", room->roomId);
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::InvalidRequest} });
		return;
	}

	// 혼자면 물어볼 사람이 없으므로 바로 시작한다.
	if (gameConfig_.readyCheckSec > 0 && connectedMembers > 1)
	{
		if (!FindIdleRaidDedi() && launcher_.LaunchCapacity() == 0) // 다 수락한 뒤에 실패하지 않게 먼저 본다.
		{
			SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::NoServerAvailable} });
			return;
		}
		SendJson(*session, PacketId::S2C_StartRaidResult, { {"result",StartRaidResult::Ok} });
		BeginReadyCheck(*room);
		return;
	}

	const StartRaidResult result = TryStartRaid(*room);
	SendJson(*session, PacketId::S2C_StartRaidResult, { {"result", result} });
	if (result != StartRaidResult::Ok)
	{
		return;
	}
	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*room)} }, session->Id());
	RejectAllJoinRequests(*room, RoomResult::RoomInGame);
}

bool GameServer::IsDediUsable(const DediInfo& dedi)
{
	const PlayerSession* dediSession = sessions_.Find(dedi.sessionId);
	return !dediSession || !dediSession->disconnecting; // 세션이 없으면 TryStartRaid에서 ServerError로 잡는다.
}

void GameServer::BeginReadyCheck(Room& room)
{
	room.state = RoomState::ReadyCheck;
	room.readyCheckId = nextReadyCheckId_++;
	room.startedAt = std::chrono::steady_clock::now();
	room.readyAccepted.clear();

	nlohmann::json asked = nlohmann::json::array();
	for (const RoomMember& member : room.members)
	{
		if (member.sessionId == 0)
		{
			continue; // 오프라인 자리는 이번 레이드에 안 가므로 묻지 않는다.
		}
		asked.push_back(member.characterId);
		if (member.sessionId == room.hostSessionId)
		{
			room.readyAccepted.push_back(member.characterId);
		}
	}

	spdlog::info("[Raid] room {} ready check {} started ({} members)", room.roomId, room.readyCheckId, asked.size());
	BroadcastRoom(room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(room)} });
	BroadcastRoom(room, PacketId::S2C_ReadyCheck, { {"checkId", room.readyCheckId}, {"acceptSec", gameConfig_.readyCheckSec},
		{"members", std::move(asked)}, {"accepted", room.readyAccepted} });
}

void GameServer::EndReadyCheck(Room& room)
{
	room.state = RoomState::Waiting;
	room.readyCheckId = 0;
	room.readyAccepted.clear();
}

void GameServer::CancelReadyCheck(Room& room, CancelReason reason, const std::vector<uint64_t>& characterIds)
{
	if (room.state != RoomState::ReadyCheck)
	{
		return;
	}

	spdlog::info("[Raid] room {} ready check {} cancelled (reason={})", room.roomId, room.readyCheckId, static_cast<int>(reason));
	EndReadyCheck(room);
	BroadcastRoom(room, PacketId::S2C_StartCancelled, { {"reason", reason}, {"characterIds", characterIds} });
	BroadcastRoom(room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(room)} });
}

void GameServer::HandleReadyResponse(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	uint64_t checkId = 0;
	bool accept = false;
	PlayerSession* playerSession = sessions_.Find(session->Id());
	Room* room = (playerSession && playerSession->roomId != 0) ? rooms_.Find(playerSession->roomId) : nullptr;

	// 끝난 창에 늦게 누른 답이 새 준비 확인에 적용되지 않게 번호를 비교한다. 창은 이미 55나 48로 닫혔으므로 응답하지 않는다.
	if (!room || !GetUInt(req, "checkId", UINT64_MAX, checkId) || !GetBool(req, "accept", accept)
		|| room->state != RoomState::ReadyCheck || room->readyCheckId != checkId)
	{
		spdlog::info("[Raid] session {} ready response ignored", session->Id());
		return;
	}

	const uint64_t characterId = playerSession->character.characterId;
	if (!accept)
	{
		CancelReadyCheck(*room, CancelReason::Declined, { characterId }); // 이미 수락한 사람도 시작 전에는 마음을 바꿀 수 있다.
		return;
	}

	if (std::find(room->readyAccepted.begin(), room->readyAccepted.end(), characterId) != room->readyAccepted.end())
	{
		return; // 버튼 연타. 한 사람이 두 번 세어지면 안 된다.
	}
	room->readyAccepted.push_back(characterId);
	BroadcastRoom(*room, PacketId::S2C_ReadyState, { {"checkId", checkId}, {"characterId", characterId} });

	const size_t connectedMembers = std::count_if(room->members.begin(), room->members.end(),
		[](const RoomMember& member) { return member.sessionId != 0; });
	if (room->readyAccepted.size() < connectedMembers)
	{
		return;
	}

	// 모두 수락. 기다리는 사이 이동을 시작했거나, 먼저 나온 레이드를 남은 파티가 깨서 잠긴 멤버가 있으면 시작하지 않는다.
	// 방장이 다시 시작을 누르면 정확한 이유(RaidLocked 등)를 받는다.
	if (HasBusyMember(*room) || !FindRaidLockedMembers(*room).empty())
	{
		CancelReadyCheck(*room, CancelReason::ServerFailed, {});
		return;
	}

	// 레이드 서버도 그사이 없어졌을 수 있다.
	const uint64_t finishedCheckId = room->readyCheckId;
	const StartRaidResult result = TryStartRaid(*room);
	if (result != StartRaidResult::Ok)
	{
		CancelReadyCheck(*room, result == StartRaidResult::NoServerAvailable ? CancelReason::NoServer : CancelReason::ServerFailed, {});
		return;
	}

	room->readyCheckId = 0;
	room->readyAccepted.clear();
	spdlog::info("[Raid] room {} ready check {} all accepted", room->roomId, finishedCheckId);
	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*room)} }); // Starting. 방장은 51을 이미 받았으므로 방장에게도 보낸다.
	RejectAllJoinRequests(*room, RoomResult::RoomInGame);
}

void GameServer::TickReadyChecks(std::chrono::steady_clock::time_point now)
{
	rooms_.ForEach([&](Room& room)
		{
			if (room.state != RoomState::ReadyCheck || now - room.startedAt < std::chrono::seconds(gameConfig_.readyCheckSec))
			{
				return;
			}

			std::vector<uint64_t> noAnswer;
			for (const RoomMember& member : room.members)
			{
				if (member.sessionId != 0
					&& std::find(room.readyAccepted.begin(), room.readyAccepted.end(), member.characterId) == room.readyAccepted.end())
				{
					noAnswer.push_back(member.characterId);
				}
			}
			CancelReadyCheck(room, CancelReason::ReadyTimeout, noAnswer); // 방을 지우지 않으므로 ForEach 안에서 불러도 된다.
		});
}

DediInfo* GameServer::FindIdleRaidDedi()
{
	return dedis_.FindIdle([this](const DediInfo& candidate) { return IsDediUsable(candidate); });
}

StartRaidResult GameServer::TryStartRaid(Room& room)
{
	if (DediInfo* dedi = FindIdleRaidDedi())
	{
		PlayerSession* dediSession = sessions_.Find(dedi->sessionId);
		if (!dediSession)
		{
			spdlog::error("[Raid] dedi serverId={} session {} not found", dedi->serverId, dedi->sessionId);
			return StartRaidResult::ServerError;
		}

		AllocateRaidToDedi(room, *dedi, *dediSession->session);
		return StartRaidResult::Ok;
	}

	// Idle 데디가 없으면 실행기로 레이드 데디를 동적 실행한다 (DESIGN 4-1 4차).
	const uint64_t launchId = launcher_.LaunchRaid(); // 실행기가 꺼져 있어도 0.
	if (launchId == 0)
	{
		return StartRaidResult::NoServerAvailable;
	}

	room.state = RoomState::Starting;
	room.launchId = launchId;
	room.startedAt = std::chrono::steady_clock::now();
	room.matchId = 0;
	room.dediSessionId = 0;
	room.acked = false;
	room.tickets.clear();

	spdlog::info("[Raid] room {} launching raid dedi launchId={} (members={})",
		room.roomId, launchId, room.members.size());
	return StartRaidResult::Ok;
}

void GameServer::HandleChat(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* sender = sessions_.Find(session->Id());
	uint64_t channelValue = 0;
	std::string text;

	const auto reject = [&](ChatResult result)
		{
			SendJson(*session, PacketId::S2C_ChatResult, { {"result",result},{"channel",channelValue} });
		};

	// 1. 형식 검사.
	if (!sender || !CanUseRoom(*sender)
		|| !GetUInt(req, "channel", static_cast<uint64_t>(ChatChannel::Whisper), channelValue)
		|| !GetString(req, "text", kMaxChatTextLen, text))
	{
		reject(ChatResult::InvalidRequest);
		return;
	}

	// 공백뿐인 글, 줄바꿈 같은 제어 문자 (가짜 시스템 메시지를 만들 수 있다)는 거절.
	const bool hasControl = std::any_of(text.begin(), text.end(), [](unsigned char c) {return c < 0x20 || c == 0x7F;});
	if (hasControl || text.find_first_not_of(' ') == std::string::npos)
	{
		reject(ChatResult::InvalidRequest);
		return;
	}

	// 2. 도배 제한. 창(5초)을 벗어난 기록을 지우고, 남은 개수로 판단한다. 채널을 합쳐서 센다.
	const auto now = std::chrono::steady_clock::now();
	while (!sender->chatTimes.empty() && now - sender->chatTimes.front() >= kChatWindow)
	{
		sender->chatTimes.pop_front();
	}

	if (sender->chatTimes.size() >= kChatBurst)
	{
		// 가장 오래된 기록이 창을 벗어나면 다시 보낼 수 있다. 거절된 채팅은 기록하지 않는다.
		const auto wait = std::chrono::ceil<std::chrono::milliseconds>(kChatWindow - (now - sender->chatTimes.front()));
		SendJson(*session, PacketId::S2C_ChatResult, { {"result",ChatResult::TooFast},{"channel",channelValue},{"retryAfterMs",wait.count()} });
		return;
	}
	sender->chatTimes.push_back(now); // 대상을 못 찾아도 센다. (귓속말로 접속자 이름을 빠르게 훑지 못하게).

	// 3. 채널별로 받을 사람을 찾아 보낸다.
	nlohmann::json chat = { {"channel",channelValue},{"characterId",sender->character.characterId},{"name",sender->character.name},{"text",text} };

	switch (static_cast<ChatChannel>(channelValue))
	{
	case ChatChannel::All:
	{
		if (!IsSameChatArea(*sender, *sender)) // 마을에도 레이드에도 없다 (캐릭터 선택 화면, 마을 로딩 중).
		{
			reject(ChatResult::InvalidRequest);
			return;
		}

		sessions_.ForEach([&](PlayerSession& receiver)
			{
				if (!receiver.disconnecting && IsSameChatArea(*sender, receiver))
				{
					SendJson(*receiver.session, PacketId::S2C_Chat, chat);
				}
			});
		break;
	}

	case ChatChannel::Party:
	{
		const Room* room = sender->roomId != 0 ? rooms_.Find(sender->roomId) : nullptr;
		if (!room)
		{
			reject(ChatResult::NotInParty);
			return;
		}

		BroadcastRoom(*room, PacketId::S2C_Chat, chat);	 // 본인 포함.
		break;
	}

	case ChatChannel::Whisper:
	{
		std::string targetName;
		if (!GetString(req, "targetName", kMaxChatNameLen, targetName) || targetName == sender->character.name)
		{
			reject(ChatResult::InvalidRequest);
			return;
		}

		PlayerSession* target = nullptr;
		sessions_.ForEach([&](PlayerSession& candidate)
			{
				if (!candidate.disconnecting && CanUseRoom(candidate) && candidate.character.name == targetName)
				{
					target = &candidate;
				}
			});

		if (!target)
		{
			reject(ChatResult::TargetNotFound);
			return;
		}

		chat["targetName"] = targetName;
		SendJson(*target->session, PacketId::S2C_Chat, chat);
		SendJson(*session, PacketId::S2C_Chat, chat);
		break;
	}
	}

	// 사적인 대화라 내용은 남기지 않는다.
	spdlog::info("[Chat] session {} channel {} len {}", session->Id(), channelValue, text.size());
}

void GameServer::HandleStartMatching(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->roomId != 0
		|| playerSession->location != PlayerLocation::InTown || IsMatching(*playerSession))
	{
		SendJson(*session, PacketId::S2C_MatchingFailed, { {"result", MatchingResult::InvalidRequest} });
		return;
	}
	if (IsRaidLocked(playerSession->character))
	{
		SendJson(*session, PacketId::S2C_MatchingFailed, { {"result", MatchingResult::RaidLocked}, {"resetInSec", SecondsToNextReset(UnixNow())} });
		return;
	}

	RemoveJoinRequests(session->Id()); // 매칭 중에 방장이 수락해서 방에 들어가는 일이 없게.

	MatchEntry entry;
	entry.sessionId = session->Id();
	entry.classId = playerSession->character.classId;
	entry.queuedAt = std::chrono::steady_clock::now();
	matchQueue_.Add(entry);

	spdlog::info("[Match] session {} character {} class {} queued ({} waiting)",
		session->Id(), playerSession->character.characterId, entry.classId, matchQueue_.Size());
	SendMatchingState(*playerSession, MatchingState::Queued, MatchingReason::Requested);
	// 4명을 모으는 일은 다음 틱(1초 안)에 TickMatching이 한다.
}

void GameServer::HandleCancelMatching(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || !matchQueue_.Find(session->Id()))
	{
		SendJson(*session, PacketId::S2C_MatchingFailed, { {"result", MatchingResult::InvalidRequest} });
		return;
	}
	StopMatching(*playerSession, MatchingReason::Cancelled);
}

void GameServer::HandleAnswerMatch(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	uint64_t checkId = 0;
	bool accept = false;
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || !GetUInt(req, "checkId", UINT64_MAX, checkId) || !GetBool(req, "accept", accept))
	{
		SendJson(*session, PacketId::S2C_MatchingFailed, { {"result", MatchingResult::InvalidRequest} });
		return;
	}

	// 내 수락 창의 번호와 같아야 한다. 끝난 창이나 남의 창에 한 답은 여기서 걸린다.
	auto it = matchChecks_.find(checkId);
	if (it == matchChecks_.end() || playerSession->matchCheckId != checkId)
	{
		SendJson(*session, PacketId::S2C_MatchingFailed, { {"result", MatchingResult::CheckExpired} });
		return;
	}

	if (!accept)
	{
		StopMatching(*playerSession, MatchingReason::Cancelled);
		return;
	}

	MatchCheck& check = it->second;
	if (std::find(check.accepted.begin(), check.accepted.end(), session->Id()) != check.accepted.end())
	{
		return; // 버튼 연타. 한 사람이 두 번 세어지면 안 된다.
	}
	check.accepted.push_back(session->Id());

	for (const MatchEntry& member : check.members)
	{
		if (PlayerSession* memberSession = sessions_.Find(member.sessionId))
		{
			SendJson(*memberSession->session, PacketId::S2C_MatchAccepted,
				{ {"checkId", checkId}, {"accepted", check.accepted.size()}, {"total", check.members.size()} });
		}
	}

	if (check.accepted.size() < check.members.size())
	{
		return;
	}

	const MatchCheck done = std::move(check);
	matchChecks_.erase(it); // 여기서부터 check와 it은 무효.
	StartMatchedRaid(done);
}

bool GameServer::IsMatching(const PlayerSession& playerSession) const
{
	return playerSession.matchCheckId != 0 || matchQueue_.Find(playerSession.session->Id()) != nullptr;
}

void GameServer::SendMatchingState(PlayerSession& playerSession, MatchingState state, MatchingReason reason)
{
	nlohmann::json json = { {"state", state}, {"reason", reason} };
	if (const MatchEntry* entry = matchQueue_.Find(playerSession.session->Id()); entry && state == MatchingState::Queued)
	{
		const auto now = std::chrono::steady_clock::now();
		json["mode"] = matchQueue_.IsQuick(*entry, now) ? MatchingMode::Quick : MatchingMode::Custom;
		json["waitedSec"] = std::chrono::duration_cast<std::chrono::seconds>(now - entry->queuedAt).count();
	}
	SendJson(*playerSession.session, PacketId::S2C_MatchingState, json);
}

void GameServer::StopMatching(PlayerSession& playerSession, MatchingReason reason)
{
	const uint64_t sessionId = playerSession.session->Id();
	if (playerSession.matchCheckId != 0)
	{
		FailMatchCheck(playerSession.matchCheckId, { sessionId }, reason);
	}
	else if (matchQueue_.Remove(sessionId))
	{
		spdlog::info("[Match] session {} left queue reason={}", sessionId, static_cast<int>(reason));
		SendMatchingState(playerSession, MatchingState::None, reason);
	}
}

void GameServer::BeginMatchCheck(std::vector<MatchEntry> members)
{
	const uint64_t checkId = nextMatchCheckId_++;
	for (const MatchEntry& member : members)
	{
		if (PlayerSession* playerSession = sessions_.Find(member.sessionId))
		{
			playerSession->matchCheckId = checkId;
			SendJson(*playerSession->session, PacketId::S2C_MatchFound,
				{ {"checkId", checkId}, {"acceptSec", gameConfig_.matchAcceptSec}, {"total", members.size()} });
		}
	}
	spdlog::info("[Match] check {} started ({} players)", checkId, members.size());

	MatchCheck& check = matchChecks_[checkId];
	check.checkId = checkId;
	check.members = std::move(members);
	check.startedAt = std::chrono::steady_clock::now();
}

void GameServer::FailMatchCheck(uint64_t checkId, const std::vector<uint64_t>& quitters, MatchingReason quitReason)
{
	auto it = matchChecks_.find(checkId);
	if (it == matchChecks_.end())
	{
		return;
	}
	const std::vector<MatchEntry> members = std::move(it->second.members);
	matchChecks_.erase(it);

	spdlog::info("[Match] check {} failed ({} quit, reason={})", checkId, quitters.size(), static_cast<int>(quitReason));

	ReturnToQueue(members, quitters, quitReason, MatchingReason::OtherDeclined);
}

void GameServer::ReturnToQueue(const std::vector<MatchEntry>& members, const std::vector<uint64_t>& quitters,
	MatchingReason quitReason, MatchingReason othersReason)
{
	const auto now = std::chrono::steady_clock::now();
	for (MatchEntry entry : members) // 복사: quickNotified를 고쳐서 다시 넣는다.
	{
		PlayerSession* playerSession = sessions_.Find(entry.sessionId);
		if (!playerSession)
		{
			continue;
		}
		playerSession->matchCheckId = 0;

		if (std::find(quitters.begin(), quitters.end(), entry.sessionId) != quitters.end())
		{
			SendMatchingState(*playerSession, MatchingState::None, quitReason);
			continue;
		}
		if (playerSession->disconnecting)
		{
			continue; // 곧 OnDisconnected. 다시 넣지 않는다.
		}

		// queuedAt이 그대로라 원래 순서로 돌아간다. 바로 아래에서 mode를 보내므로 빠른 전환을 또 알리지 않게 표시한다.
		entry.quickNotified = matchQueue_.IsQuick(entry, now);
		matchQueue_.Add(entry);
		SendMatchingState(*playerSession, MatchingState::Queued, othersReason);
	}
}

void GameServer::StartMatchedRaid(const MatchCheck& check)
{
	// 수락한 뒤 끊기는 중이거나, 먼저 나온 레이드를 남은 파티가 그사이 깨서 잠긴 사람이 있으면 시작하지 않는다.
	std::vector<uint64_t> missing;
	for (const MatchEntry& entry : check.members)
	{
		const PlayerSession* playerSession = sessions_.Find(entry.sessionId);
		if (!playerSession || playerSession->disconnecting || IsRaidLocked(playerSession->character))
		{
			missing.push_back(entry.sessionId);
		}
	}
	if (!missing.empty())
	{
		ReturnToQueue(check.members, missing, MatchingReason::Unavailable, MatchingReason::OtherDeclined);
		return;
	}

	// 오래 기다린 순서라 첫 사람이 방장. 시작이 확정될 때까지 클라와 마을 데디에는 알리지 않는다.
	Room& room = rooms_.Create("자동 매칭", MakeMember(*sessions_.Find(check.members.front().sessionId)));
	for (size_t i = 1; i < check.members.size(); ++i)
	{
		room.members.push_back(MakeMember(*sessions_.Find(check.members[i].sessionId)));
	}

	const StartRaidResult result = TryStartRaid(room);
	if (result != StartRaidResult::Ok)
	{
		spdlog::warn("[Match] check {} raid start failed result={}, back to queue", check.checkId, static_cast<int>(result));
		rooms_.Remove(room.roomId); // 여기서부터 room은 무효.
		ReturnToQueue(check.members, {}, MatchingReason::Unavailable, MatchingReason::ServerFailed);
		return;
	}

	spdlog::info("[Match] check {} all accepted -> room {}", check.checkId, room.roomId);
	const nlohmann::json roomJson = RoomToJson(room);
	for (const MatchEntry& entry : check.members)
	{
		PlayerSession* playerSession = sessions_.Find(entry.sessionId);
		playerSession->matchCheckId = 0;
		SetRoomId(*playerSession, room.roomId); // 마을 데디에도 알린다 (파티 구분).
		SendMatchingState(*playerSession, MatchingState::None, MatchingReason::Started);
		// 클라는 45의 Ok로 방에 들어간다. RoomUpdate(48)만 보내면 "내 방이 아니다"라며 무시한다.
		SendJson(*playerSession->session, PacketId::S2C_JoinRoomResult,
			{ {"result", RoomResult::Ok}, {"roomId", room.roomId}, {"room", roomJson} });
	}
}

void GameServer::TickMatching(std::chrono::steady_clock::time_point now)
{
	// 1. 수락 시간 초과. FailMatchCheck가 matchChecks_에서 지우므로 먼저 번호만 모은다.
	std::vector<uint64_t> expired;
	for (const auto& [checkId, check] : matchChecks_)
	{
		if (now - check.startedAt >= std::chrono::seconds(gameConfig_.matchAcceptSec))
		{
			expired.push_back(checkId);
		}
	}
	for (uint64_t checkId : expired)
	{
		const MatchCheck& check = matchChecks_.at(checkId);
		std::vector<uint64_t> noAnswer;
		for (const MatchEntry& member : check.members)
		{
			if (std::find(check.accepted.begin(), check.accepted.end(), member.sessionId) == check.accepted.end())
			{
				noAnswer.push_back(member.sessionId);
			}
		}
		FailMatchCheck(checkId, noAnswer, MatchingReason::AcceptTimeout);
	}

	// 2. 모을 수 있는 만큼 모은다. 레이드 서버가 없으면 모으지 않는다 (수락 → 실패 → 다시 수락 창이 반복되지 않게).
	// 수락 대기 중인 매칭도 곧 서버를 하나씩 쓰므로 남은 서버 수보다 수락 창을 많이 띄우지 않는다.
	if (matchQueue_.Size() >= kMatchSize)
	{
		const size_t raidCapacity = dedis_.CountIdle([this](const DediInfo& candidate) { return IsDediUsable(candidate); })
			+ launcher_.LaunchCapacity();
		while (matchChecks_.size() < raidCapacity)
		{
			auto match = matchQueue_.PopMatch(now);
			if (!match)
			{
				break;
			}
			BeginMatchCheck(std::move(*match));
		}
	}

	// 3. 아직 남은 사람 중 방금 2분이 지난 사람에게 "빠른 매칭"으로 바뀌었다고 알린다.
	for (uint64_t sessionId : matchQueue_.TakeNewlyQuick(now))
	{
		if (PlayerSession* playerSession = sessions_.Find(sessionId))
		{
			SendMatchingState(*playerSession, MatchingState::Queued, MatchingReason::Requested);
		}
	}
}

void GameServer::HandleDediPacket(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, PacketId packetId, const std::vector<uint8_t>& body)
{

	// 등록은 첫 패킷(Connected)에서만, 나머지는 등록 뒤(Dedi)에서만.
	bool allowed = false;

	switch (packetId)
	{
	case PacketId::D2S_Register:
	{
		allowed = (playerSession.state == LoginState::Connected);
		break;
	}
	case PacketId::D2S_Status:
	case PacketId::D2S_Result:
	case PacketId::D2S_AllocateAck:
	case PacketId::D2S_ExpectAck:
	case PacketId::D2S_PlayerJoined:
	case PacketId::D2S_PlayerPos:
	case PacketId::D2S_PlayerLeft:
	{
		allowed = (playerSession.state == LoginState::Dedi);
		break;
	}
	default:
		break;
	}

	if (!allowed)
	{
		spdlog::warn("[Dedi] session {} packet id={} not allowed in state {}, disconnect", session->Id(), static_cast<uint16_t>(packetId), static_cast<int>(playerSession.state));
		DisconnectSession(playerSession);
		return;
	}

	nlohmann::json req;
	if (!ParseObject(playerSession, packetId, body, req))
	{
		return;
	}

	switch (packetId)
	{
	case PacketId::D2S_Register:
	{
		HandleDediRegister(session, playerSession, req);
		break;
	}

	case PacketId::D2S_Status:
	{
		HandleDediStatus(session, playerSession, req);
		break;
	}

	case PacketId::D2S_Result:
	{
		HandleDediResult(session, playerSession, req);
		break;
	}

	case PacketId::D2S_AllocateAck:
	{
		HandleDediAllocateAck(session, playerSession, req);
		break;
	}

	case PacketId::D2S_ExpectAck:
	{
		HandleDediExpectAck(session, playerSession, req);
		break;
	}

	case PacketId::D2S_PlayerJoined:
	{
		HandleDediPlayerJoined(session, playerSession, req);
		break;
	}

	case PacketId::D2S_PlayerLeft:
	{
		HandleDediPlayerLeft(session, playerSession, req);
		break;
	}

	case PacketId::D2S_PlayerPos:
	{
		HandleDediPlayerPos(session, playerSession, req);
		break;
	}

	default:
		break;
	}
	
}

void GameServer::HandleDediRegister(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	// 1. 키 먼저. 틀리면 이유를 알려 주지 않고 끊는다. (키 값은 절대 로그에 안남긴다.)
	std::string key;
	if (!gameConfig_.dediKey || !GetString(req, "key", 128, key) || !ConstantTimeEquals(key, *gameConfig_.dediKey))
	{
		spdlog::warn("[Dedi] session {} register rejected (key), disconnect", session->Id());
		DisconnectSession(playerSession);
		return;
	}

	// 2. 나머지 빌드.
	DediInfo info;
	info.sessionId = session->Id();
	uint64_t port = 0;
	std::string roleStr;

	if (!GetString(req, "instanceId", 64, info.instanceId)
		|| !GetString(req,"role",8,roleStr) || !ParseDediRole(roleStr,info.role)
		|| !GetString(req, "ip", 64, info.ip)
		|| !GetString(req, "build", 64, info.build)
		|| !GetUInt(req, "port", 65535, port) || port == 0)
	{
		spdlog::warn("[Dedi] session {} register bad fields, disconnect", session->Id());
		DisconnectSession(playerSession);
		return;
	}

	// worldId는 선택 필드. 없으면 0 = 공용. (DESIGN 4-3)
	if (req.contains("worldId"))
	{
		uint64_t worldId = 0;
		const bool valid = GetUInt(req, "worldId", UINT16_MAX, worldId)
			&& (worldId == 0 || FindWorld(static_cast<int64_t>(worldId)) != nullptr)
			&& (info.role == DediRole::Town || worldId == 0); // raid는 공용만

		if (!valid)
		{
			spdlog::warn("[Dedi] session {} register bad worldId (role={}), disconnect", session->Id(), roleStr);
			DisconnectSession(playerSession);
			return;
		}

		info.worldId = static_cast<uint16_t>(worldId);
	}

	
	info.port = static_cast<uint16_t>(port);
	info.lastStatusAt = std::chrono::steady_clock::now(); // 등록 순간을 첫 하트비트로 친다.

	std::optional<LostRaidDedi> previous; // 같은 레이드 데디(instanceId)의 예전 연결.
	if (info.role == DediRole::Raid)
	{
		// launchId는 선택 필드. 있으면 그 값만 믿는다. 포트로 추측하면 늦게 온 옛 프로세스의 등록이 같은 포트의 새 프로세스로 둔갑한다.
		if (req.contains("launchId") && !GetUInt(req, "launchId", UINT64_MAX, info.launchId))
		{
			spdlog::warn("[Dedi] session {} register bad launchId, disconnect", session->Id());
			DisconnectSession(playerSession);
			return;
		}
		if (info.launchId == 0)
		{
			info.launchId = launcher_.FindLaunchId(info.port); // 수동 실행이면 0, 옛 데디 빌드면 이 포트의 프로세스.
		}
		if (info.launchId != 0 && !launcher_.MatchesPort(info.launchId, info.port))
		{
			// 이미 끝났거나 종료시키는 중인 프로세스가 보낸 등록. 받으면 곧 사라질 데디가 방에 할당된다.
			spdlog::warn("[Dedi] session {} register rejected: launchId={} is not running on port {}, disconnect", session->Id(), info.launchId, info.port);
			DisconnectSession(playerSession);
			return;
		}

		if (auto lostIt = lostRaidDedis_.find(info.instanceId); lostIt != lostRaidDedis_.end() && lostIt->second.launchId == info.launchId)
		{
			previous = lostIt->second;
			lostRaidDedis_.erase(lostIt);
		}

		// 데디는 재접속했는데 서버는 옛 연결의 끊김을 아직 모르는 경우 (half-open).
		dedis_.ForEach([&](DediInfo& old)
			{
				if (old.role == DediRole::Raid && old.instanceId == info.instanceId && old.launchId == info.launchId)
				{
					previous = LostRaidDedi{ old.sessionId, old.roomId, old.launchId, old.state, info.lastStatusAt };
				}
			});
		if (previous && dedis_.Find(previous->sessionId))
		{
			dedis_.Remove(previous->sessionId); // 옛 연결의 OnDisconnected가 방과 프로세스를 정리하지 않게 먼저 지운다.
			if (PlayerSession* oldSession = sessions_.Find(previous->sessionId))
			{
				spdlog::warn("[Dedi] session {} replaces half-open session {}", session->Id(), previous->sessionId);
				DisconnectSession(*oldSession);
			}
		}
	}

	// 3. 상태 바꾸고 등록, Ack.
	playerSession.state = LoginState::Dedi;
	DediInfo& added = dedis_.Add(std::move(info));

	spdlog::info("[Dedi] session {} registered serverId={} role={} world={} port={} build={}",
		session->Id(), added.serverId, ToString(added.role), added.worldId, added.port, added.build);
	SendJson(*session, PacketId::S2D_RegisterAck, { {"serverId",added.serverId} });

	// 4. 연결이 끊겼던 같은 데디(instanceId)면 방·멤버 링크를 옮긴다. 예전 할당을 이어 가므로 새 방에 할당하지 않는다.
	if (previous)
	{
		RebindRaidDedi(added, *previous);
		return;
	}

	// 5. 이 프로세스의 부팅을 기다리던 방이 있으면 즉시 할당.
	if (added.launchId != 0)
	{
		Room* waitingRoom = nullptr;
		rooms_.ForEach([&](Room& room)
			{
				if (!waitingRoom && room.state == RoomState::Starting && room.dediSessionId == 0 && room.launchId == added.launchId)
				{
					waitingRoom = &room;
				}
			});

		if (waitingRoom)
		{
			AllocateRaidToDedi(*waitingRoom, added, *session);
		}
	}
}

void GameServer::HandleDediStatus(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	DediInfo* dedi = dedis_.Find(session->Id());
	if (!dedi)
	{
		// 상태는 Dedi인데 기록이 없다 == 코드 버그. 그래도 서버는 죽지 않게 끊는다.
		spdlog::error("[Dedi] session {} is Dedi but not in DediManager, disconnect", session->Id());
		DisconnectSession(playerSession);
		return;
	}

	uint64_t state = 0;
	uint64_t players = 0;

	// 서버만 쓰는 상태
	if (!GetUInt(req, "state", static_cast<uint64_t>(DediState::InGame), state) || state == static_cast<uint64_t>(DediState::Reserved) || !GetUInt(req,"players",64,players))
	{
		spdlog::warn("[Dedi] serverId={} bad status, disconnect",dedi->serverId);
		DisconnectSession(playerSession);
		return;
	}

	// 전투 여부 (EK ADR 0004). 필드가 없는 옛 데디는 전투 중으로 본다.
	uint64_t phase = 1;
	if (!GetUInt(req, "phase", 1, phase))
	{
		phase = 1;
	}

	// 할당 상태의 주인은 서버. 방에 묶인 데디의 보고 state는 덮어 쓰지 않는다.
	// 데디 보고는 최대 2초 늦는다. Reserved 중 늦은 Idle을 받아들이면 같은 데디가 두 방에 할당 된다.
	// 묶인 데디는 InGame 신호(전원 도착)와, InGame 이후의 Idle(1차 임시 레이드 종료)만 받는다.
	if (dedi->roomId == 0)
	{
		const DediState prevState = dedi->state;
		const DediState newState = static_cast<DediState>(state);
		if (newState != prevState)
		{
			spdlog::info("[Dedi] serverId={} state {} -> {}", dedi->serverId, static_cast<int>(prevState), state);
		}

		dedi->state = newState;

		// 클리어 뒤(방 링크가 이미 풀림) 레이드가 끝났으면 이 데디로 돌아갈 끊긴 멤버를 지운다.
		if (prevState == DediState::InGame && newState == DediState::Idle)
		{
			RemoveDisconnectedMembers(dedi->sessionId);
		}

		// InGame 중 마지막 멤버까지 나가 방이 사라진(roomId == 0) 뒤 레이드가 끝나 Idle로 돌아온 경우에도
		// 실행기가 띄운 데디는 1회용이므로 종료하고 포트를 반납한다.
		if (prevState == DediState::InGame && newState == DediState::Idle && launcher_.IsManaged(dedi->launchId))
		{
			launcher_.Stop(dedi->launchId);
			DisconnectSession(playerSession);
		}
	}
	else if (static_cast<DediState>(state) == DediState::InGame && dedi->state == DediState::WaitingForPlayers)
	{
		Room* room = rooms_.Find(dedi->roomId);
		if (room && room->dediSessionId == dedi->sessionId && room->state == RoomState::Starting && room->acked)
		{
			room->state = RoomState::InGame;
			dedi->state = DediState::InGame;
			spdlog::info("[Raid] room {} matchId={} in game", room->roomId, room->matchId);
			BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*room)} }); // 전원
		}
	}
	else if (static_cast<DediState>(state) == DediState::Idle && dedi->state == DediState::InGame)
	{
		// 1차 임시 레이드 종료: InGame이던 데디가 Idle을 보고 → 방 Waiting 복귀 (3차에 D2S_Result·RaidEnded로 교체).
		// 서버가 InGame으로 바꾼 건 데디의 InGame 보고를 받은 뒤라, 이 Idle은 늦게 온 옛 보고가 아니다.
		Room* room = rooms_.Find(dedi->roomId);
		if (room && room->dediSessionId == dedi->sessionId && room->state == RoomState::InGame)
		{
			spdlog::info("[Raid] room {} matchId={} raid over (dedi idle)", room->roomId, room->matchId);
			ResetStart(*room);
			BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*room)} });
		}
		dedi->state = DediState::Idle;
		dedi->roomId = 0; // 방을 못 찾았어도 데디는 풀어 준다.
		RemoveDisconnectedMembers(dedi->sessionId);

		// 실행기가 띄운 데디는 1회용: 다음 판이 깨끗한 맵에서 시작하도록 종료하고 포트 반납.
		if (launcher_.IsManaged(dedi->launchId))
		{
			launcher_.Stop(dedi->launchId);
			DisconnectSession(playerSession);
		}
	}

	// 방에 묶인 데디가 InGame 방의 전투 여부를 갱신한다. (위 Idle 분기에서 풀린 데디는 roomId==0이라 건너 뛴다.)
	if (dedi->roomId != 0)
	{
		Room* room = rooms_.Find(dedi->roomId);
		if (room && room->dediSessionId == dedi->sessionId && room->state == RoomState::InGame)
		{
			const bool inCombat = (phase == 1);
			if (room->inCombat != inCombat)
			{
				spdlog::info("[Raid] room {} inCombat {} -> {}", room->roomId, room->inCombat, inCombat);
				room->inCombat = inCombat;
			}
		}
	}

	dedi->players = static_cast<uint32_t>(players);
	dedi->lastStatusAt = std::chrono::steady_clock::now();
}

void GameServer::HandleDediAllocateAck(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	DediInfo* dedi = dedis_.Find(session->Id());
	if (!dedi)
	{
		spdlog::error("[Dedi] session {} is Dedi but not in DediManager, disconnect", session->Id());
		DisconnectSession(playerSession);
		return;
	}

	uint64_t matchId = 0;
	bool ok = false;
	if (!GetUInt(req, "matchId", UINT64_MAX, matchId) || matchId == 0 || !GetBool(req, "ok", ok))
	{
		spdlog::warn("[Dedi] serverId={} bad allocate ack, disconnect", dedi->serverId);
		DisconnectSession(playerSession);
		return;
	}

	// 늦은·중복 Ack (이미 취소됐거나 이미 Ack함) → 무시. 끊지 않는다.
	Room* room = (dedi->roomId != 0) ? rooms_.Find(dedi->roomId) : nullptr;
	if (!room || room->dediSessionId != dedi->sessionId || room->matchId != matchId || room->state != RoomState::Starting || room->acked)
	{
		spdlog::info("[Dedi] serverId={} stale allocate ack matchId={}, ignore", dedi->serverId, matchId);
		return;
	}

	if (!ok)
	{
		// 스스로 거절한 데디에게는 Cancel을 보낼 필요가 없다. 데디는 CancelStart에서 Idle로.
		spdlog::warn("[Raid] room {} matchId={} dedi refused allocate", room->roomId, matchId);
		CancelStart(*room, CancelReason::ServerFailed, false);
		return;
	}

	room->acked = true;
	dedi->state = DediState::WaitingForPlayers;

	// 멤버마다 자기 티켓만, 티켓 값은 로그 금지.
	const std::string address = dedi->ip + ":" + std::to_string(dedi->port);
	for (RoomMember& member : room->members)
	{
		if (member.disconnected)
		{
			// 오프라인 자리: 이번 레이드를 기록해 둔다. 레이드 도중 돌아오면 TryRejoinRaid가 여기로 재입장시킨다.
			member.raidDediSessionId = dedi->sessionId;
			member.raidMatchId = matchId;
			continue;
		}

		PlayerSession* memberSession = sessions_.Find(member.sessionId);
		auto ticket = room->tickets.find(member.characterId);
		if (!memberSession || memberSession->disconnecting || ticket == room->tickets.end())
		{
			continue; // 끊긴(끊기는) 멤버는 OnDisconnected → LeaveRoom에서 시작 취소(MemberLeft)로 처리된다.
		}
		
		ClearTown(*memberSession);
		memberSession->location = PlayerLocation::InRaid;
		memberSession->raidDediSessionId = dedi->sessionId;
		memberSession->raidMatchId = matchId;

		SendJson(*memberSession->session, PacketId::S2C_TravelToRaid,
			{ {"address", address}, {"ticket", ticket->second}, {"matchId", matchId} });
	}
	room->tickets.clear();

	spdlog::info("[Raid] room {} matchId={} acked, travel sent", room->roomId, matchId);
}

void GameServer::HandleDediResult(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	DediInfo* dedi = dedis_.Find(session->Id());
	if (!dedi || dedi->role != DediRole::Raid)
	{
		spdlog::warn("[Raid] session {} sent D2S_Result but is not a raid dedi, disconnect", session->Id());
		DisconnectSession(playerSession);
		return;
	}

	uint64_t matchId = 0;
	uint64_t result = 0;		// 0=Cleared, 1=Failed, 2=Aborted(중단).

	if (!GetUInt(req, "matchId", UINT64_MAX, matchId) || matchId == 0 || !GetUInt(req, "result", 10, result))
	{
		spdlog::warn("[Raid] serverId={} bad D2S_Result, disconnect", dedi->serverId);
		DisconnectSession(playerSession);
		return;
	}

	constexpr uint64_t kResultCleared = 0;
	constexpr uint64_t kResultAborted = 2;
	Room* room = (dedi->roomId != 0) ? rooms_.Find(dedi->roomId) : nullptr;
	const bool linked = room && room->dediSessionId == dedi->sessionId && room->matchId == matchId;

	// 전원 도착 전에 데디가 먼저 중단했다. 스스로 끝낸 데디에게는 Cancel을 보낼 필요가 없다.
	if (linked && room->state == RoomState::Starting && result == kResultAborted)
	{
		spdlog::warn("[Raid] room {} matchId={} aborted by dedi while starting", room->roomId, matchId);
		CancelStart(*room, CancelReason::PlayersMissing, false);
		return;
	}

	// 늦은,중복 결과는 무시한다.
	if (!linked || room->state != RoomState::InGame)
	{
		spdlog::info("[Raid] serverId={} stale D2S_Result matchId={}, ignore", dedi->serverId, matchId);
		return;
	}

	// 방 상태만 Waiting으로 돌려 파티를 유지한다. 데디 state는 InGame 유지 (전원 퇴장 시 Idle 보고로 자동 종료).
	spdlog::info("[Raid] room {} matchId={} result={} -> room waiting (party kept)", room->roomId, matchId, result);
	if (result == kResultCleared)
	{
		RecordRaidClear(*room); // ResetStart가 matchId와 starters를 지우기 전에.
	}
	ResetStart(*room);
	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room",RoomToJson(*room)} });

	// 중단(Aborted=2)이면 파티원 전원을 다 함께 마을로 복귀시킨다.
	// 클리어(Cleared=0)이면 L_Raid에서 대기 후 각자 나가기 버튼(C2S_LeaveRaid)으로 복귀.
	if (result == kResultAborted)
	{
		for (const RoomMember& member : room->members)
		{
			if (PlayerSession* memberSession = sessions_.Find(member.sessionId); memberSession && !memberSession->disconnecting && memberSession->location == PlayerLocation::InRaid)
			{
				ClearTown(*memberSession);
				SendToTown(*memberSession, PlayerLocation::InRaid);
			}
		}
	}
		
}

void GameServer::HandleEnterTown(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	// 캐릭터를 골랐고, 아직 어느 데디로도 가는 중이 아닐 때만.
	// 방에 있어도 Waiting이면 허용한다 (시작 취소 등으로 방에 남은 채 위치만 None이 된 사람). 시작 중, 레이드 중인 방이면 거절.
	const Room* room = (playerSession && playerSession->roomId != 0) ? rooms_.Find(playerSession->roomId) : nullptr;
	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->location != PlayerLocation::None
		|| (playerSession->roomId != 0 && (!room || room->state != RoomState::Waiting)))
	{
		SendJson(*session, PacketId::S2C_TownEnterFailed, { {"reason",TownEnterFailReason::InvalidRequest} });
		return;
	}

	// 게임을 다시 켠 경우: 끊긴 레이드가 아직 진행 중이면 마을 대신 레이드로 보낸다.
	if (playerSession->roomId == 0 && TryRejoinRaid(*playerSession))
	{
		return;
	}
	SendToTown(*playerSession);
}

void GameServer::HandleTownEnterFailed(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());

	// 태그: 둘 다 있어야 한다. 일부만 있거나 잘못되면 적용하지 않는다.
	const bool hasTag = req.is_object() && (req.contains("switchRequestId") || req.contains("characterId"));
	uint64_t tagCharacterId = 0;
	const int32_t tagRequestId = hasTag ? GetSwitchRequestId(req, "switchRequestId") : 0;
	const bool validTag = hasTag && tagRequestId != 0 && GetUInt(req, "characterId", UINT64_MAX, tagCharacterId);

	// 캐릭터 전환 중: 현재 거래의 현재 목적지에 대한 보고만 받는다. 태그 없거나 다른 거래의 실패는 지금 요청을 취소하면 안 된다.
	if (playerSession && playerSession->characterSwitch.requestId != 0)
	{
		if (!validTag || tagRequestId != playerSession->characterSwitch.requestId || tagCharacterId != playerSession->character.characterId)
		{
			spdlog::info("[Switch] session {} request {} ignore untagged or mismatched travel failure", session->Id(), playerSession->characterSwitch.requestId);
			return;
		}

		if (playerSession->location == PlayerLocation::RaidRejoinPending && playerSession->rejoinAcked)
		{
			FailRaidRejoin(*playerSession, false); // 끝에서 전환 실패 처리를 부른다.
		}
		else if (playerSession->location == PlayerLocation::TownPending && playerSession->townAcked)
		{
			ClearTown(*playerSession);
			HandleSwitchTravelFailed(*playerSession, std::nullopt);
		}
		return;
	}

	// 태그가 붙은 보고인데 진행 중인 전환이 없다: 이미 끝난 거래의 늦은 보고라, 나중 요청을 취소하지 않게 무시한다.
	if (hasTag)
	{
		return;
	}

	// 레이드 재입장 이동 실패: 클라는 마을 입장 요청의 실패로 처리하고 캐릭터 선택으로 돌아갔다. 자리를 비운다.
	if (playerSession && playerSession->location == PlayerLocation::RaidRejoinPending && playerSession->rejoinAcked)
	{
		spdlog::info("[Raid] session {} character {} reported rejoin travel failure", session->Id(), playerSession->character.characterId);
		FailRaidRejoin(*playerSession, false);
		return;
	}

	// Travel을 보낸 뒤(acked)에만 의미가 있다. 늦은 중복 보고는 무시.
	if (!playerSession || playerSession->location != PlayerLocation::TownPending || !playerSession->townAcked)
	{
		return;
	}

	spdlog::info("[Town] session {} character {} reported travel failure", session->Id(), playerSession->character.characterId);
	const PlayerLocation fallback = playerSession->townFallbackLocation;
	ClearTown(*playerSession); // 클라가 보낸 보고라 응답하지 않는다.
	playerSession->location = fallback; // 레이드 복귀 실패였으면 InRaid로 롤백해 재시도 가능하게 한다.
}

void GameServer::HandleLeaveRaid(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());

	// 레이드 중(InRaid)인 플레이어만 마을 복귀를 요청할 수 있다.
	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->location != PlayerLocation::InRaid)
	{
		if (playerSession)
		{
			spdlog::warn("[Raid] session {} leave raid rejected: state={} char={} roomId={} location={}",
				session->Id(), static_cast<int>(playerSession->state), playerSession->character.characterId,
				playerSession->roomId, static_cast<int>(playerSession->location));
		}
		SendJson(*session, PacketId::S2C_TownEnterFailed, { {"reason",TownEnterFailReason::InvalidRequest} });
		return;
	}

	// 전투 중 (InGame + inCombat)에는 각자 나갈 수 없다. 정비소(inCombat=false)거나 결과 보고로 Waiting이 된 뒤에만 가능.
	// 시작 중(Starting)에도 거절한다. 한 명만 빠지면 도착 게이트가 타임아웃까지 기다린다.
	if (Room* room = rooms_.Find(playerSession->roomId);
		room && (room->state == RoomState::Starting || (room->state == RoomState::InGame && room->inCombat)))
	{
		spdlog::warn("[Raid] session {} leave raid rejected: room {} starting or in combat", session->Id(), room->roomId);
		SendJson(*session, PacketId::S2C_TownEnterFailed, { {"reason",TownEnterFailReason::InvalidRequest} });
		return;
	}

	// 파티는 유지한 채 각자 자기 worldId의 마을 데디로 복귀, 실패 시 InRaid 롤백.
	// 빈 레이드 확인(EndRaidIfEmpty)은 마을 도착 때 한다. 지금 끝내면 이동에 실패했을 때 돌아갈 레이드가 없다.
	ClearTown(*playerSession);
	SendToTown(*playerSession, PlayerLocation::InRaid);
}

void GameServer::HandleDediExpectAck(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	// 레이드 데디의 Ack는 재입장 응답이다. FindTownDedi는 마을 데디가 아니면 끊으므로 그보다 먼저 분기한다.
	if (DediInfo* raidDedi = dedis_.Find(session->Id()); raidDedi && raidDedi->role == DediRole::Raid)
	{
		HandleRaidRejoinAck(*raidDedi, req);
		return;
	}

	DediInfo* dedi = FindTownDedi(session, playerSession);
	if (!dedi)
	{
		return;
	}

	uint64_t characterId = 0;
	bool ok = false;
	if (!GetUInt(req, "characterId", UINT64_MAX, characterId) || characterId == 0 || !GetBool(req, "ok", ok))
	{
		spdlog::warn("[Town] serverId={} bad expect ack, disconnect", dedi->serverId);
		DisconnectSession(playerSession);
		return;
	}

	// 늦은, 중복 Ack(이미 실패 처리 했거나 이미 Ack함) -> 무시, 끊지 않는다.
	PlayerSession* player = FindTownPlayer(session->Id(), characterId);
	// ok=false도 현재 티켓과 맞아야 받는다. 전환은 티켓 필수, 일반 흐름은 보냈을 때만 비교.
	if (!player || player->location != PlayerLocation::TownPending || player->townAcked
		|| !AckTicketMatches(req, player->townTicket, player->characterSwitch.requestId != 0))
	{
		spdlog::info("[Town] serverId={} stale expect ack character {}, ignore", dedi->serverId, characterId);
		return;
	}

	if (!ok)
	{
		FailTownEnter(*player, TownEnterFailReason::ServerFailed);
		return;
	}

	player->townAcked = true;
	player->townSentAt = std::chrono::steady_clock::now(); // 여기부터 도착 타임아웃을 잰다.

	const std::string address = dedi->ip + ":" + std::to_string(dedi->port);
	nlohmann::json travel = { {"address",address},{"ticket",player->townTicket} };
	if (player->characterSwitch.requestId != 0)
	{
		travel["switchRequestId"] = player->characterSwitch.requestId;
		travel["characterId"] = characterId;
		player->characterSwitch.travelIssued = true;
	}
	SendJson(*player->session, PacketId::S2C_TravelToTown, travel);
	player->townTicket.clear();

	spdlog::info("[Town] session {} character {} acked, travel sent", player->session->Id(), characterId);
}

void GameServer::HandleDediPlayerJoined(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	// 레이드 데디는 재입장 도착만 보낸다. FindTownDedi는 마을 데디가 아니면 끊으므로 먼저 나눈다.
	if (DediInfo* raidDedi = dedis_.Find(session->Id()); raidDedi && raidDedi->role == DediRole::Raid)
	{
		HandleRaidPlayerJoined(*raidDedi, req);
		return;
	}

	DediInfo* dedi = FindTownDedi(session, playerSession);
	
	if (!dedi)
	{
		return;
	}

	uint64_t characterId = 0;
	if (!GetUInt(req, "characterId", UINT64_MAX, characterId) || characterId == 0)
	{
		spdlog::warn("[Town] serverId={} bad player joined, disconnect", dedi->serverId);
		DisconnectSession(playerSession);
		return;
	}

	PlayerSession* player = FindTownPlayer(session->Id(), characterId);
	if (!player)
	{
		// 늦게 도착했거나(타임아웃, 이동 실패 보고 뒤) 보낸 적 없는 입장. 서버가 모르는 채 마을에 남지 않게 내보낸다.
		spdlog::warn("[Town] serverId={} unexpected player joined character {}, kick", dedi->serverId, characterId);
		SendJson(*session, PacketId::S2D_Kick, { {"characterId", characterId}, {"reason", KickReason::Disconnected} });
		return;
	}
	if (player->location != PlayerLocation::TownPending || !player->townAcked)
	{
		// 중복 보고이거나 새 티켓의 Ack 전. 이 데디로 오기로 된 사람이라 킥하지 않는다 (킥하면 새 티켓도 지워진다).
		spdlog::warn("[Town] serverId={} player joined character {} out of order, ignore", dedi->serverId, characterId);
		return;
	}

	const uint64_t raidDediSessionId = player->raidDediSessionId;
	const uint64_t raidMatchId = player->raidMatchId;
	player->location = PlayerLocation::InTown;
	player->townFallbackLocation = PlayerLocation::None;
	player->raidDediSessionId = 0; // 레이드를 떠났다.
	player->raidMatchId = 0;
	spdlog::info("[Town] session {} character {} in town serverId {}", player->session->Id(), characterId, dedi->serverId);

	// 레이드에서 돌아왔고 레이드 안에 접속한 사람이 더 없으면 바로 끝낸다 (오프라인 자리가 있어도. 그 사람은 다시 들어오면 마을, 파티 유지).
	EndRaidIfEmpty(raidDediSessionId, raidMatchId);

	if (player->characterSwitch.requestId != 0)
	{
		CompleteCharacterSwitch(*player, session->Id());
	}
}

void GameServer::HandleDediPlayerLeft(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	DediInfo* dedi = FindTownDedi(session, playerSession);
	if (!dedi)
	{
		return;
	}

	uint64_t characterId = 0;
	if (!GetUInt(req, "characterId", UINT64_MAX, characterId) || characterId == 0)
	{
		spdlog::warn("[Town] serverId={} bad player left, disconnect", dedi->serverId);
		DisconnectSession(playerSession);
		return;
	}

	// 위치 저장은 세션 검사보다 먼저 한다  (4-4)
	// 클라가 게임을 끄면 MatchServer TCP가 먼저 끊겨, PlayerLeft가 올 때 세션이 없을 수 있다.
	SaveTownPositionFrom(*dedi, characterId, req);

	// 캐릭터 전환 중 이전 캐릭터가 마을을 떠났다. 세션은 이미 다른 목적지를 가리키므로 위치는 건드리지 않고, 도착 실패 시 제자리 복구가 불가능함만 기록한다.
	if (PlayerSession* switching = FindSwitchPrevious(session->Id(), characterId))
	{
		switching->characterSwitch.previousConnected = false;
		spdlog::info("[Switch] session {} request {} previous character {} left town", switching->session->Id(), switching->characterSwitch.requestId, characterId);
		return;
	}

	PlayerSession* player = FindTownPlayer(session->Id(), characterId);
	if (!player || player->location != PlayerLocation::InTown)
	{
		spdlog::info("[Town] serverId={} player left character {} not in town, ignore", dedi->serverId, characterId);
		return;
	}

	StopMatching(*player, MatchingReason::Unavailable);
	ClearTown(*player);
	spdlog::info("[Town] session {} character {} left town", player->session->Id(), characterId);
}

void GameServer::HandleDediPlayerPos(const std::shared_ptr<ISession>& session, PlayerSession& playerSession, const nlohmann::json& req)
{
	DediInfo* dedi = FindTownDedi(session, playerSession);
	if (!dedi)
	{
		return;
	}

	uint64_t characterId = 0;
	if (!GetUInt(req, "characterId", UINT64_MAX, characterId) || characterId == 0)
	{
		spdlog::warn("[Town] serverId={} bad player pos, ignore", dedi->serverId);
		return;
	}
	SaveTownPositionFrom(*dedi, characterId, req); // ClearTown은 부르지 않는다.
}

void GameServer::SaveTownPositionFrom(const DediInfo& dedi, uint64_t characterId, const nlohmann::json& req)
{
	bool posInvalid = false;
	const std::optional<TownPosition> pos = GetTownPosition(req, posInvalid);
	if (posInvalid)
	{
		// 위치만 버린다 (위치는 부가 정보라 데디를 끊을 이유가 아니다).
		spdlog::warn("[Town] serverId={} character {} bad pos, position dropped", dedi.serverId, characterId);
	}
	if (!pos)
	{
		return;
	}

	store_.SaveTownPosition(characterId, *pos);

	// 세션 캐시도 갱신: 다시 마을에 들어갈 때 DB를 다시 읽지 않아도 최신 위치를 쓴다.
	// 킥된 경우 마을 상태는 이미 비워졌다. 그래서 FindTownPlayer가 아니라 characterId로 캐시를 찾는다.
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (playerSession.character.characterId == characterId)
			{
				playerSession.character.townPos = *pos;
			}
			if (playerSession.characterSwitch.requestId != 0 && playerSession.characterSwitch.previous.characterId == characterId)
			{
				playerSession.characterSwitch.previous.townPos = *pos; // 복구할 때 쓸 최신 위치.
			}
		});
}

void GameServer::RemoveJoinRequests(uint64_t sessionId)
{
	rooms_.ForEach([&](Room& room)
		{
			const size_t removed = std::erase_if(room.joinRequests,
				[sessionId](const RoomMember& request) { return request.sessionId == sessionId; });
			if (removed > 0)
			{
				BroadcastRoom(room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(room)} });
			}
		});
}

void GameServer::RejectAllJoinRequests(Room& room, RoomResult reason)
{
	if (room.joinRequests.empty())
	{
		return;
	}

	for (const RoomMember& request : room.joinRequests)
	{
		if (PlayerSession* applicant = sessions_.Find(request.sessionId); applicant && !applicant->disconnecting)
		{
			SendJson(*applicant->session, PacketId::S2C_JoinRoomResult, { {"result", reason}, {"roomId", room.roomId} });
		}
	}
	room.joinRequests.clear();
	BroadcastRoom(room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(room)} });
}

void GameServer::SetRoomId(PlayerSession& playerSession, uint64_t roomId)
{
	playerSession.roomId = roomId;
	if (roomId != 0)
	{
		RemoveJoinRequests(playerSession.session->Id()); // 방에 들어갔으니 다른 방에 한 신청은 지운다.
	}

	// 마을에 있거나 가는 중이면 데디에도 알린다 (파티 구분용). TownPending도 같은 연결이라 ExpectPlayer 뒤에 도착한다.
	// 그 밖에는 다음 입장 때 ExpectPlayer·Allocate에 실린다.
	if (playerSession.location != PlayerLocation::TownPending && playerSession.location != PlayerLocation::InTown)
	{
		return;
	}
	PlayerSession* townSession = sessions_.Find(playerSession.townDediSessionId);
	if (townSession && !townSession->disconnecting)
	{
		SendJson(*townSession->session, PacketId::S2D_RoomChanged,
			{ {"characterId", playerSession.character.characterId}, {"roomId", roomId} });
	}
}

void GameServer::LeaveRoom(PlayerSession& playerSession)
{
	const uint64_t roomId = playerSession.roomId;
	if (roomId == 0)
	{
		return;
	}
	SetRoomId(playerSession, 0); // 방이 이미 없어도 세션은 방 밖 상태로.

	Room* room = rooms_.Find(roomId);
	if (!room)
	{
		return;
	}

	const uint64_t sessionId = playerSession.session->Id();

	// 시작 중 이탈 (E5): 빼기 전에 취소 먼저 (데디 링크가 남지 않게). 방장이어도 취소 후 아래에서 위임한다.
	if (room->state == RoomState::Starting)
	{
		spdlog::info("[Raid] room {} matchId={} member session {} left while starting", roomId, room->matchId, sessionId);
		CancelStart(*room, CancelReason::MemberLeft, true);
	}

	CancelReadyCheck(*room, CancelReason::MemberLeft, { playerSession.character.characterId }); // 준비 확인 중 이탈도 빼기 전에.

	std::erase_if(room->members, [sessionId](const RoomMember& member)
		{
			return member.sessionId == sessionId;
		});


	// 마지막 접속자가 나가면 방 파괴 (남은 오프라인 자리도 함께. InGame 중이면 데디 링크만 끊고, 데디는 전원 퇴장 시 스스로 종료).
	if (FirstConnectedSessionId(*room) == 0)
	{
		if (room->state == RoomState::InGame)
		{
			ResetStart(*room);
		}
		spdlog::info("[Logic] room {} closed (last member session {} left)", roomId, sessionId);
		RejectAllJoinRequests(*room, RoomResult::RoomNotFound);
		rooms_.Remove(roomId); // 여기서부터 room은 무효.
		return;
	}


	// 방장이 나갔고 남은 멤버가 있으면 다음 멤버에게 방장 위임
	if (room->hostSessionId == sessionId)
	{
		room->hostSessionId = FirstConnectedSessionId(*room); // 오프라인 자리는 방장이 될 수 없다.
		spdlog::info("[Logic] room {} host delegated to session {} ({} left)", roomId, room->hostSessionId, room->members.size());
	}
	else
	{
		spdlog::info("[Logic] session {} left room {} ({} left)", sessionId, roomId, room->members.size());
	}

	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room",RoomToJson(*room)} });
}

void GameServer::BroadcastRoom(const Room& room, PacketId packetId, const nlohmann::json& json, uint64_t exceptSessionId)
{
	for (const RoomMember& member : room.members)
	{
		if (member.sessionId == exceptSessionId)
		{
			continue;
		}

		if (PlayerSession* otherSession = sessions_.Find(member.sessionId))
		{
			SendJson(*otherSession->session, packetId, json);
		}
	}
}

bool GameServer::KeepRaidMemberOnDisconnect(PlayerSession& playerSession, KickReason reason)
{
	// 재입장 중(RaidRejoinPending)에 또 끊겨도 자리는 남긴다. 다시 켜면 또 재입장할 수 있다.
	const bool bInRaid = playerSession.location == PlayerLocation::InRaid || playerSession.location == PlayerLocation::RaidRejoinPending;
	if (!bInRaid || playerSession.raidDediSessionId == 0)
	{
		return false;
	}

	// 돌아갈 레이드 데디가 아직 레이드 중일 때만 자리를 남긴다 (MatchServer 연결만 잃고 재접속을 기다리는 데디 포함).
	if (!IsRaidDediInGame(playerSession.raidDediSessionId))
	{
		return false;
	}

	const uint64_t sessionId = playerSession.session->Id();
	const uint64_t raidDediSessionId = playerSession.raidDediSessionId;
	const uint64_t raidMatchId = playerSession.raidMatchId;
	const bool kept = MakeMemberOffline(playerSession, raidDediSessionId, raidMatchId); // 방을 먼저 나갔으면 false.

	// 중복 로그인이면 이 세션의 OnDisconnected가 한 번 더 온다. 그때 재입장한 새 접속을 또 킥하지 않게 레이드 밖으로 둔다.
	playerSession.location = PlayerLocation::None;
	playerSession.raidDediSessionId = 0;
	playerSession.raidMatchId = 0;

	// 게임(레이드 데디) 연결도 끊는다. MatchServer 없이 레이드를 계속하면 끝난 뒤 마을로 돌아갈 수 없다. 다시 켜면 재입장한다.
	// 크래시로 이미 끊긴 경우엔 데디에 남은 옛 연결을 타임아웃 전에 정리한다.
	SendKick(raidDediSessionId, playerSession.character.characterId, reason);

	// 레이드 안에 접속한 사람이 더 없으면(전원 끊김 또는 나머지는 이미 마을) 바로 끝낸다.
	EndRaidIfEmpty(raidDediSessionId, raidMatchId, sessionId);
	return kept;
}

bool GameServer::MakeMemberOffline(PlayerSession& playerSession, uint64_t raidDediSessionId, uint64_t raidMatchId)
{
	Room* room = (playerSession.roomId != 0) ? rooms_.Find(playerSession.roomId) : nullptr;
	if (!room)
	{
		return false;
	}

	const uint64_t sessionId = playerSession.session->Id();
	auto it = std::find_if(room->members.begin(), room->members.end(),
		[sessionId](const RoomMember& member) { return member.sessionId == sessionId; });
	if (it == room->members.end())
	{
		return false;
	}

	CancelReadyCheck(*room, CancelReason::MemberLeft, { it->characterId }); // 답할 수 없게 되므로 자리를 비우기 전에.

	it->sessionId = 0;
	it->disconnected = true;
	it->raidDediSessionId = raidDediSessionId;
	it->raidMatchId = raidMatchId;
	playerSession.roomId = 0; // 세션은 방 밖. 자리는 방에 남는다.

	// 방장이었으면 접속해 있는 첫 멤버에게 넘긴다. 아무도 없으면 0 (돌아오는 사람이 받는다).
	if (room->hostSessionId == sessionId)
	{
		room->hostSessionId = FirstConnectedSessionId(*room);
	}

	spdlog::info("[Raid] room {} character {} offline in raid, slot kept", room->roomId, it->characterId);
	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*room)} });
	return true;
}

bool GameServer::IsRaidDediInGame(uint64_t dediSessionId)
{
	if (const DediInfo* dedi = dedis_.Find(dediSessionId))
	{
		return dedi->role == DediRole::Raid && dedi->state == DediState::InGame;
	}
	for (const auto& [instanceId, lost] : lostRaidDedis_)
	{
		if (lost.sessionId == dediSessionId)
		{
			return true;
		}
	}
	return false;
}

void GameServer::RemoveDisconnectedMembers(uint64_t dediSessionId)
{
	std::vector<uint64_t> emptyRooms;
	rooms_.ForEach([&](Room& room)
		{
			size_t released = 0;
			for (RoomMember& member : room.members)
			{
				if (member.disconnected && member.raidDediSessionId == dediSessionId)
				{
					member.raidDediSessionId = 0; // 돌아갈 레이드가 없어졌다. 자리는 다시 들어올 때까지 남긴다 (들어오면 마을, 파티 유지).
					member.raidMatchId = 0;
					++released;
				}
			}
			if (released == 0)
			{
				return;
			}

			spdlog::info("[Raid] room {} {} offline member(s) lost their raid (raid dedi session {} ended)", room.roomId, released, dediSessionId);
			if (FirstConnectedSessionId(room) == 0)
			{
				emptyRooms.push_back(room.roomId); // 오프라인 자리뿐인 방. ForEach 안에서는 지우지 않는다.
				return;
			}
			BroadcastRoom(room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(room)} });
		});

	for (uint64_t roomId : emptyRooms)
	{
		if (Room* room = rooms_.Find(roomId))
		{
			ResetStart(*room); // 데디 역링크 정리
			RejectAllJoinRequests(*room, RoomResult::RoomNotFound);
		}
		rooms_.Remove(roomId);
		spdlog::info("[Logic] room {} closed (only offline members left)", roomId);
	}
}

bool GameServer::HasOfflineSeat(uint64_t characterId)
{
	bool found = false;
	rooms_.ForEach([&](const Room& room)
		{
			found = found || std::any_of(room.members.begin(), room.members.end(),
				[characterId](const RoomMember& member) { return member.disconnected && member.characterId == characterId; });
		});
	return found;
}

bool GameServer::TryRejoinRaid(PlayerSession& playerSession)
{
	const uint64_t characterId = playerSession.character.characterId;

	// 이 캐릭터의 끊긴 자리를 찾는다. (ForEach 안에서는 찾기만 한다)
	Room* foundRoom = nullptr;
	RoomMember* foundMember = nullptr;
	rooms_.ForEach([&](Room& room)
		{
			for (RoomMember& member : room.members)
			{
				if (member.disconnected && member.characterId == characterId)
				{
					foundRoom = &room;
					foundMember = &member;
				}
			}
		});
	if (!foundRoom)
	{
		return false;
	}

	// 자리를 되찾는다 (방 소속 복구). 레이드가 없으면 이대로 마을로 간다.
	const uint64_t sessionId = playerSession.session->Id();
	const uint64_t raidDediSessionId = foundMember->raidDediSessionId;
	const uint64_t raidMatchId = foundMember->raidMatchId;
	foundMember->sessionId = sessionId;
	foundMember->disconnected = false;
	foundMember->raidDediSessionId = 0;
	foundMember->raidMatchId = 0;
	if (foundRoom->hostSessionId == 0)
	{
		foundRoom->hostSessionId = sessionId; // 접속한 사람이 없던 방이면 돌아온 사람이 방장.
	}
	playerSession.roomId = foundRoom->roomId;
	CancelReadyCheck(*foundRoom, CancelReason::MemberReturned, { characterId }); // 묻지 않은 사람이 레이드로 끌려가지 않게.
	RemoveJoinRequests(sessionId); // SetRoomId를 거치지 않으므로 여기서 직접.

	// 돌아갈 레이드 데디가 아직 레이드 중이어야 재입장한다. 아니면 파티에 포함된 채 마을로 (호출한 쪽이 SendToTown).
	DediInfo* dedi = (raidDediSessionId != 0) ? dedis_.Find(raidDediSessionId) : nullptr;
	PlayerSession* dediSession = dedi ? sessions_.Find(dedi->sessionId) : nullptr;
	if (!dedi || dedi->role != DediRole::Raid || dedi->state != DediState::InGame || !dediSession || dediSession->disconnecting)
	{
		spdlog::info("[Raid] session {} character {} back to room {} (no raid in progress), to town", sessionId, characterId, foundRoom->roomId);
		BroadcastRoom(*foundRoom, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*foundRoom)} });
		return false;
	}

	playerSession.raidDediSessionId = dedi->sessionId;
	playerSession.raidMatchId = raidMatchId;
	playerSession.location = PlayerLocation::RaidRejoinPending;
	playerSession.rejoinTicket = MakeTicket();
	playerSession.rejoinSentAt = std::chrono::steady_clock::now();
	playerSession.rejoinAcked = false;

	// 티켓 값은 로그 금지.
	const CharacterInfo& character = playerSession.character;
	SendJson(*dediSession->session, PacketId::S2D_ExpectPlayer, { {"ticket", playerSession.rejoinTicket}, {"characterId", character.characterId},
		{"accountId", playerSession.accountId}, {"classId", character.classId},
		{"name", character.name}, {"expireSec", kTicketExpireSec}, {"roomId", playerSession.roomId} });

	spdlog::info("[Raid] session {} character {} rejoin -> raid serverId={} matchId={} expect sent", sessionId, characterId, dedi->serverId, playerSession.raidMatchId);
	BroadcastRoom(*foundRoom, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*foundRoom)} });
	return true;
}

void GameServer::HandleRaidRejoinAck(DediInfo& dedi, const nlohmann::json& req)
{
	uint64_t characterId = 0;
	bool ok = false;
	if (!GetUInt(req, "characterId", UINT64_MAX, characterId) || characterId == 0 || !GetBool(req, "ok", ok))
	{
		spdlog::warn("[Raid] serverId={} bad rejoin ack, ignore", dedi.serverId);
		return; // 레이드 진행 중인 데디라 끊지 않는다. 타임아웃이 실패 처리한다.
	}

	// 이 데디로 재입장 중인 그 캐릭터 세션을 찾는다.
	PlayerSession* player = nullptr;
	sessions_.ForEach([&](PlayerSession& candidate)
		{
			// 재입장 중에 방을 나갔으면(roomId 0) 보내지 않는다. 타임아웃이 마을로 보낸다.
			if (candidate.location == PlayerLocation::RaidRejoinPending && !candidate.rejoinAcked && candidate.raidDediSessionId == dedi.sessionId
				&& candidate.character.characterId == characterId && candidate.roomId != 0 && !candidate.disconnecting)
			{
				player = &candidate;
			}
		});
	if (!player || !AckTicketMatches(req, player->rejoinTicket, player->characterSwitch.requestId != 0))
	{
		spdlog::info("[Raid] serverId={} stale rejoin ack character {}, ignore", dedi.serverId, characterId);
		return;
	}

	if (!ok)
	{
		FailRaidRejoin(*player);
		return;
	}

	// 도착(D2S_PlayerJoined)까지 RaidRejoinPending으로 둔다. 이동에 실패하면 OnTick이 티켓 만료 뒤 마을로 보낸다.
	player->rejoinAcked = true;
	player->rejoinSentAt = std::chrono::steady_clock::now();
	const std::string address = dedi.ip + ":" + std::to_string(dedi.port);
	nlohmann::json travel = { {"address", address}, {"ticket", player->rejoinTicket}, {"matchId", player->raidMatchId} };
	if (player->characterSwitch.requestId != 0)
	{
		travel["switchRequestId"] = player->characterSwitch.requestId;
		travel["characterId"] = characterId;
		player->characterSwitch.travelIssued = true;
	}
	SendJson(*player->session, PacketId::S2C_TravelToRaid, travel);
	player->rejoinTicket.clear();

	spdlog::info("[Raid] session {} character {} rejoin acked, travel sent", player->session->Id(), characterId);
}

void GameServer::HandleRaidPlayerJoined(DediInfo& dedi, const nlohmann::json& req)
{
	uint64_t characterId = 0;
	if (!GetUInt(req, "characterId", UINT64_MAX, characterId) || characterId == 0)
	{
		spdlog::warn("[Raid] serverId={} bad player joined, ignore", dedi.serverId);
		return; // 레이드 진행 중인 데디라 끊지 않는다.
	}

	PlayerSession* player = nullptr;
	sessions_.ForEach([&](PlayerSession& candidate)
		{
			if (candidate.location == PlayerLocation::RaidRejoinPending && candidate.rejoinAcked && candidate.raidDediSessionId == dedi.sessionId
				&& candidate.character.characterId == characterId && candidate.roomId != 0 && !candidate.disconnecting)
			{
				player = &candidate;
			}
		});
	if (!player)
	{
		// 첫 입장 보고나 중복 보고면 무시하고, 재입장 타임아웃 뒤에 늦게 도착해 서버가 레이드 밖으로 보는 사람이면 내보낸다.
		bool expected = false;
		sessions_.ForEach([&](const PlayerSession& candidate)
			{
				expected = expected || (!candidate.disconnecting && candidate.character.characterId == characterId
					&& candidate.raidDediSessionId == dedi.sessionId && IsInsideRaid(candidate));
			});
		PlayerSession* dediSession = sessions_.Find(dedi.sessionId);
		if (expected || !dediSession)
		{
			spdlog::info("[Raid] serverId={} player joined character {} (not rejoining), ignore", dedi.serverId, characterId);
			return;
		}
		spdlog::warn("[Raid] serverId={} unexpected player joined character {}, kick", dedi.serverId, characterId);
		SendJson(*dediSession->session, PacketId::S2D_Kick, { {"characterId", characterId}, {"reason", KickReason::Disconnected} });
		return;
	}

	player->location = PlayerLocation::InRaid;
	player->rejoinAcked = false;
	spdlog::info("[Raid] session {} character {} rejoined raid serverId={}", player->session->Id(), characterId, dedi.serverId);

	if (player->characterSwitch.requestId != 0)
	{
		CompleteCharacterSwitch(*player, dedi.sessionId);
	}
}

void GameServer::EndRaidIfEmpty(uint64_t raidDediSessionId, uint64_t raidMatchId, uint64_t exceptSessionId)
{
	if (raidDediSessionId == 0 || raidMatchId == 0)
	{
		return;
	}

	// 이 레이드 안에 접속한 사람이 남아 있으면 계속한다. 오프라인 자리는 세지 않는다 (다시 들어오면 마을, 파티 유지).
	bool bAnyoneInRaid = false;
	sessions_.ForEach([&](const PlayerSession& candidate)
		{
			if (candidate.session->Id() != exceptSessionId && !candidate.disconnecting && candidate.raidDediSessionId == raidDediSessionId
				&& IsInsideRaid(candidate))
			{
				bAnyoneInRaid = true;
			}
		});
	if (bAnyoneInRaid)
	{
		return;
	}

	DediInfo* dedi = dedis_.Find(raidDediSessionId);
	PlayerSession* dediSession = dedi ? sessions_.Find(dedi->sessionId) : nullptr;
	if (!dedi || dedi->role != DediRole::Raid || dedi->state != DediState::InGame || !dediSession || dediSession->disconnecting)
	{
		return; // 이미 끝났거나 MatchServer 연결을 잃은 데디 (데디의 빈 레이드 유예가 끝낸다).
	}

	// 데디는 매치를 끝내고 Idle을 보고한다 -> HandleDediStatus가 방을 Waiting으로, 오프라인 자리의 레이드 링크를 지운다 (실행기 데디는 종료).
	SendJson(*dediSession->session, PacketId::S2D_Cancel, { {"matchId", raidMatchId} });
	spdlog::info("[Raid] matchId={} nobody left in raid, cancel sent to serverId={}", raidMatchId, dedi->serverId);
}

void GameServer::RebindRaidDedi(DediInfo& dedi, const LostRaidDedi& lost)
{
	const uint64_t oldSessionId = lost.sessionId;
	const uint64_t newSessionId = dedi.sessionId;

	// 끊기기 전 상태를 이어받는다. 데디가 등록 직후 보내는 Status가 실제 상태(InGame 또는 그 사이 끝났으면 Idle)를 알려 준다.
	// launchId는 등록할 때 확인한 값을 그대로 쓴다.
	dedi.state = lost.state;
	if (Room* room = rooms_.Find(lost.roomId); room && room->dediSessionId == oldSessionId)
	{
		room->dediSessionId = newSessionId;
		dedi.roomId = room->roomId;
	}

	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (playerSession.raidDediSessionId == oldSessionId)
			{
				playerSession.raidDediSessionId = newSessionId;
			}
		});
	rooms_.ForEach([&](Room& room)
		{
			for (RoomMember& member : room.members)
			{
				if (member.raidDediSessionId == oldSessionId)
				{
					member.raidDediSessionId = newSessionId;
				}
			}
		});

	spdlog::info("[Dedi] serverId={} raid dedi reconnected, room {} relinked (old session {})", dedi.serverId, dedi.roomId, oldSessionId);
}

void GameServer::ReleaseLostRaidDedi(const LostRaidDedi& lost)
{
	spdlog::warn("[Dedi] raid dedi session {} did not reconnect, release room {}", lost.sessionId, lost.roomId);

	if (Room* room = rooms_.Find(lost.roomId); room && room->dediSessionId == lost.sessionId && room->state == RoomState::InGame)
	{
		// 1차 임시: 방을 Waiting으로 되돌린다 (ReleaseDediRoom과 같다).
		spdlog::warn("[Raid] room {} matchId={} dedi lost in game, back to waiting", room->roomId, room->matchId);
		ResetStart(*room);
		BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*room)} });
	}
	RemoveDisconnectedMembers(lost.sessionId);

	launcher_.Stop(lost.launchId);
}

void GameServer::FailRaidRejoin(PlayerSession& playerSession, bool sendToTown)
{
	const uint64_t sessionId = playerSession.session->Id();
	const uint64_t raidDediSessionId = playerSession.raidDediSessionId;
	const uint64_t raidMatchId = playerSession.raidMatchId;
	const bool switching = playerSession.characterSwitch.requestId != 0; // 캐릭터 전환이면 마을로 보내지 않고 자리를 되돌린 뒤 전환 실패로 처리한다.
	const bool bToTown = sendToTown && !playerSession.disconnecting && !switching;
	spdlog::info("[Raid] session {} character {} rejoin failed, {}", sessionId, playerSession.character.characterId, bToTown ? "send to town (party kept)" : "slot back offline");

	playerSession.rejoinTicket.clear();
	playerSession.rejoinAcked = false;
	playerSession.raidDediSessionId = 0;
	playerSession.raidMatchId = 0;
	playerSession.location = PlayerLocation::None;	// 캐릭터 선택 상태로 되돌린 뒤

	if (bToTown)
	{
		SendToTown(playerSession);					// 원래 요청(EnterTown)대로 마을로. 파티 자리는 유지.
	}
	else
	{
		// 클라가 이동 실패를 보고했거나 끊기는 중: 다시 오프라인 자리로. 다음 입장 때 레이드가 진행 중이면 다시 재입장을 시도한다.
		MakeMemberOffline(playerSession, raidDediSessionId, raidMatchId);
	}

	EndRaidIfEmpty(raidDediSessionId, raidMatchId, sessionId);

	if (switching)
	{
		HandleSwitchTravelFailed(playerSession, std::nullopt);
	}
}

void GameServer::BeginStart(Room& room, DediInfo& dedi)
{
	room.state = RoomState::Starting;
	room.matchId = nextMatchId_++;
	room.dediSessionId = dedi.sessionId;
	room.launchId = dedi.launchId;
	room.startedAt = std::chrono::steady_clock::now();
	room.acked = false;
	room.tickets.clear();
	room.starters.clear();
	
	for (const RoomMember& member : room.members)
	{
		if (member.sessionId != 0) // 오프라인 자리는 티켓 없음 (데디가 기다리지 않게).
		{
			room.tickets[member.characterId] = MakeTicket();
			room.starters.push_back({ member.characterId, member.classId, member.name });
		}
	}

	dedi.state = DediState::Reserved;
	dedi.roomId = room.roomId;
}

void GameServer::AllocateRaidToDedi(Room& room, DediInfo& dedi, ISession& dediSession)
{
	BeginStart(room, dedi);
	spdlog::info("[Raid] room {} start: matchId={} serverId={} members={}",
		room.roomId, room.matchId, dedi.serverId, room.members.size());

	// 데디에게 할당 (티켓 포함). 티켓은 로그에 찍지 않는다.
	nlohmann::json players = nlohmann::json::array();
	for (const RoomMember& member : room.members)
	{
		auto ticket = room.tickets.find(member.characterId);
		if (ticket == room.tickets.end())
		{
			continue; // 오프라인 자리
		}
		players.push_back({ {"characterId", member.characterId}, {"ticket", ticket->second},
			{"name", member.name}, {"classId", member.classId} });
	}

	SendJson(dediSession, PacketId::S2D_Allocate,
		{ {"matchId", room.matchId}, {"roomId", room.roomId}, {"expireSec", kTicketExpireSec}, {"players", std::move(players)} });
}

void GameServer::ResetStart(Room& room)
{
	// 역링크는 이 방을 가리킬 때만 지운다 (이미 다른 방에 묶인 데디를 풀면 안 된다).
	if (room.dediSessionId != 0)
	{
		if (DediInfo* dedi = dedis_.Find(room.dediSessionId); dedi && dedi->roomId == room.roomId)
		{
			dedi->roomId = 0;
		}
	}

	room.state = RoomState::Waiting;
	room.matchId = 0;
	room.dediSessionId = 0;
	room.launchId = 0;
	room.acked = false;
	room.inCombat = false;
	room.tickets.clear();
	room.starters.clear();
}

void GameServer::CancelStart(Room& room, CancelReason reason, bool notifyDedi)
{
	if (room.state != RoomState::Starting)
	{
		return; // 취소할 시작이 없다 (InGame 이후는 3차 종료 흐름).
	}

	const uint64_t matchId = room.matchId;
	if (room.dediSessionId == 0)
	{
		launcher_.Stop(room.launchId); // 아직 등록하지 않은(부팅 중인) 데디. 등록한 데디는 살려 두고 다시 쓴다.
	}

	if (DediInfo* dedi = dedis_.Find(room.dediSessionId); dedi && dedi->roomId == room.roomId)
	{
		if (notifyDedi)
		{
			if (PlayerSession* dediSession = sessions_.Find(dedi->sessionId); dediSession && !dediSession->disconnecting)
			{
				SendJson(*dediSession->session, PacketId::S2D_Cancel, { {"matchId", matchId} }); // 데디는 티켓 폐기 후 Idle.
			}
		}
		dedi->state = DediState::Idle; // 살아 있으면 다시 할당 가능. 끊기는 중이면 곧 Remove된다.
	}

	// TravelToRaid 이후 취소 (PlayerMissing 등)이면 InRaid로 바뀐 멤버 위치를 되돌린다.
	for (const RoomMember& member : room.members)
	{
		if (PlayerSession* memberSession = sessions_.Find(member.sessionId); memberSession && memberSession->location == PlayerLocation::InRaid)
		{
			memberSession->location = PlayerLocation::None;
			memberSession->raidDediSessionId = 0; // 남겨 두면 나중에 마을에 도착할 때 다른 방의 레이드를 빈 레이드로 보고 끝낼 수 있다.
			memberSession->raidMatchId = 0;
		}
	}

	ResetStart(room);
	spdlog::info("[Raid] room {} matchId={} start cancelled (reason={})", room.roomId, matchId, static_cast<int>(reason));

	BroadcastRoom(room, PacketId::S2C_StartCancelled, { {"reason", reason} });
	BroadcastRoom(room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(room)} }); // state가 Waiting으로 돌아왔음을 알린다.

}

void GameServer::ReleaseDediRoom(DediInfo& dedi)
{
	if (dedi.roomId == 0)
	{
		return;
	}

	Room* room = rooms_.Find(dedi.roomId);
	if (!room || room->dediSessionId != dedi.sessionId)
	{
		// 링크가 어긋났다 == 코드 버그. 데디 쪽만 정리.
		spdlog::error("[Raid] dedi serverId={} linked to room {} but link broken", dedi.serverId, dedi.roomId);
		dedi.roomId = 0;
		return;
	}

	if (room->state == RoomState::Starting)
	{
		CancelStart(*room, CancelReason::ServerFailed, false); // 죽은 데디에는 보낼 필요 없다.
	}
	else if (room->state == RoomState::InGame)
	{
		// 1차 임시: 방을 Waiting으로 되돌린다 (3차에 S2C_RaidEnded).
		spdlog::warn("[Raid] room {} matchId={} dedi lost in game, back to waiting", room->roomId, room->matchId);
		ResetStart(*room);
		BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room", RoomToJson(*room)} });
	}
}

void GameServer::SendToTown(PlayerSession& playerSession, PlayerLocation fallbackLocation)
{
	playerSession.townFallbackLocation = fallbackLocation;

	DediInfo* town = dedis_.FindTown(playerSession.worldId, [this](const DediInfo& dedi)
		{
			const PlayerSession* dediSession = sessions_.Find(dedi.sessionId);
			return dediSession && !dediSession->disconnecting; // 끊기는 중인 데디는 고르지 않는다.
		});

	if (!town)
	{
		FailTownEnter(playerSession, TownEnterFailReason::NoServer);
		return;
	}

	PlayerSession* townSession = sessions_.Find(town->sessionId); // usable에서 있는 걸 확인함.

	playerSession.location = PlayerLocation::TownPending;
	playerSession.townDediSessionId = town->sessionId;
	playerSession.townAcked = false;
	playerSession.townSentAt = std::chrono::steady_clock::now();
	playerSession.townTicket = MakeTicket();

	const CharacterInfo& character = playerSession.character;
	nlohmann::json expect = { {"ticket", playerSession.townTicket}, {"characterId", character.characterId},
		{"accountId", playerSession.accountId}, {"classId", character.classId},
		{"name", character.name}, {"expireSec", kTicketExpireSec}, {"roomId", playerSession.roomId} }; // 레이드에서 돌아오면 방(파티)이 유지된다

	// fallbackLocation == InRaid: 레이드 종료, C2S_LeaveRaid로 레이드에서 돌아오는 경우만 해당한다.
	const bool bRaidReturn = fallbackLocation == PlayerLocation::InRaid;
	if (bRaidReturn)
	{
		expect["raidReturn"] = true;	// 저장 위치 대신 마을 레이드 입구 앞 (4-4)
	}
	else if (character.townPos)
	{
		expect["pos"] = TownPositionToJson(*character.townPos);
	}
	SendJson(*townSession->session, PacketId::S2D_ExpectPlayer, expect);

	spdlog::info("[Town] session {} character {} world {} -> town serverId={} (dedi world {}) expect sent ({})",
		playerSession.session->Id(), character.characterId, playerSession.worldId, town->serverId, town->worldId,
		bRaidReturn ? "raid return" : (character.townPos ? "saved pos" : "player start"));
}

void GameServer::FailTownEnter(PlayerSession& playerSession, TownEnterFailReason reason)
{
	spdlog::info("[Town] session {} character {} town enter failed reason={}", playerSession.session->Id(), playerSession.character.characterId, static_cast<int>(reason));
	const PlayerLocation fallback = playerSession.townFallbackLocation;
	ClearTown(playerSession);
	playerSession.location = fallback; // 레이드에서 출발했으면 InRaid로 롤백해 재시도 가능하게 한다.
	if (playerSession.characterSwitch.requestId != 0)
	{
		HandleSwitchTravelFailed(playerSession, reason); // 전환 중에는 S2C_TownEnterFailed 대신 S2C_SwitchCharacterResult.
		return;
	}
	if (!playerSession.disconnecting)
	{
		SendJson(*playerSession.session, PacketId::S2C_TownEnterFailed, { {"reason",reason} });
	}

}

void GameServer::SendKick(uint64_t dediSessionId, uint64_t characterId, KickReason reason)
{
	if (PlayerSession* dediSession = sessions_.Find(dediSessionId); dediSession && !dediSession->disconnecting)
	{
		SendJson(*dediSession->session, PacketId::S2D_Kick, { {"characterId", characterId}, {"reason", reason} });
	}
}

void GameServer::KickFromTown(PlayerSession& playerSession, KickReason reason)
{
	AbandonCharacterSwitch(playerSession, reason); // 전환 중이면 이전 캐릭터의 마을 연결도 함께. 대상 쪽은 아래가 늘 하던 대로.
	if (playerSession.location != PlayerLocation::TownPending && playerSession.location != PlayerLocation::InTown)
	{
		return;
	}

	const uint64_t characterId = playerSession.character.characterId;
	// TownPending이어도 보낸다: 데디는 아직 안 쓴 티켓을 지운다. 같은 연결이라 ExpectPlayer보다 늦게 도착한다.
	SendKick(playerSession.townDediSessionId, characterId, reason);
	spdlog::info("[Town] session {} character {} kicked from town reason={}", playerSession.session->Id(), characterId, static_cast<int>(reason));
	StopMatching(playerSession, MatchingReason::Unavailable);

	const uint64_t raidDediSessionId = playerSession.raidDediSessionId;
	const uint64_t raidMatchId = playerSession.raidMatchId;
	ClearTown(playerSession);

	if (raidDediSessionId == 0)
	{
		return; // 마을에 도착한 뒤거나 캐릭터 선택에서 온 사람.
	}

	// 레이드에서 마을로 오던 중이었다. 게임 연결은 아직 레이드에 있을 수 있으니 그쪽도 끊고, 도착 때 할 빈 레이드 확인을 여기서 한다.
	playerSession.raidDediSessionId = 0;
	playerSession.raidMatchId = 0;
	SendKick(raidDediSessionId, characterId, reason);
	EndRaidIfEmpty(raidDediSessionId, raidMatchId, playerSession.session->Id());
}

void GameServer::HandleSwitchTravelFailed(PlayerSession& playerSession, std::optional<TownEnterFailReason> townReason)
{
	CharacterSwitch& sw = playerSession.characterSwitch;
	if (playerSession.disconnecting)
	{
		AbandonCharacterSwitch(playerSession, KickReason::Disconnected); // 알릴 곳이 없다. OnDisconnected가 나머지를 정리한다.
		return;
	}

	const int32_t requestId = sw.requestId;
	nlohmann::json extra = nlohmann::json::object();
	if (townReason)
	{
		extra["townReason"] = static_cast<int>(*townReason);
	}

	if (sw.recovering)
	{
		// 복구마저 실패했다: 재시도 없이 끝낸다. 서버는 이 캐릭터를 마을 밖으로 보므로 이전 연결이 남아 있으면 내보낸다.
		const uint64_t characterId = playerSession.character.characterId;
		spdlog::warn("[Switch] session {} request {} recovery of character {} failed", playerSession.session->Id(), requestId, characterId);
		AbandonCharacterSwitch(playerSession, KickReason::Disconnected);
		extra["keptPrevious"] = false;
		SendSwitchResult(*playerSession.session, requestId, "failed", characterId, extra);
		return;
	}

	// 대상 캐릭터가 파티 자리를 되찾았다면 돌려준다 (레이드 재입장 자리는 FailRaidRejoin이 이미 돌려놓았다).
	if (playerSession.roomId != 0 && !MakeMemberOffline(playerSession, 0, 0))
	{
		LeaveRoom(playerSession);
	}

	const PlayerSession* previousDedi = sessions_.Find(sw.previousDediSessionId);
	const bool previousLive = sw.previousConnected && previousDedi && !previousDedi->disconnecting;

	playerSession.character = sw.previous;
	const uint64_t characterId = playerSession.character.characterId;

	if (!sw.travelIssued && previousLive)
	{
		// 클라는 아무 곳으로도 출발하지 않았고 이전 마을 연결이 그대로다: 세션만 되돌린다. 이동 없음.
		spdlog::info("[Switch] session {} request {} destination failed before travel, previous character {} kept", playerSession.session->Id(), requestId, characterId);
		playerSession.location = PlayerLocation::InTown;
		playerSession.townDediSessionId = sw.previousDediSessionId;
		playerSession.townAcked = true;
		sw = CharacterSwitch{};
		extra["keptPrevious"] = true;
		SendSwitchResult(*playerSession.session, requestId, "failed", characterId, extra);
		return;
	}

	// 목적지로 출발했거나 이전 연결이 사라졌다: 이전 캐릭터를 새 마을 티켓으로 복구한다. 같은 요청 번호로 한 번만 시도한다.
	spdlog::warn("[Switch] session {} request {} destination failed, recovering character {} via fresh town ticket", playerSession.session->Id(), requestId, characterId);
	sw.recovering = true;
	sw.travelIssued = false;
	SendSwitchResult(*playerSession.session, requestId, "recovering", characterId, extra);
	SendToTown(playerSession); // 실패하면 FailTownEnter가 다시 여기로 와서 끝낸다.
}

void GameServer::CompleteCharacterSwitch(PlayerSession& playerSession, uint64_t arrivalDediSessionId)
{
	CharacterSwitch& sw = playerSession.characterSwitch;
	const bool restored = sw.recovering;
	const int32_t requestId = sw.requestId;
	const uint64_t characterId = playerSession.character.characterId;

	// 이전 연결은 목적지 도착이 확인된 지금에야 내보낸다. 복구로 같은 마을에 돌아왔다면 같은 characterId의 새 연결까지 킥하게 되므로 건너뛴다.
	if (sw.previousConnected && !(restored && sw.previousDediSessionId == arrivalDediSessionId))
	{
		SendKick(sw.previousDediSessionId, sw.previous.characterId, KickReason::Disconnected);
	}

	spdlog::info("[Switch] session {} request {} completed, character {} restored={}", playerSession.session->Id(), requestId, characterId, restored);
	sw = CharacterSwitch{};
	SendSwitchResult(*playerSession.session, requestId, "completed", characterId, { {"restored", restored} });
}

void GameServer::AbandonCharacterSwitch(PlayerSession& playerSession, KickReason reason)
{
	CharacterSwitch& sw = playerSession.characterSwitch;
	if (sw.requestId == 0)
	{
		return;
	}

	if (sw.previousConnected)
	{
		SendKick(sw.previousDediSessionId, sw.previous.characterId, reason);
	}
	spdlog::info("[Switch] session {} request {} abandoned", playerSession.session->Id(), sw.requestId);
	sw = CharacterSwitch{};
}

PlayerSession* GameServer::FindSwitchPrevious(uint64_t dediSessionId, uint64_t characterId)
{
	PlayerSession* found = nullptr;
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (!found && playerSession.characterSwitch.requestId != 0 && playerSession.characterSwitch.previousDediSessionId == dediSessionId
				&& playerSession.characterSwitch.previous.characterId == characterId)
			{
				found = &playerSession;
			}
		});
	return found;
}

PlayerSession* GameServer::FindTownPlayer(uint64_t dediSessionId, uint64_t characterId)
{
	PlayerSession* found = nullptr;
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (!found && !playerSession.disconnecting && playerSession.location != PlayerLocation::None && playerSession.townDediSessionId == dediSessionId && playerSession.character.characterId == characterId)
			{
				found = &playerSession;
			}
		});
	return found;
}

DediInfo* GameServer::FindTownDedi(const std::shared_ptr<ISession>& session, PlayerSession& playerSession)
{
	DediInfo* dedi = dedis_.Find(session->Id());
	if (!dedi || dedi->role != DediRole::Town)
	{
		spdlog::warn("[Town] session {} sent town packet but is not a town dedi, disconnect", session->Id());
		DisconnectSession(playerSession);
		return nullptr;
	}
	return dedi;
}

void GameServer::ReleaseTownPlayers(uint64_t dediSessionId)
{
	// 이 데디에 이전 캐릭터가 있던 전환: 먼저 표시해야 아래 실패 처리가 제자리 복구 대신 복구 티켓 경로를 고른다.
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (playerSession.characterSwitch.requestId != 0 && playerSession.characterSwitch.previousDediSessionId == dediSessionId)
			{
				playerSession.characterSwitch.previousConnected = false;
			}
		});

	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (playerSession.location == PlayerLocation::None || playerSession.townDediSessionId != dediSessionId)
			{
				return;
			}

			if (playerSession.location == PlayerLocation::TownPending)
			{
				FailTownEnter(playerSession, TownEnterFailReason::ServerFailed);
			}
			else
			{
				// InTown: 클라는 자기 게임 연결 끊김(NetworkFailure) 으로 안다. -> 4단계에서 캐릭터 선택 화면으로.
				StopMatching(playerSession, MatchingReason::Unavailable);
				ClearTown(playerSession);
			}
		});
}
