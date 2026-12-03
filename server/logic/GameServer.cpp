#include "GameServer.h"
#include "net/ISession.h"
#include "logic/IAccountStore.h"
#include "logic/World.h"

#include <algorithm>

namespace
{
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
	
	// 본문을 Json 객체로 파싱. 깨졌으면 연결을 끊고 false (응답은 보내지 않는다.)
	bool ParseObject(ISession& session, PacketId packetId, const std::vector<uint8_t>& body, nlohmann::json& out)
	{
		out = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
		if (out.is_discarded() || !out.is_object())
		{
			spdlog::warn("[Logic] session {} bad json (id={})", session.Id(), static_cast<uint16_t>(packetId));
			session.Disconnect();
			return false;
		}

		return true;
	}

	// 방 기능을 쓸 수 있는 상태: 월드에 들어갔고 캐릭터를 골랐다.
	bool CanUseRoom(const PlayerSession& playerSession)
	{
		return playerSession.state == LoginState::InWorld && playerSession.character.characterId != 0;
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
				{"isHost", member.sessionId == room.hostSessionId}
				});
		}

		return  { {"roomId", room.roomId}, {"title", room.title}, {"maxMembers", kMaxRoomMembers}, {"members", std::move(members)} };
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
	if (!playerSession)
	{
		return; // 이미 해제 처리된 연결.
	}

	const bool isAuthPacket = (id == PacketId::C2S_Register || id == PacketId::C2S_Login);
	if (!IsLoggedIn(playerSession->state) && !isAuthPacket)
	{
		spdlog::warn("[Logic] session {} packet id={} before a login, disconnect", session->Id(),static_cast<uint16_t>(id));
		session->Disconnect();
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
		if (!ParseObject(*session, id, body, req))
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
		if (!ParseObject(*session, id, body, req))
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
		if (!ParseObject(*session, id, body, req))
		{
			return;
		}

		HandleSelectCharacter(session, req);
		break;
	}

	case PacketId::C2S_RoomList:
		HandleRoomList(session);
		break;

	case PacketId::C2S_CreateRoom:
	{
		nlohmann::json req;
		if (!ParseObject(*session, id, body, req))
		{
			return;
		}

		HandleCreateRoom(session, req);
		break;
	}

	case PacketId::C2S_JoinRoom:
	{
		nlohmann::json req;
		if (!ParseObject(*session, id, body, req))
		{
			return;
		}

		HandleJoinRoom(session, req);
		break;
	}

	case PacketId::C2S_LeaveRoom:
	{
		HandleLeaveRoom(session);
		break;
	}

	default:
		spdlog::warn("[Logic] session {} unknown packet id={}", session->Id(), static_cast<uint16_t>(id));
		break;
	}
}

void GameServer::OnDisconnected(std::shared_ptr<ISession> session)
{
	if (PlayerSession* playerSession = sessions_.Find(session->Id()); playerSession && playerSession->roomId != 0)
	{
		LeaveRoom(*playerSession); // 방장이면 일단 해산, 아니면 남은 사람에게 RoomUpdate.
	}

	sessions_.Remove(session->Id());
	spdlog::info("[Logic] session {} disconnected", session->Id());
}

void GameServer::OnTick(std::chrono::steady_clock::time_point now)
{
	constexpr auto kLoginTimeout = std::chrono::seconds(10);

	std::vector <std::shared_ptr<ISession>> expired;
	sessions_.ForEach([&](PlayerSession& playerSession)
		{
			if (!IsLoggedIn(playerSession.state) && now - playerSession.connectedAt >= kLoginTimeout)
			{
				expired.push_back(playerSession.session);
			}
		});

	for (auto& s : expired)
	{
		spdlog::info("[Logic] session {} login timeout, disconnect", s->Id());
		s->Disconnect();
	}
}

