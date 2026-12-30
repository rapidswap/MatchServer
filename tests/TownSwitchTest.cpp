#include "logic/GameServer.h"
#include "net/ISession.h"

#include <deque>
#include <iostream>
#include <stdexcept>
#include <sodium.h>

namespace
{
	using nlohmann::json;
	using enum PacketId;
	constexpr uint64_t PreviousCharacter = 11;
	constexpr uint64_t TargetCharacter = 12;
	constexpr uint64_t OtherCharacter = 21;

	void Require(bool condition, const char* failure)
	{
		if (!condition)
		{
			throw std::runtime_error(failure);
		}
	}

	class AccountFixture final : public IAccountStore
	{
		void Register(std::string, std::string, RegisterCallback cb) override { cb(AuthResult::Ok); }
		void Login(std::string id, std::string, LoginCallback cb) override { cb(AuthResult::Ok, { id == "other" ? 2u : 1u }); }
		void ListCharacters(uint64_t accountId, uint16_t, CharacterListCallback cb) override
		{
			if (accountId == 2)
			{
				cb(AuthResult::Ok, { { .characterId = OtherCharacter, .worldId = 1, .slot = 0, .classId = 1, .name = "Other" } });
				return;
			}
			cb(AuthResult::Ok, {
				{ .characterId = PreviousCharacter, .worldId = 1, .slot = 0, .classId = 1, .name = "Previous" },
				{ .characterId = TargetCharacter, .worldId = 1, .slot = 1, .classId = 2, .name = "Target" }
			});
		}
		void SaveTownPosition(uint64_t, TownPosition) override {}
		void SaveRaidClear(RaidClearRecord, RaidClearCallback cb) override { cb({}); }
	};

	struct Peer final : ISession
	{
		explicit Peer(uint64_t id) : id(id) {}
		uint64_t Id() const override { return id; }
		void Disconnect() override { disconnected = true; }
		void Send(PacketId id, const uint8_t* data, uint16_t size) override
		{
			messages.emplace_back(id, json::parse(data, data + size));
		}
		json Next(PacketId expected, const char* failure)
		{
			Require(!disconnected && !messages.empty() && messages.front().first == expected, failure);
			auto body = std::move(messages.front().second);
			messages.pop_front();
			return body;
		}
		uint64_t id;
		bool disconnected = false;
		std::deque<std::pair<PacketId, json>> messages;
	};

	struct Scenario
	{
		std::string fixtureKey = std::to_string(randombytes_random()) + std::to_string(randombytes_random());
		AccountFixture accounts;
		GameServer server{ accounts, GameConfig{ .dediKey = fixtureKey } };
		std::shared_ptr<Peer> player = std::make_shared<Peer>(1);
		std::shared_ptr<Peer> town = std::make_shared<Peer>(2);
		std::string ticket;

		Scenario()
		{
			server.OnConnected(player);
			server.OnConnected(town);
			Send(town, D2S_Register, { {"instanceId", "town-fixture"}, {"ip", "127.0.0.1"},
				{"port", 7779}, {"build", "fixture"}, {"role", "town"}, {"key", fixtureKey} });
			town->Next(S2D_RegisterAck, "town registration");
			Send(player, C2S_Login, { {"id", "fixture"}, {"password", "fixture-input"} });
			Require(player->Next(S2C_LoginResult, "login result").at("result") == 0, "login succeeded");
			Send(player, C2S_SelectWorld, { {"worldId", 1} });
			Require(player->Next(S2C_SelectWorldResult, "world selection result").at("result") == 0, "world selected");
			Send(player, C2S_SelectCharacter, { {"characterId", PreviousCharacter} });
			Require(player->Next(S2C_SelectCharacterResult, "first selection result").at("result") == 0, "first selection succeeded");
			Send(player, C2S_EnterTown);
			ExpectTicket(PreviousCharacter);
			Ack(PreviousCharacter, true);
			player->Next(S2C_TravelToTown, "first town travel");
			Send(town, D2S_PlayerJoined, { {"characterId", PreviousCharacter} });
		}

		void Send(const std::shared_ptr<Peer>& peer, PacketId packet, json body = json::object())
		{
			const auto text = body.dump();
			server.OnPacket(peer, packet, { text.begin(), text.end() });
		}

		std::string ExpectTicket(uint64_t characterId)
		{
			const auto body = town->Next(S2D_ExpectPlayer, "destination ticket expected before any kick");
			Require(body.at("characterId") == characterId, "ticket belongs to the expected character");
			ticket = body.at("ticket").get<std::string>();
			return ticket;
		}

		void Ack(uint64_t characterId, bool ok)
		{
			Send(town, D2S_ExpectAck, { {"characterId", characterId}, {"ok", ok}, {"ticket", ticket} });
		}

		json ExpectStage(const char* stage, uint64_t characterId, int requestId)
		{
			const auto body = player->Next(S2C_SwitchCharacterResult, "request-scoped switch result expected");
			Require(body.at("switchRequestId") == requestId && body.at("stage") == stage
				&& body.at("characterId") == characterId, "switch result has the expected request, stage and character");
			return body;
		}

		void Start(int requestId)
		{
			Send(player, C2S_SwitchCharacter, { {"characterId", TargetCharacter}, {"switchRequestId", requestId} });
			ExpectStage("accepted", TargetCharacter, requestId);
			ExpectTicket(TargetCharacter);
			Require(town->messages.empty(), "approval must not kick the previous character");
		}
	};

	void VerifyFailureRecovery()
	{
		Scenario s;
		s.Start(1);
		const auto expiredTicket = s.ticket;
		s.server.OnTick(std::chrono::steady_clock::now() + std::chrono::seconds(5));
		Require(s.ExpectStage("failed", PreviousCharacter, 1).at("keptPrevious") == true,
			"admission timeout must keep the previous connection");
		Require(!s.town->disconnected, "switch ACK timeout must not disconnect the old town");
		s.Start(2);
		s.Send(s.town, D2S_ExpectAck, { {"characterId", TargetCharacter}, {"ok", true}, {"ticket", expiredTicket} });
		Require(s.player->messages.empty(), "a delayed ACK cannot approve the next request for the same character");
		s.Ack(TargetCharacter, true);
		const auto travel = s.player->Next(S2C_TravelToTown, "new character travel");
		Require(travel.at("switchRequestId") == 2 && travel.at("characterId") == TargetCharacter, "new travel is correlated");

		s.Send(s.player, C2S_TownEnterFailed);
		s.Send(s.player, C2S_TownEnterFailed, { {"switchRequestId", 1}, {"characterId", TargetCharacter} });
		Require(s.player->messages.empty(), "unrelated and stale failures cannot cancel a switch");

		s.Send(s.town, D2S_PlayerLeft, { {"characterId", PreviousCharacter} });
		s.Send(s.player, C2S_TownEnterFailed, { {"switchRequestId", 2}, {"characterId", TargetCharacter} });
		s.ExpectStage("recovering", PreviousCharacter, 2);
		const auto recoveryTicket = s.ExpectTicket(PreviousCharacter);
		Require(!recoveryTicket.empty() && recoveryTicket != travel.at("ticket").get<std::string>(), "recovery uses a fresh ticket");
		s.Ack(PreviousCharacter, true);
		const auto recovery = s.player->Next(S2C_TravelToTown, "previous character rollback travel");
		Require(recovery.at("switchRequestId") == 2 && recovery.at("characterId") == PreviousCharacter,
			"rollback travel is correlated with the previous character");
		s.Send(s.town, D2S_PlayerJoined, { {"characterId", PreviousCharacter} });
		Require(s.ExpectStage("completed", PreviousCharacter, 2).at("restored") == true,
			"rollback completes after the previous character arrives");
	}

	void VerifySuccessfulSwitch()
	{
		Scenario s;
		s.Start(3);
		s.Ack(TargetCharacter, true);
		s.player->Next(S2C_TravelToTown, "new character travel");
		Require(s.town->messages.empty(), "travel alone must not kick the previous character");

		s.Send(s.town, D2S_PlayerJoined, { {"characterId", TargetCharacter} });
		const auto kick = s.town->Next(S2D_Kick, "old connection is cleaned after new arrival");
		Require(kick.at("characterId") == PreviousCharacter, "cleanup must use the old character id");
		Require(s.ExpectStage("completed", TargetCharacter, 3).at("restored") == false,
			"success completes for the target character");
	}

	void VerifyConcurrentAdmissionTimeouts()
	{
		Scenario s;
		auto other = std::make_shared<Peer>(3);
		s.server.OnConnected(other);
		s.Send(other, C2S_Login, { {"id", "other"}, {"password", "fixture-input"} });
		Require(other->Next(S2C_LoginResult, "other login result").at("result") == 0, "other login succeeded");
		s.Send(other, C2S_SelectWorld, { {"worldId", 1} });
		Require(other->Next(S2C_SelectWorldResult, "other world selection").at("result") == 0, "other world selected");
		s.Send(other, C2S_SelectCharacter, { {"characterId", OtherCharacter} });
		Require(other->Next(S2C_SelectCharacterResult, "other character selection").at("result") == 0, "other character selected");
		s.Send(other, C2S_EnterTown);
		s.ExpectTicket(OtherCharacter);
		s.Start(4);

		s.server.OnTick(std::chrono::steady_clock::now() + std::chrono::seconds(5));
		Require(s.ExpectStage("failed", PreviousCharacter, 4).value("keptPrevious", false),
			"another player's ACK timeout must not prevent keeping the previous character");
		Require(!s.town->disconnected, "concurrent ACK timeouts must not disconnect the shared town");
		other->Next(S2C_TownEnterFailed, "the other admission also ends on timeout");
	}
}

int main()
{
	if (sodium_init() < 0)
	{
		return 1;
	}
	try
	{
		VerifyFailureRecovery();
		VerifySuccessfulSwitch();
		VerifyConcurrentAdmissionTimeouts();
	}
	catch (const std::exception& e)
	{
		std::cerr << e.what() << '\n';
		return 1;
	}
}