void GameServer::HandleLogin(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* ps = sessions_.Find(session->Id());
	if (!ps || ps->state != LoginState::Connected)
	{
		// 이미 로그인 중(LoggingIn)이거나 완료(LoggedIn) → 거절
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

	const uint64_t sessionId = session->Id();
	store_.Login(std::move(loginId), std::move(password),
		[this,sessionId](AuthResult result, AccountInfo info)
		{
			PlayerSession* ps = sessions_.Find(sessionId);
			if (!ps)
			{
				return; // 결과 오기 전에 끊김.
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
					old->state = LoginState::Connected;
					old->session->Disconnect();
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
	if (!ps || ps->state != LoginState::Connected)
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

	const uint64_t sessionId = session->Id();
	store_.Register(std::move(loginId), std::move(password),
		[this, sessionId](AuthResult result)
		{
			PlayerSession* ps = sessions_.Find(sessionId);
			if (!ps)
			{
				return; // 결과 오기 전에 끊김
			}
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

	const uint64_t sessionId = session->Id();
	const uint64_t accountId = playerSession->accountId; // 클라가 보낸 값이 아니라 로그인 때 세션에 붙인 값.

	spdlog::info("[Logic] session {} character list request accountId={}", sessionId, accountId);

	store_.ListCharacters(accountId,
		[this, sessionId, accountId](AuthResult result, std::vector<CharacterInfo>characters)
		{
			PlayerSession* playerSession = sessions_.Find(sessionId);
			if (!playerSession || playerSession->accountId != accountId)
			{
				return; // 결과가 오기 전에 끊겼거나, 이 세션의 계정이 바뀌었다.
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
	nlohmann::json list = nlohmann::json::array();
	for (const WorldDef& world : kWorlds)
	{
		int population = 0;
		sessions_.ForEach([&](PlayerSession& playerSession)
			{
				if (playerSession.state == LoginState::InWorld && playerSession.worldId == world.id)
				{
					++population;
				}
			});
		list.push_back({ {"worldId",world.id},{"name",std::string(world.name)},{"population",population} });
	}
	SendJson(*session, PacketId::S2C_WorldList, { {"result",AuthResult::Ok},{"worlds",std::move(list)} });

}

void GameServer::HandleSelectWorld(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || playerSession->state != LoginState::LoggedIn)
	{
		// 이미 월드에 들어갔으면 거절 (월드 이동은 M1 이후).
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

	playerSession->state = LoginState::InWorld;
	playerSession->worldId = world->id;
	spdlog::info("[Logic] session {} accountId={} entered world {}", session->Id(), playerSession->accountId, world->id);

	SendJson(*session, PacketId::S2C_SelectWorldResult, { {"result",AuthResult::Ok},{"worldId",world->id} });
}

void GameServer::HandleSelectCharacter(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || playerSession->state != LoginState::InWorld || playerSession->roomId != 0)
	{
		// 월드를 아직 안 골랐거나 방안에서 캐릭터를 바꾸려함.
		SendJson(*session, PacketId::S2C_SelectCharacterResult, { {"result",AuthResult::InvalidRequest} });
		return;
	}
	
	// 음수, 문자열, 0은 거른다. 양수 Json 정수는 unsigned로 파싱된다.
	auto it = req.find("characterId");
	if (it == req.end() || !it->is_number_unsigned() || it->get<uint64_t>() == 0)
	{
		SendJson(*session, PacketId::S2C_SelectCharacterResult, { {"result",AuthResult::InvalidRequest} });
		return;
	}

	const uint64_t characterId = it->get<uint64_t>();
	const uint64_t sessionId = session->Id();
	const uint64_t accountId = playerSession->accountId;

	store_.ListCharacters(accountId,
		[this, sessionId, accountId, characterId](AuthResult result, std::vector<CharacterInfo>characters)
		{
			PlayerSession* playerSession = sessions_.Find(sessionId);
			if (!playerSession || playerSession->accountId != accountId)
			{
				return; // 결과가 오기전에 끊겼거나 계정이 바뀜.
			}

			if (result != AuthResult::Ok)
			{
				SendJson(*playerSession->session, PacketId::S2C_SelectCharacterResult, { {"result",result} });
				return;
			}
			
			// DB를 기다리는 사이에 방에 들어갔다면 캐릭터를 바꾸면 안된다.
			if (playerSession->state != LoginState::InWorld || playerSession->roomId != 0)
			{
				SendJson(*playerSession->session, PacketId::S2C_SelectCharacterResult, { {"result", AuthResult::InvalidRequest} });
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
				SendJson(*playerSession->session, PacketId::S2C_SelectCharacterResult, { {"result", AuthResult::InvalidRequest} });
				return;
			}

			playerSession->character = std::move(*found);
			spdlog::info("[Logic] session {} accountId={} selected character {} ({})",
				sessionId, accountId, characterId, playerSession->character.name);

			SendJson(*playerSession->session, PacketId::S2C_SelectCharacterResult,
				{ {"result", AuthResult::Ok}, {"characterId", characterId} });
		});
}

void GameServer::HandleRoomList(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || playerSession->state != LoginState::InWorld)
	{
		SendJson(*session, PacketId::S2C_RoomListResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	nlohmann::json list = nlohmann::json::array();
	rooms_.ForEach([&](const Room& room)
		{
			std::string hostName;
			for (const RoomMember& member : room.members)
			{
				if (member.sessionId == room.hostSessionId)
				{
					hostName = member.name;
					break;
				}
			}
			list.push_back({ {"roomId", room.roomId}, {"title", room.title}, {"hostName", hostName}, {"memberCount", room.members.size()}, {"maxMembers", kMaxRoomMembers} });
		});

	SendJson(*session, PacketId::S2C_RoomListResult, { {"result",RoomResult::Ok},{"rooms",std::move(list)} });
}

void GameServer::HandleCreateRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());

	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->roomId != 0)
	{
		// 월드, 캐릭터를 아직 안 골랐거나 이미 방에 있음.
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
	playerSession->roomId = room.roomId;
	
	spdlog::info("[Logic] session {} character {} created room {}", session->Id(), playerSession->character.characterId, room.roomId);
	SendJson(*session, PacketId::S2C_CreateRoomResult, { {"result",RoomResult::Ok},{"room",RoomToJson(room)}});
}

void GameServer::HandleJoinRoom(const std::shared_ptr<ISession>& session, const nlohmann::json& req)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || !CanUseRoom(*playerSession) || playerSession->roomId != 0)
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
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::RoomNotFound} });
		return;
	}
	if (room->members.size() >= kMaxRoomMembers)
	{
		SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::RoomFull} });
		return;
	}

	room->members.push_back(MakeMember(*playerSession));
	playerSession->roomId = room->roomId;
	spdlog::info("[Logic] session {} character {} joined room {} ({}/{})", session->Id(), playerSession->character.characterId, room->roomId, room->members.size(), kMaxRoomMembers);
	
	const nlohmann::json roomJson = RoomToJson(*room);
	SendJson(*session, PacketId::S2C_JoinRoomResult, { {"result",RoomResult::Ok},{"room",roomJson} }); // 본인 먼저
	BroadcastRoom(*room, PacketId::S2C_RoomUpdate, { {"room",roomJson} }, session->Id()); // 들어온 본인은 제외.
}

void GameServer::HandleLeaveRoom(const std::shared_ptr<ISession>& session)
{
	PlayerSession* playerSession = sessions_.Find(session->Id());
	if (!playerSession || playerSession->roomId == 0)
	{
		SendJson(*session, PacketId::S2C_LeaveRoomResult, { {"result",RoomResult::InvalidRequest} });
		return;
	}

	LeaveRoom(*playerSession);
	SendJson(*session, PacketId::S2C_LeaveRoomResult, { {"result",RoomResult::Ok} });
}

void GameServer::LeaveRoom(PlayerSession& playerSession)
{
	const uint64_t roomId = playerSession.roomId;
	playerSession.roomId = 0; // 방이 이미 없어도 세션은 방 밖 상태로.
	if (roomId == 0)
	{
		return;
	}

	Room* room = rooms_.Find(roomId);
	if (!room)
	{
		return;
	}

	const uint64_t sessionId = playerSession.session->Id();

	if (room->hostSessionId == sessionId)
	{
		// 방장 퇴장 -> 해산 (방장 위임은 M1이후).
		for (const RoomMember& member : room->members)
		{
			if (member.sessionId == sessionId)
			{
				continue;
			}

			if (PlayerSession* otherSession = sessions_.Find(member.sessionId))
			{
				otherSession->roomId = 0;
				SendJson(*otherSession->session, PacketId::S2C_RoomClosed, { {"roomId",roomId} });
			}
		}
		spdlog::info("[Logic] room {} closed (host session {} left)", roomId, sessionId);
		rooms_.Remove(roomId); // 여기서부터 room은 무효. 아래에서 쓰면 안 된다.
		return;
	}

	std::erase_if(room->members, [sessionId](const RoomMember& member)
		{
			return member.sessionId == sessionId;
		});
	spdlog::info("[Logic] session {} left room {} ({} left)", sessionId, roomId, room->members.size());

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
