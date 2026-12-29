#include <spdlog/spdlog.h>
#include <asio.hpp>
#include "PacketDefs.h"
#include <array>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

std::vector<uint8_t> MakePacket(PacketId id, std::string_view body)
{
	PacketHeader hdr{};
	hdr.bodyLen = static_cast<uint16_t>(body.size());
	hdr.id = static_cast<uint16_t>(id);

	std::vector<uint8_t> buf(kHeaderSize + body.size());

	std::memcpy(buf.data(), &hdr, kHeaderSize);
	std::memcpy(buf.data() + kHeaderSize, body.data(), body.size());

	return buf;
}

// 패킷 하나를 받는다 (헤더 → 본문). 서버가 끊으면 asio 예외
std::pair<uint16_t, std::vector<uint8_t>> RecvPacket(asio::ip::tcp::socket& socket)
{
	PacketHeader hdr{};
	asio::read(socket, asio::buffer(&hdr, kHeaderSize));
	
	std::vector<uint8_t> body(hdr.bodyLen);
	if (hdr.bodyLen > 0)
	{
		asio::read(socket, asio::buffer(body));
	}

	return { hdr.id,std::move(body) };
}

void RunNormal(asio::ip::tcp::socket& socket, int clientNo)
{
	for (int i = 0; i < 5; ++i)
	{
		std::string msg = "client" + std::to_string(clientNo) + " msg" + std::to_string(i);
		auto pkt = MakePacket(PacketId::C2S_Echo, msg);
		asio::write(socket, asio::buffer(pkt));
		spdlog::info("[client {}] sent id={} len={} : {}", clientNo,
			static_cast<uint16_t>(PacketId::C2S_Echo), msg.size(), msg);

		auto [rid, rbody] = RecvPacket(socket);                                            // ①
		std::string_view text(reinterpret_cast<const char*>(rbody.data()), rbody.size());  // ②
		spdlog::info("[client {}] recv id={} len={} : {}", clientNo, rid, rbody.size(), text);

		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
}

// 패킷 하나를 cut 바이트에서 둘로 잘라 보낸다.
// cut < 4  : 헤더도 덜 온 상태  → 서버 ProcessRecvBuffer의 첫 번째 break
// cut >= 4 : 헤더는 왔지만 본문이 덜 온 상태 → 두 번째 break
void RunSplit(asio::ip::tcp::socket& socket, int clientNo, std::size_t cut)
{
	std::string msg = "client" + std::to_string(clientNo) + " split";
	auto pkt = MakePacket(PacketId::C2S_Echo, msg);

	asio::write(socket, asio::buffer(pkt.data(), cut));
	spdlog::info("[client {}] sent first {} bytes (of {}), waiting 2s...", clientNo, cut, pkt.size());
	std::this_thread::sleep_for(std::chrono::seconds(2));

	asio::write(socket, asio::buffer(pkt.data() + cut, pkt.size() - cut));
	spdlog::info("[client {}] sent remaining {} bytes", clientNo, pkt.size() - cut);
	std::this_thread::sleep_for(std::chrono::seconds(1));
}

// 패킷 두 개를 버퍼 하나에 이어 붙여 write 한 번으로 보낸다
void RunMerge(asio::ip::tcp::socket& socket, int clientNo)
{
	auto a = MakePacket(PacketId::C2S_Echo, "first");
	auto b = MakePacket(PacketId::C2S_Echo, "second");
	a.insert(a.end(), b.begin(), b.end());

	asio::write(socket, asio::buffer(a));
	spdlog::info("[client {}] sent 2 packets in one write ({} bytes)", clientNo, a.size());
	std::this_thread::sleep_for(std::chrono::seconds(1));
}

// bodyLen이 최대치(16KB)를 넘는 헤더만 보낸다. 서버가 끊어야 정상
void RunOversize(asio::ip::tcp::socket& socket, int clientNo)
{
	PacketHeader hdr{};
	hdr.bodyLen = 20000;
	hdr.id = static_cast<uint16_t>(PacketId::C2S_Echo);
	asio::write(socket, asio::buffer(&hdr, kHeaderSize));
	spdlog::info("[client {}] sent header with bodyLen={}", clientNo, hdr.bodyLen);

	// 서버가 끊었는지 확인: 끊겼으면 read가 eof/reset 예외를 던진다
	uint8_t dummy;
	asio::read(socket, asio::buffer(&dummy, 1));
	spdlog::error("[client {}] server did NOT close the connection", clientNo);
}

// JSON 요청 하나를 보내고 응답 하나를 받아 출력한다. 받은 JSON을 돌려준다 (깨졌으면 is_discarded()).
nlohmann::json SendJsonAndPrint(asio::ip::tcp::socket& socket, int clientNo, PacketId id, const nlohmann::json& req)
{
	auto packet = MakePacket(id, req.dump());
	asio::write(socket, asio::buffer(packet));
	spdlog::info("[client {}] sent id={} body={}", clientNo, static_cast<uint16_t>(id), req.dump());

	auto [respId, body] = RecvPacket(socket);
	nlohmann::json resp = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
	if (resp.is_discarded())
	{
		spdlog::error("[client {}] recv id={} invalid json", clientNo, respId);
		return resp;
	}
	spdlog::info("[client {}] recv id={} body={}", clientNo, respId, resp.dump());
	return resp;
}

// 응답이 {"result":0, ...}이면 true
bool IsOk(const nlohmann::json& resp)
{
	if (resp.is_discarded())
	{
		return false;
	}
	auto it = resp.find("result");
	return it != resp.end() && it->is_number() && it->get<int>() == static_cast<int>(AuthResult::Ok);
}

// Echo 하나를 보내고 응답을 받아 출력한다.
void EchoOnce(asio::ip::tcp::socket& socket, int clientNo, const std::string& msg)
{
	auto pkt = MakePacket(PacketId::C2S_Echo, msg);
	asio::write(socket, asio::buffer(pkt));
	spdlog::info("[client {}] sent echo : {}", clientNo, msg);

	auto [rid, rbody] = RecvPacket(socket);
	std::string_view text(reinterpret_cast<const char*>(rbody.data()), rbody.size());
	spdlog::info("[client {}] recv id={} : {}", clientNo, rid, text);
}

// 한 연결에서: 로그인 → (성공하면) Echo 3번 → 같은 연결로 로그인 한 번 더 (거절돼야 정상)
// 3-3 로그인 전 차단 / 로그인 후 허용 / 중복 로그인 요청 거절을 확인한다.
void RunLoginEcho(asio::ip::tcp::socket& socket, int clientNo, const std::string& id, const std::string& pw)
{
	const nlohmann::json loginReq = { {"id", id}, {"password", pw} };

	nlohmann::json resp = SendJsonAndPrint(socket, clientNo, PacketId::C2S_Login, loginReq);
	auto it = resp.find("result");
	if (resp.is_discarded() || it == resp.end() || !it->is_number() || it->get<int>() != static_cast<int>(AuthResult::Ok))
	{
		spdlog::warn("[client {}] login failed, stop (echo now would be disconnected)", clientNo);
		return;
	}

	for (int i = 0; i < 3; ++i)
	{
		EchoOnce(socket, clientNo, "client" + std::to_string(clientNo) + " after-login " + std::to_string(i));
	}

	spdlog::info("[client {}] login again on same connection (expect result 1 InvalidRequest)", clientNo);
	SendJsonAndPrint(socket, clientNo, PacketId::C2S_Login, loginReq);
}

void RunRegister(asio::ip::tcp::socket& socket, int clientNo, const std::string& id, const std::string& pw)
{
	SendJsonAndPrint(socket, clientNo, PacketId::C2S_Register, { {"id", id}, {"password", pw} });
}

void RunLogin(asio::ip::tcp::socket& socket, int clientNo, const std::string& id, const std::string& pw)
{
	SendJsonAndPrint(socket, clientNo, PacketId::C2S_Login, { {"id", id}, {"password", pw} });
}

// 3-C-2: 로그인 → 캐릭터 목록 요청 → 캐릭터를 한 줄씩 출력
void RunChars(asio::ip::tcp::socket& socket, int clientNo, const std::string& id, const std::string& pw)
{
	nlohmann::json loginResp = SendJsonAndPrint(socket, clientNo, PacketId::C2S_Login, { {"id", id}, {"password", pw} });
	if (!IsOk(loginResp))
	{
		spdlog::warn("[client {}] login failed, stop", clientNo);
		return;
	}

	// 서버는 본문을 읽지 않는다. 남의 accountId를 넣어 보내도 내 캐릭터가 와야 정상 (변조 무시 확인)
	nlohmann::json resp = SendJsonAndPrint(socket, clientNo, PacketId::C2S_CharacterList, { {"accountId", 999999} });
	if (!IsOk(resp))
	{
		spdlog::warn("[client {}] character list failed", clientNo);
		return;
	}

	auto it = resp.find("characters");
	if (it == resp.end() || !it->is_array())
	{
		spdlog::error("[client {}] no characters array", clientNo);
		return;
	}

	spdlog::info("[client {}] characters count={}", clientNo, it->size());
	for (const auto& c : *it)
	{
		spdlog::info("[client {}]   slot={} classId={} level={} characterId={} name={}", clientNo,
			c.value("slot", -1), c.value("classId", -1), c.value("level", -1),
			c.value("characterId", uint64_t{ 0 }), c.value("name", std::string{}));
	}
}

// 로그인 없이 목록 요청 → 서버가 끊어야 정상 (RunOversize와 같은 확인 방식)
void RunCharsNoLogin(asio::ip::tcp::socket& socket, int clientNo)
{
	auto pkt = MakePacket(PacketId::C2S_CharacterList, "{}");
	asio::write(socket, asio::buffer(pkt));
	spdlog::info("[client {}] sent character list without login", clientNo);

	uint8_t dummy;
	asio::read(socket, asio::buffer(&dummy, 1)); // 끊겼으면 여기서 예외
	spdlog::error("[client {}] server did NOT close the connection", clientNo);
}

// 응답의 result 값 (없거나 깨졌으면 -1)
int ResultOf(const nlohmann::json& resp)
{
	if (resp.is_discarded())
	{
		return -1;
	}
	auto it = resp.find("result");
	return (it != resp.end() && it->is_number_integer()) ? it->get<int>() : -1;
}

// 기대한 result인지 PASS/FAIL로 출력하고, 맞으면 true
bool Expect(int clientNo, const char* step, const nlohmann::json& resp, AuthResult expected)
{
	const int got = ResultOf(resp);
	const bool ok = (got == static_cast<int>(expected));
	if (ok)
	{
		spdlog::info("[client {}] PASS {} (result {})", clientNo, step, got);
	}
	else
	{
		spdlog::error("[client {}] FAIL {} (expected {}, got {})", clientNo, step, static_cast<int>(expected), got);
	}
	return ok;
}

// 3-D: 로그인 → 월드 목록 → 없는 월드 선택(거절) → 월드 선택 → 재선택(거절) → 캐릭터 목록
//      → 11초 대기 후 Echo (월드 입장 뒤 로그인 타임아웃에 걸리지 않는지) → 월드 목록(인원 반영)
void RunWorld(asio::ip::tcp::socket& socket, int clientNo, const std::string& id, const std::string& pw)
{
	if (!Expect(clientNo, "login", SendJsonAndPrint(socket, clientNo, PacketId::C2S_Login, { {"id", id}, {"password", pw} }), AuthResult::Ok))
	{
		return;
	}

	Expect(clientNo, "world list", SendJsonAndPrint(socket, clientNo, PacketId::C2S_WorldList, nlohmann::json::object()), AuthResult::Ok);
	Expect(clientNo, "select unknown world 99", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectWorld, { {"worldId", 99} }), AuthResult::InvalidRequest);
	Expect(clientNo, "select world as string", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectWorld, { {"worldId", "1"} }), AuthResult::InvalidRequest);
	Expect(clientNo, "select world 1", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectWorld, { {"worldId", 1} }), AuthResult::Ok);
	Expect(clientNo, "select world 1 again", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectWorld, { {"worldId", 1} }), AuthResult::Ok); // DESIGN 4-3: 방·마을 밖에서는 다시 고를 수 있다
	Expect(clientNo, "character list in world", SendJsonAndPrint(socket, clientNo, PacketId::C2S_CharacterList, nlohmann::json::object()), AuthResult::Ok);

	spdlog::info("[client {}] waiting 11s (login timeout is 10s; in-world session must stay)", clientNo);
	std::this_thread::sleep_for(std::chrono::seconds(11));
	EchoOnce(socket, clientNo, "still alive after 11s"); // 끊겼으면 여기서 예외 → FAIL
	spdlog::info("[client {}] PASS no timeout after entering world", clientNo);

	Expect(clientNo, "world list after enter (population >= 1)", SendJsonAndPrint(socket, clientNo, PacketId::C2S_WorldList, nlohmann::json::object()), AuthResult::Ok);
}

// 5-A: 로그인 → 월드 전 선택(거절) → 월드 선택 → 캐릭터 목록 → 잘못된 ID들(거절) → 내 캐릭터 선택 → 다른 캐릭터로 변경
void RunSelectChar(asio::ip::tcp::socket& socket, int clientNo, const std::string& id, const std::string& pw)
{
	if (!Expect(clientNo, "login", SendJsonAndPrint(socket, clientNo, PacketId::C2S_Login, { {"id", id}, {"password", pw} }), AuthResult::Ok))
	{
		return;
	}

	// 캐릭터 ID를 알아야 하므로 목록은 월드 선택 전에 먼저 받는다 (지금은 LoggedIn에서도 목록 허용)
	nlohmann::json listResp = SendJsonAndPrint(socket, clientNo, PacketId::C2S_CharacterList, nlohmann::json::object());
	auto chars = listResp.find("characters");
	if (!IsOk(listResp) || chars == listResp.end() || !chars->is_array() || chars->size() < 2)
	{
		spdlog::error("[client {}] FAIL need at least 2 characters", clientNo);
		return;
	}
	const uint64_t firstId = (*chars)[0].value("characterId", uint64_t{ 0 });
	const uint64_t secondId = (*chars)[1].value("characterId", uint64_t{ 0 });

	Expect(clientNo, "select before world", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", firstId} }), AuthResult::InvalidRequest);
	Expect(clientNo, "select world 1", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectWorld, { {"worldId", 1} }), AuthResult::Ok);

	Expect(clientNo, "select missing field", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, nlohmann::json::object()), AuthResult::InvalidRequest);
	Expect(clientNo, "select id as string", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", std::to_string(firstId)} }), AuthResult::InvalidRequest);
	Expect(clientNo, "select id 0", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", 0} }), AuthResult::InvalidRequest);
	Expect(clientNo, "select id -1", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", -1} }), AuthResult::InvalidRequest);
	Expect(clientNo, "select not-owned id 999999", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", 999999} }), AuthResult::InvalidRequest);

	Expect(clientNo, "select my first character", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", firstId} }), AuthResult::Ok);
	Expect(clientNo, "change to my second character", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", secondId} }), AuthResult::Ok);
}

// 5-B: 방 생성·목록. 같은 서버에서 두 번 돌리면 두 번째 목록도 방 1개여야 한다 (첫 연결이 끊길 때 방이 지워졌는지)
void RunRoom(asio::ip::tcp::socket& socket, int clientNo, const std::string& id, const std::string& pw)
{
	if (!Expect(clientNo, "login", SendJsonAndPrint(socket, clientNo, PacketId::C2S_Login, { {"id", id}, {"password", pw} }), AuthResult::Ok))
	{
		return;
	}

	nlohmann::json listResp = SendJsonAndPrint(socket, clientNo, PacketId::C2S_CharacterList, nlohmann::json::object());
	auto chars = listResp.find("characters");
	if (!IsOk(listResp) || chars == listResp.end() || !chars->is_array() || chars->empty())
	{
		spdlog::error("[client {}] FAIL need at least 1 character", clientNo);
		return;
	}
	const uint64_t characterId = (*chars)[0].value("characterId", uint64_t{ 0 });

	// RoomResult와 AuthResult는 0, 1 번호가 같아서 Expect를 그대로 쓴다
	Expect(clientNo, "room list before world", SendJsonAndPrint(socket, clientNo, PacketId::C2S_RoomList, nlohmann::json::object()), AuthResult::InvalidRequest);
	Expect(clientNo, "select world 1", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectWorld, { {"worldId", 1} }), AuthResult::Ok);
	Expect(clientNo, "create before character select", SendJsonAndPrint(socket, clientNo, PacketId::C2S_CreateRoom, { {"title", "카멘 4관"} }), AuthResult::InvalidRequest);
	Expect(clientNo, "select character", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectCharacter, { {"characterId", characterId} }), AuthResult::Ok);

	Expect(clientNo, "create missing title", SendJsonAndPrint(socket, clientNo, PacketId::C2S_CreateRoom, nlohmann::json::object()), AuthResult::InvalidRequest);
	Expect(clientNo, "create empty title", SendJsonAndPrint(socket, clientNo, PacketId::C2S_CreateRoom, { {"title", ""} }), AuthResult::InvalidRequest);
	Expect(clientNo, "create 65-byte title", SendJsonAndPrint(socket, clientNo, PacketId::C2S_CreateRoom, { {"title", std::string(65, 'a')} }), AuthResult::InvalidRequest);
	Expect(clientNo, "create 64-byte title", SendJsonAndPrint(socket, clientNo, PacketId::C2S_CreateRoom, { {"title", std::string(64, 'a')} }), AuthResult::Ok);
	Expect(clientNo, "create again while in room", SendJsonAndPrint(socket, clientNo, PacketId::C2S_CreateRoom, { {"title", "카멘 4관"} }), AuthResult::InvalidRequest);

	nlohmann::json roomList = SendJsonAndPrint(socket, clientNo, PacketId::C2S_RoomList, nlohmann::json::object());
	if (!Expect(clientNo, "room list", roomList, AuthResult::Ok))
	{
		return;
	}
	auto rooms = roomList.find("rooms");
	const size_t count = (rooms != roomList.end() && rooms->is_array()) ? rooms->size() : 0;
	if (count == 1 && (*rooms)[0].value("memberCount", 0) == 1 && !(*rooms)[0].value("hostName", std::string{}).empty())
	{
		spdlog::info("[client {}] PASS room list has exactly my room (host={})", clientNo, (*rooms)[0].value("hostName", std::string{}));
	}
	else
	{
		spdlog::error("[client {}] FAIL room list count={} (expected 1 room with 1 member and a host name)", clientNo, count);
	}
}

// ===== 5-C party: 한 프로세스에서 연결 여러 개 (브로드캐스트가 상대 연결로 오는지 본다) =====

struct Player
{
	std::string name; // A~E (로그용)
	asio::ip::tcp::socket socket;
};

int g_partyFail = 0;

void Check(bool ok, const std::string& step)
{
	if (ok)
	{
		spdlog::info("[party] PASS {}", step);
	}
	else
	{
		spdlog::error("[party] FAIL {}", step);
		++g_partyFail;
	}
}

// ms 안에 패킷이 오면 받고, 안 오면 nullopt (오지 않는 브로드캐스트를 기다리다 영원히 막히지 않게)
std::optional<std::pair<uint16_t, nlohmann::json>> RecvWithin(Player& p, int ms)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (p.socket.available() < kHeaderSize)
	{
		if (std::chrono::steady_clock::now() >= deadline)
		{
			return std::nullopt;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}

	auto [id, body] = RecvPacket(p.socket);
	nlohmann::json j = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
	spdlog::info("[party] {} recv id={} body={}", p.name, id, j.is_discarded() ? "<invalid>" : j.dump());
	return std::make_pair(id, std::move(j));
}

// 요청 하나 보내고 respId 응답을 받는다. 다른 패킷이 먼저 오거나 안 오면 discarded
nlohmann::json Request(Player& p, PacketId id, const nlohmann::json& req, PacketId respId)
{
	auto packet = MakePacket(id, req.dump());
	asio::write(p.socket, asio::buffer(packet));
	spdlog::info("[party] {} sent id={} body={}", p.name, static_cast<uint16_t>(id), req.dump());

	auto resp = RecvWithin(p, 2000);
	if (!resp || resp->first != static_cast<uint16_t>(respId))
	{
		spdlog::error("[party] {} expected id={} but got {}", p.name, static_cast<uint16_t>(respId),
			resp ? std::to_string(resp->first) : std::string("nothing"));
		return nlohmann::json(nlohmann::json::value_t::discarded);
	}
	return resp->second;
}

int MemberCount(const nlohmann::json& j)
{
	if (j.is_discarded() || !j.contains("room") || !j["room"].contains("members") || !j["room"]["members"].is_array())
	{
		return -1;
	}
	return static_cast<int>(j["room"]["members"].size());
}

// 서버가 먼저 보내는 패킷(RoomUpdate/RoomClosed)을 기다린다. members >= 0이면 인원도 확인
void ExpectPush(Player& p, PacketId id, int members, const std::string& step)
{
	auto pkt = RecvWithin(p, 2000);
	bool ok = pkt && pkt->first == static_cast<uint16_t>(id);
	if (ok && members >= 0)
	{
		ok = MemberCount(pkt->second) == members;
	}
	Check(ok, p.name + " " + step);
}

// 아무 패킷도 오지 않아야 한다
void ExpectNothing(Player& p, const std::string& step)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	Check(p.socket.available() == 0, p.name + " " + step);
}

void ExpectResult(Player& p, const nlohmann::json& resp, int expected, const std::string& step)
{
	const int got = ResultOf(resp);
	Check(got == expected, p.name + " " + step + " (expected " + std::to_string(expected) + ", got " + std::to_string(got) + ")");
}

// 가입(이미 있으면 IdTaken이어도 계속) → 로그인 → 월드 1 → 첫 캐릭터 선택
bool SetupPlayer(Player& p, const std::string& id, const std::string& pw, uint64_t* outCharacterId = nullptr)
{
	Request(p, PacketId::C2S_Register, { {"id", id}, {"password", pw} }, PacketId::S2C_RegisterResult);
	if (!IsOk(Request(p, PacketId::C2S_Login, { {"id", id}, {"password", pw} }, PacketId::S2C_LoginResult)))
	{
		return false;
	}
	if (!IsOk(Request(p, PacketId::C2S_SelectWorld, { {"worldId", 1} }, PacketId::S2C_SelectWorldResult)))
	{
		return false;
	}

	nlohmann::json list = Request(p, PacketId::C2S_CharacterList, nlohmann::json::object(), PacketId::S2C_CharacterListResult);
	if (!IsOk(list) || !list.contains("characters") || list["characters"].empty())
	{
		return false;
	}
	const uint64_t characterId = list["characters"][0].value("characterId", uint64_t{ 0 });
	if (outCharacterId)
	{
		*outCharacterId = characterId;
	}
	return IsOk(Request(p, PacketId::C2S_SelectCharacter, { {"characterId", characterId} }, PacketId::S2C_SelectCharacterResult));
}

// 입장 신청 → 방장이 목록에서 보고 수락 → 신청자가 받은 최종 결과. 신청이 접수되지 않으면(13이 아니면) 그 응답을 그대로 돌려준다.
// 기존 멤버는 RoomUpdate를 두 번 받는다: 신청(인원 그대로), 입장(인원 +1). 방장의 것은 앞의 하나만 여기서 읽는다
nlohmann::json JoinApproved(Player& p, Player& host, uint64_t roomId)
{
	nlohmann::json resp = Request(p, PacketId::C2S_JoinRoom, { {"roomId", roomId} }, PacketId::S2C_JoinRoomResult);
	if (ResultOf(resp) != static_cast<int>(RoomResult::JoinPending))
	{
		return resp;
	}

	const nlohmann::json none(nlohmann::json::value_t::discarded);
	uint64_t characterId = 0;
	while (characterId == 0)
	{
		auto pkt = RecvWithin(host, 2000);
		if (!pkt)
		{
			return none;
		}
		if (pkt->first == static_cast<uint16_t>(PacketId::S2C_RoomUpdate) && !pkt->second["room"]["joinRequests"].empty())
		{
			characterId = pkt->second["room"]["joinRequests"].back().value("characterId", uint64_t{ 0 });
		}
	}
	if (!IsOk(Request(host, PacketId::C2S_AnswerJoinRequest, { {"characterId", characterId}, {"accept", true} }, PacketId::S2C_AnswerJoinResult)))
	{
		return none;
	}
	auto joined = RecvWithin(p, 2000);
	return joined && joined->first == static_cast<uint16_t>(PacketId::S2C_JoinRoomResult) ? joined->second : none;
}

void RunParty(const std::string& idPrefix, const std::string& pw)
{
	asio::io_context io;
	asio::ip::tcp::resolver resolver(io);
	const auto endpoints = resolver.resolve("127.0.0.1", "7777");

	// Player 주소가 바뀌지 않게 unique_ptr로 들고 있는다 (참조 A~E를 계속 쓴다)
	std::vector<std::unique_ptr<Player>> players;
	for (const char* name : { "A", "B", "C", "D", "E" })
	{
		auto p = std::make_unique<Player>(Player{ name, asio::ip::tcp::socket(io) });
		asio::connect(p->socket, endpoints);
		if (!SetupPlayer(*p, idPrefix + name, pw))
		{
			spdlog::error("[party] setup {} failed, stop", name);
			return;
		}
		players.push_back(std::move(p));
	}
	Player& A = *players[0];
	Player& B = *players[1];
	Player& C = *players[2];
	Player& D = *players[3];
	Player& E = *players[4];

	using enum PacketId;

	// 1) A 생성, B·C·D 입장 → 들어온 본인은 Result, 기존 멤버는 RoomUpdate
	nlohmann::json created = Request(A, C2S_CreateRoom, { {"title", "카멘 파티"} }, S2C_CreateRoomResult);
	ExpectResult(A, created, 0, "create room");
	if (!IsOk(created))
	{
		return;
	}
	const uint64_t roomId = created["room"].value("roomId", uint64_t{ 0 });

	nlohmann::json joined = JoinApproved(B, A, roomId);
	Check(IsOk(joined) && MemberCount(joined) == 2, "B join -> result with 2 members");
	ExpectPush(A, S2C_RoomUpdate, 2, "gets RoomUpdate (2)");
	ExpectNothing(B, "gets no RoomUpdate for own join");

	joined = JoinApproved(C, A, roomId);
	Check(IsOk(joined) && MemberCount(joined) == 3, "C join -> result with 3 members");
	ExpectPush(A, S2C_RoomUpdate, 3, "gets RoomUpdate (3)");
	ExpectPush(B, S2C_RoomUpdate, 2, "sees C's request (still 2)");
	ExpectPush(B, S2C_RoomUpdate, 3, "gets RoomUpdate (3)");

	joined = JoinApproved(D, A, roomId);
	Check(IsOk(joined) && MemberCount(joined) == 4, "D join -> result with 4 members");
	ExpectPush(A, S2C_RoomUpdate, 4, "gets RoomUpdate (4)");
	ExpectPush(B, S2C_RoomUpdate, 3, "sees D's request (still 3)");
	ExpectPush(B, S2C_RoomUpdate, 4, "gets RoomUpdate (4)");
	ExpectPush(C, S2C_RoomUpdate, 3, "sees D's request (still 3)");
	ExpectPush(C, S2C_RoomUpdate, 4, "gets RoomUpdate (4)");

	// 2) 꽉 참 / 없는 방 / 잘못된 타입. 실패는 다른 멤버에게 아무것도 안 간다
	ExpectResult(E, Request(E, C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), 11, "join full room -> RoomFull");
	ExpectResult(E, Request(E, C2S_JoinRoom, { {"roomId", 999999} }, S2C_JoinRoomResult), 10, "join missing room -> RoomNotFound");
	ExpectResult(E, Request(E, C2S_JoinRoom, { {"roomId", std::to_string(roomId)} }, S2C_JoinRoomResult), 1, "join roomId as string");
	ExpectNothing(A, "gets nothing from failed joins");

	// 3) 방 안에서는 생성·입장·캐릭터 변경 불가
	ExpectResult(B, Request(B, C2S_CreateRoom, { {"title", "다른 방"} }, S2C_CreateRoomResult), 1, "create while in room");
	ExpectResult(B, Request(B, C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), 1, "join while in room");
	ExpectResult(B, Request(B, C2S_SelectCharacter, { {"characterId", 1} }, S2C_SelectCharacterResult), 1, "select character while in room");

	// 4) D 퇴장 → 남은 A·B·C가 RoomUpdate(3). D는 다시 방을 만들고 나갈 수 있다 (roomId가 0으로 돌아왔는지)
	ExpectResult(D, Request(D, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 0, "leave");
	ExpectPush(A, S2C_RoomUpdate, 3, "gets RoomUpdate after D left (3)");
	ExpectPush(B, S2C_RoomUpdate, 3, "gets RoomUpdate after D left (3)");
	ExpectPush(C, S2C_RoomUpdate, 3, "gets RoomUpdate after D left (3)");
	ExpectResult(D, Request(D, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 1, "leave again (not in room)");
	ExpectResult(D, Request(D, C2S_CreateRoom, { {"title", "혼자 방"} }, S2C_CreateRoomResult), 0, "create after leaving");
	ExpectResult(D, Request(D, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 0, "host leaves empty room");

	// 5) C 연결 끊김 → A·B가 RoomUpdate(2)
	C.socket.close();
	ExpectPush(A, S2C_RoomUpdate, 2, "gets RoomUpdate after C disconnected (2)");
	ExpectPush(B, S2C_RoomUpdate, 2, "gets RoomUpdate after C disconnected (2)");

	// B가 방장인 RoomUpdate인가
	auto hostIs = [](const std::optional<std::pair<uint16_t, nlohmann::json>>& pkt, int members)
		{
			if (!pkt || pkt->first != static_cast<uint16_t>(S2C_RoomUpdate) || MemberCount(pkt->second) != members)
			{
				return false;
			}
			return pkt->second["room"]["members"][0].value("isHost", false);
		};
	// 목록에 이 방이 있는가 (다른 테스트의 방이 있을 수 있어 개수는 보지 않는다)
	auto listed = [&](Player& p, uint64_t id)
		{
			const nlohmann::json list = Request(p, C2S_RoomList, nlohmann::json::object(), S2C_RoomListResult);
			if (!IsOk(list))
			{
				return -1;
			}
			for (const auto& room : list["rooms"])
			{
				if (room.value("roomId", uint64_t{ 0 }) == id)
				{
					return 1;
				}
			}
			return 0;
		};

	// 6) 방장 A 퇴장 → 방은 남고 B가 방장을 넘겨받는다 (DESIGN 4-2 6단계). E가 같은 방에 들어온다
	ExpectResult(A, Request(A, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 0, "host leaves");
	Check(hostIs(RecvWithin(B, 2000), 1), "B gets RoomUpdate (1), now host");
	ExpectResult(E, JoinApproved(E, B, roomId), 0, "join B's room");
	ExpectPush(B, S2C_RoomUpdate, 2, "gets RoomUpdate (2)");

	// 7) 방은 목록에 남아 있다
	Check(listed(A, roomId) == 1, "A room list still has the room");

	// 8) 방장 B 연결 끊김 → E가 방장. 마지막 E가 나가면 방이 없어진다
	B.socket.close();
	Check(hostIs(RecvWithin(E, 2000), 1), "E gets RoomUpdate (1), now host after B disconnected");
	ExpectResult(E, Request(E, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 0, "last member leaves");
	Check(listed(E, roomId) == 0, "room gone after last member left");

	spdlog::info("[party] done: {} failed", g_partyFail);
}

// ===== 1차-a dedi: 데디 등록·하트비트 검사 =====

// 서버와 같은 config/local.json의 dedi.key. 값은 출력하지 않는다.
std::optional<std::string> LoadDediKeyForTest(const char* path)
{
	std::ifstream file(path);
	if (!file)
	{
		return std::nullopt;
	}

	nlohmann::json j = nlohmann::json::parse(file, nullptr, false);
	if (j.is_discarded() || !j.contains("dedi") || !j["dedi"].contains("key") || !j["dedi"]["key"].is_string())
	{
		return std::nullopt;
	}
	return j["dedi"]["key"].get<std::string>();
}

// ms 안에 서버가 연결을 끊으면 true. 그 사이 온 바이트가 있었으면 receivedData에 기록한다.
// available()은 끊김과 "아직 안 옴"을 구분 못 하므로 실제로 읽어서 eof를 본다.
bool ClosedWithin(Player& p, int ms, bool* receivedData = nullptr)
{
	if (receivedData)
	{
		*receivedData = false;
	}
	p.socket.non_blocking(true);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	uint8_t buf[256];
	bool closed = false;
	while (std::chrono::steady_clock::now() < deadline)
	{
		asio::error_code ec;
		const std::size_t n = p.socket.read_some(asio::buffer(buf), ec);
		if (n > 0 && receivedData)
		{
			*receivedData = true;
		}
		if (ec == asio::error::would_block || ec == asio::error::try_again)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			continue;
		}
		if (ec) // eof, connection_reset 등 = 서버가 끊음
		{
			closed = true;
			break;
		}
	}
	p.socket.non_blocking(false);
	return closed;
}

Player ConnectDedi(asio::io_context& io, const std::string& name)
{
	Player p{ name, asio::ip::tcp::socket(io) };
	asio::ip::tcp::resolver resolver(io);
	asio::connect(p.socket, resolver.resolve("127.0.0.1", "7777"));
	return p;
}

// ip는 숫자 대신 localhost (공개 레포에 IP를 남기지 않는다. 서버는 형식을 검사하지 않음)
nlohmann::json MakeDediRegister(const std::string& key, const std::string& role = "raid")
{
	return { {"instanceId", "dummy-dedi"}, {"role", role}, {"ip", "localhost"}, {"port", 7778}, {"build", "dev"}, {"key", key} };
}

// 응답을 기다리지 않고 보내기만 (Status는 응답이 없고, 거절은 응답 대신 끊김)
void SendOnly(Player& p, PacketId id, const nlohmann::json& j)
{
	auto packet = MakePacket(id, j.dump());
	asio::write(p.socket, asio::buffer(packet));
	spdlog::info("[dedi] {} sent id={}", p.name, static_cast<uint16_t>(id)); // 본문엔 키가 있을 수 있어 찍지 않는다
}

void RunDedi()
{
	auto key = LoadDediKeyForTest("config/local.json");
	if (!key)
	{
		spdlog::error("[dedi] config/local.json에 dedi.key 없음 (MatchServer 폴더에서 실행)");
		++g_partyFail;
		return;
	}

	asio::io_context io;

	// 1) 등록 → Ack
	Player d = ConnectDedi(io, "dedi");
	SendOnly(d, PacketId::D2S_Register, MakeDediRegister(*key));
	auto ack = RecvWithin(d, 2000);
	Check(ack && ack->first == static_cast<uint16_t>(PacketId::S2D_RegisterAck) && ack->second.value("serverId", 0) > 0,
		"1 register -> ack serverId");

	// 2) 2초마다 Status 6번 = 12초. 하트비트(6초)도, 로그인 타임아웃(10초)도 안 걸려야 한다
	bool alive = true;
	auto lastStatusAt = std::chrono::steady_clock::now();
	for (int i = 0; i < 6 && alive; ++i)
	{
		SendOnly(d, PacketId::D2S_Status, { {"state", 0}, {"players", 0} });
		lastStatusAt = std::chrono::steady_clock::now();
		alive = !ClosedWithin(d, 2000);
	}
	Check(alive, "2 status every 2s for 12s -> still connected");

	// 3) Status를 멈추면 마지막 Status 기준 6~7초 안에 끊겨야 한다 (너무 빨리 끊어도 실패)
	//    기준은 "멈춘 시각"이 아니라 "마지막으로 보낸 시각" (서버의 lastStatusAt과 같은 기준)
	const bool kicked = ClosedWithin(d, 7000);
	const double sec = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - lastStatusAt).count() / 1000.0;
	Check(kicked && sec >= 5.5, "3 status stopped -> kicked after " + std::to_string(sec) + "s");

	// 4) 틀린 키 → 응답 없이 끊김
	Player wrongKey = ConnectDedi(io, "wrongKey");
	SendOnly(wrongKey, PacketId::D2S_Register, MakeDediRegister(*key + "x"));
	bool gotData = false;
	Check(ClosedWithin(wrongKey, 1000, &gotData) && !gotData, "4 wrong key -> disconnected without response");

	// 5) 등록 없이 Status → 응답 없이 끊김
	Player noReg = ConnectDedi(io, "noReg");
	SendOnly(noReg, PacketId::D2S_Status, { {"state", 0}, {"players", 0} });
	Check(ClosedWithin(noReg, 1000, &gotData) && !gotData, "5 status without register -> disconnected");

	// 6) 등록한 데디가 플레이어 패킷(C2S_Login) → 끊김
	Player asPlayer = ConnectDedi(io, "asPlayer");
	SendOnly(asPlayer, PacketId::D2S_Register, MakeDediRegister(*key));
	auto ack6 = RecvWithin(asPlayer, 2000);
	const bool reg6 = ack6 && ack6->first == static_cast<uint16_t>(PacketId::S2D_RegisterAck);
	if (reg6)
	{
		SendOnly(asPlayer, PacketId::C2S_Login, { {"id", "x"}, {"password", "x"} });
	}
	Check(reg6 && ClosedWithin(asPlayer, 1000, &gotData) && !gotData, "6 dedi sends C2S_Login -> disconnected");

	// 7) 같은 연결에서 두 번 등록 → 끊김
	Player twice = ConnectDedi(io, "twice");
	SendOnly(twice, PacketId::D2S_Register, MakeDediRegister(*key));
	auto ack7 = RecvWithin(twice, 2000);
	const bool reg7 = ack7 && ack7->first == static_cast<uint16_t>(PacketId::S2D_RegisterAck);
	if (reg7)
	{
		SendOnly(twice, PacketId::D2S_Register, MakeDediRegister(*key));
	}
	Check(reg7 && ClosedWithin(twice, 1000, &gotData) && !gotData, "7 register twice -> disconnected");

	spdlog::info("[dedi] done: {} failed", g_partyFail);
}

// ===== 1차-b raid: StartRaid → Allocate → Ack → Travel → InGame, 실패 경로 =====

using Packets = std::vector<std::pair<uint16_t, nlohmann::json>>;

// quietMs 동안 아무것도 안 올 때까지 받는다 (순서가 정해지지 않은 푸시 여러 개를 모을 때)
Packets Drain(Player& p, int quietMs = 300)
{
	Packets out;
	while (auto pkt = RecvWithin(p, quietMs))
	{
		out.push_back(std::move(*pkt));
	}
	return out;
}

const nlohmann::json* FindPacket(const Packets& packets, PacketId id)
{
	for (const auto& [pid, j] : packets)
	{
		if (pid == static_cast<uint16_t>(id))
		{
			return &j;
		}
	}
	return nullptr;
}

// RoomUpdate들 중 마지막 방 state (없으면 -1)
int LastRoomState(const Packets& packets)
{
	int state = -1;
	for (const auto& [pid, j] : packets)
	{
		if (pid == static_cast<uint16_t>(PacketId::S2C_RoomUpdate) && j.contains("room"))
		{
			state = j["room"].value("state", -1);
		}
	}
	return state;
}

int CancelReasonOf(const Packets& packets)
{
	const nlohmann::json* j = FindPacket(packets, PacketId::S2C_StartCancelled);
	return j ? j->value("reason", -1) : -1;
}

void SendNoReply(Player& p, PacketId id, const nlohmann::json& j)
{
	auto packet = MakePacket(id, j.dump());
	asio::write(p.socket, asio::buffer(packet));
	spdlog::info("[raid] {} sent id={}", p.name, static_cast<uint16_t>(id)); // 티켓·키가 있을 수 있어 본문은 안 찍는다
}

bool IsHexTicket(const nlohmann::json& v)
{
	if (!v.is_string() || v.get_ref<const std::string&>().size() != 32)
	{
		return false;
	}
	for (char c : v.get_ref<const std::string&>())
	{
		if (!std::isxdigit(static_cast<unsigned char>(c)))
		{
			return false;
		}
	}
	return true;
}

std::optional<Player> RegisterTestDedi(asio::io_context& io, const std::string& name, const std::string& key, const std::string& role = "raid")
{
	Player d = ConnectDedi(io, name);
	SendOnly(d, PacketId::D2S_Register, MakeDediRegister(key, role));
	auto ack = RecvWithin(d, 2000);
	if (!ack || ack->first != static_cast<uint16_t>(PacketId::S2D_RegisterAck))
	{
		return std::nullopt;
	}
	return d;
}

void DediStatus(Player& d, DediState state, int players = 0)
{
	SendOnly(d, PacketId::D2S_Status, { {"state", static_cast<int>(state)}, {"players", players} });
}

// ===== 입장 요청 (DESIGN 4-7): 신청 → 방 전원이 목록을 봄 → 방장이 수락·거절 =====

// 마지막 RoomUpdate의 joinRequests에 있는 characterId들. RoomUpdate가 없으면 nullopt
std::optional<std::vector<uint64_t>> LastJoinRequests(const Packets& packets)
{
	std::optional<std::vector<uint64_t>> result;
	for (const auto& [id, j] : packets)
	{
		if (id != static_cast<uint16_t>(PacketId::S2C_RoomUpdate) || !j.contains("room") || !j["room"].contains("joinRequests"))
		{
			continue;
		}
		result.emplace();
		for (const auto& request : j["room"]["joinRequests"])
		{
			result->push_back(request.value("characterId", uint64_t{ 0 }));
		}
	}
	return result;
}

void RunJoin(const std::string& idPrefix, const std::string& pw)
{
	asio::io_context io;
	asio::ip::tcp::resolver resolver(io);
	const auto endpoints = resolver.resolve("127.0.0.1", "7777");

	std::vector<std::unique_ptr<Player>> players;
	uint64_t cids[7] = {};
	const char* names[] = { "A", "B", "C", "D", "E", "F", "G" };
	for (int i = 0; i < 7; ++i)
	{
		auto p = std::make_unique<Player>(Player{ names[i], asio::ip::tcp::socket(io) });
		asio::connect(p->socket, endpoints);
		if (!SetupPlayer(*p, idPrefix + names[i], pw, &cids[i]))
		{
			spdlog::error("[party] setup {} failed, stop", names[i]);
			++g_partyFail;
			return;
		}
		players.push_back(std::move(p));
	}
	Player& A = *players[0];
	Player& B = *players[1];
	Player& C = *players[2];
	Player& D = *players[3];
	Player& E = *players[4];
	Player& F = *players[5];
	Player& G = *players[6];

	using enum PacketId;
	using Ids = std::vector<uint64_t>;

	auto create = [&](Player& p) -> uint64_t
		{
			const nlohmann::json res = Request(p, C2S_CreateRoom, { {"title", "join test"} }, S2C_CreateRoomResult);
			return IsOk(res) ? res["room"].value("roomId", uint64_t{ 0 }) : 0;
		};
	auto join = [&](Player& p, uint64_t roomId) { return Request(p, C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult); };
	auto answer = [&](Player& p, uint64_t cid, bool accept) { return Request(p, C2S_AnswerJoinRequest, { {"characterId", cid}, {"accept", accept} }, S2C_AnswerJoinResult); };
	auto cancel = [&](Player& p, uint64_t roomId) { return Request(p, C2S_CancelJoinRequest, { {"roomId", roomId} }, S2C_CancelJoinResult); };
	auto sees = [&](Player& p, const Ids& want, const std::string& step) { Check(LastJoinRequests(Drain(p, 200)) == want, p.name + " " + step); };
	// 신청자에게 온 결과(45)와 그 방 번호
	auto gotResult = [&](Player& p, int result, uint64_t roomId, const std::string& step)
		{
			auto pkt = RecvWithin(p, 2000);
			Check(pkt && pkt->first == static_cast<uint16_t>(S2C_JoinRoomResult) && ResultOf(pkt->second) == result
				&& pkt->second.value("roomId", uint64_t{ 0 }) == roomId, p.name + " " + step);
		};

	const uint64_t roomA = create(A);
	const uint64_t roomD = create(D);
	const uint64_t roomE = create(E);
	const uint64_t roomF = create(F);
	Check(roomA && roomD && roomE && roomF, "0 A, D, E, F create rooms");
	Check(IsOk(JoinApproved(B, A, roomA)), "0 B joins A's room");
	Drain(A, 200);

	// 1) 신청은 방 전원이 본다. 신청자는 방에 들어가지 않았다
	const nlohmann::json pending = join(C, roomA);
	ExpectResult(C, pending, 13, "1 request -> JoinPending");
	Check(pending.value("roomId", uint64_t{ 0 }) == roomA && !pending.contains("room"), "1 pending has roomId, no room");
	sees(A, { cids[2] }, "1 host sees C's request");
	sees(B, { cids[2] }, "1 member sees C's request");
	ExpectResult(C, join(C, roomA), 13, "1 request again -> still JoinPending");
	ExpectNothing(A, "1 duplicate request is not broadcast");

	// 2) 방장이 아니면 답할 수 없다. 잘못된 필드·없는 신청
	ExpectResult(B, answer(B, cids[2], true), 1, "2 member (not host) accepts -> InvalidRequest");
	ExpectResult(C, answer(C, cids[2], true), 1, "2 applicant accepts itself -> InvalidRequest");
	ExpectResult(A, Request(A, C2S_AnswerJoinRequest, { {"characterId", cids[2]}, {"accept", 1} }, S2C_AnswerJoinResult), 1, "2 accept as number -> InvalidRequest");
	ExpectResult(A, answer(A, 999999, true), 16, "2 unknown character -> JoinRequestNotFound");
	ExpectNothing(C, "2 C gets nothing");

	// 3) 거절
	ExpectResult(A, answer(A, cids[2], false), 0, "3 host rejects");
	gotResult(C, 14, roomA, "3 gets JoinRejected");
	sees(A, {}, "3 list empty");
	sees(B, {}, "3 list empty");

	// 4) 동시 신청 3개까지, 취소하면 다시 가능
	ExpectResult(C, join(C, roomA), 13, "4 request room A");
	ExpectResult(C, join(C, roomD), 13, "4 request room D");
	ExpectResult(C, join(C, roomE), 13, "4 request room E");
	ExpectResult(C, join(C, roomF), 15, "4 fourth request -> TooManyJoinRequests");
	ExpectNothing(F, "4 F gets nothing");
	sees(E, { cids[2] }, "4 sees C's request");
	ExpectResult(C, cancel(C, roomE), 0, "4 cancel room E");
	sees(E, {}, "4 list empty after cancel");
	ExpectResult(C, cancel(C, roomE), 16, "4 cancel again -> JoinRequestNotFound");
	ExpectResult(E, answer(E, cids[2], true), 16, "4 accept after cancel -> JoinRequestNotFound");
	ExpectResult(C, join(C, roomF), 13, "4 request room F after cancel");
	Drain(A, 200);
	Drain(B, 200);
	sees(D, { cids[2] }, "4 sees C's request");
	sees(F, { cids[2] }, "4 sees C's request");

	// 5) 수락 → 입장, 다른 방에 한 신청은 사라진다
	ExpectResult(A, answer(A, cids[2], true), 0, "5 host accepts");
	{
		auto pkt = RecvWithin(C, 2000);
		Check(pkt && pkt->first == static_cast<uint16_t>(S2C_JoinRoomResult) && IsOk(pkt->second) && MemberCount(pkt->second) == 3, "5 C joined (3 members)");
	}
	ExpectPush(B, S2C_RoomUpdate, 3, "5 gets RoomUpdate (3)");
	Drain(A, 200);
	sees(D, {}, "5 C's request gone");
	sees(F, {}, "5 C's request gone");
	ExpectResult(D, answer(D, cids[2], true), 16, "5 D accepts C too late -> JoinRequestNotFound");

	// 6) 방장이 나가도 신청은 남고 새 방장이 답한다. 꽉 차면 나머지는 자동 거절
	ExpectResult(G, join(G, roomA), 13, "6 G requests room A");
	Drain(A, 200);
	Drain(B, 200);
	ExpectResult(A, Request(A, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 0, "6 host A leaves");
	sees(B, { cids[6] }, "6 new host still sees G's request");
	ExpectResult(B, answer(B, cids[6], true), 0, "6 new host accepts G");
	gotResult(G, 0, roomA, "6 joined");
	ExpectResult(E, Request(E, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 0, "6 E leaves own room");
	ExpectResult(A, join(A, roomA), 13, "6 A requests");
	ExpectResult(E, join(E, roomA), 13, "6 E requests");
	Drain(B, 200);
	ExpectResult(B, answer(B, cids[0], true), 0, "6 accept A -> room full");
	gotResult(A, 0, roomA, "6 joined");
	gotResult(E, 11, roomA, "6 auto rejected: RoomFull");
	sees(B, {}, "6 list empty when full");

	// 7) 방이 없어지면 자동 거절
	ExpectResult(E, join(E, roomD), 13, "7 E requests room D");
	Drain(D, 200);
	ExpectResult(D, Request(D, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult), 0, "7 D leaves, room gone");
	gotResult(E, 10, roomD, "7 auto rejected: RoomNotFound");

	// 8) 캐릭터를 다시 고르거나, 방을 만들거나, 끊기면 신청이 사라진다
	ExpectResult(E, join(E, roomF), 13, "8 E requests room F");
	sees(F, { cids[4] }, "8 sees E");
	ExpectResult(E, Request(E, C2S_SelectCharacter, { {"characterId", cids[4]} }, S2C_SelectCharacterResult), 0, "8 E selects character");
	sees(F, {}, "8 E's request gone after character select");
	ExpectResult(D, join(D, roomF), 13, "8 D requests room F");
	sees(F, { cids[3] }, "8 sees D");
	Check(create(D) != 0, "8 D creates a room");
	sees(F, {}, "8 D's request gone after creating a room");
	ExpectResult(E, join(E, roomF), 13, "8 E requests room F again");
	sees(F, { cids[4] }, "8 sees E again");
	E.socket.close();
	sees(F, {}, "8 E's request gone after disconnect");

	spdlog::info("[party] join done: {} failed", g_partyFail);
}

void RunRaid(const std::string& idPrefix, const std::string& pw)
{
	auto key = LoadDediKeyForTest("config/local.json");
	if (!key)
	{
		spdlog::error("[raid] config/local.json에 dedi.key 없음 (MatchServer 폴더에서 실행)");
		++g_partyFail;
		return;
	}

	asio::io_context io;
	asio::ip::tcp::resolver resolver(io);
	const auto endpoints = resolver.resolve("127.0.0.1", "7777");

	std::vector<std::unique_ptr<Player>> players;
	for (const char* name : { "A", "B", "C" })
	{
		auto p = std::make_unique<Player>(Player{ name, asio::ip::tcp::socket(io) });
		asio::connect(p->socket, endpoints);
		if (!SetupPlayer(*p, idPrefix + name, pw))
		{
			spdlog::error("[raid] setup {} failed, stop", name);
			++g_partyFail;
			return;
		}
		players.push_back(std::move(p));
	}
	Player& A = *players[0];
	Player& B = *players[1];
	Player& C = *players[2];

	using enum PacketId;

	nlohmann::json created = Request(A, C2S_CreateRoom, { {"title", "raid test"} }, S2C_CreateRoomResult);
	if (!IsOk(created))
	{
		Check(false, "A create room");
		return;
	}
	const uint64_t roomId = created["room"].value("roomId", uint64_t{ 0 });
	const uint64_t cidA = created["room"]["members"][0].value("characterId", uint64_t{ 0 });
	nlohmann::json joinedB = JoinApproved(B, A, roomId);
	Check(IsOk(joinedB), "B join");
	uint64_t cidB = 0;
	if (IsOk(joinedB))
	{
		for (const auto& m : joinedB["room"]["members"])
		{
			if (m.value("characterId", uint64_t{ 0 }) != cidA)
			{
				cidB = m.value("characterId", uint64_t{ 0 });
			}
		}
	}
	Drain(A);

	// 0) 데디 없음 / 방장 아님
	ExpectResult(A, Request(A, C2S_StartRaid, nlohmann::json::object(), S2C_StartRaidResult), 23, "start without dedi -> NoServerAvailable");
	ExpectResult(B, Request(B, C2S_StartRaid, nlohmann::json::object(), S2C_StartRaidResult), 20, "start by non-host -> NotHost");

	auto dediOpt = RegisterTestDedi(io, "dedi", *key);
	Check(dediOpt.has_value(), "dedi registered");
	if (!dediOpt)
	{
		return;
	}
	Player& d = *dediOpt;

	// 1) 성공 경로: Start → Allocate → Ack → Travel → InGame → (데디 Idle) Waiting
	{
		ExpectResult(A, Request(A, C2S_StartRaid, nlohmann::json::object(), S2C_StartRaidResult), 0, "1 start -> Ok");
		Check(LastRoomState(Drain(B)) == 2, "1 B RoomUpdate state Starting");

		auto alloc = RecvWithin(d, 2000);
		const bool allocOk = alloc && alloc->first == static_cast<uint16_t>(S2D_Allocate)
			&& alloc->second.value("matchId", uint64_t{ 0 }) > 0 && alloc->second["players"].size() == 2
			&& IsHexTicket(alloc->second["players"][0]["ticket"]) && IsHexTicket(alloc->second["players"][1]["ticket"])
			&& alloc->second.value("roomId", uint64_t{ 0 }) == roomId;
		Check(allocOk, "1 dedi gets Allocate (2 players, 32-hex tickets, roomId)");
		if (!allocOk)
		{
			return;
		}
		const uint64_t matchId = alloc->second["matchId"].get<uint64_t>();

		// 시작 중 다른 사람 입장 → RoomInGame
		ExpectResult(C, Request(C, C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), 12, "1 join starting room -> RoomInGame");

		SendNoReply(d, D2S_AllocateAck, { {"matchId", matchId}, {"ok", true} });
		const Packets a = Drain(A);
		const Packets b = Drain(B);
		const nlohmann::json* ta = FindPacket(a, S2C_TravelToRaid);
		const nlohmann::json* tb = FindPacket(b, S2C_TravelToRaid);
		// 각자 받은 티켓이 Allocate에서 "자기 characterId"에 붙은 티켓과 같아야 한다 (서로 바뀌면 실패).
		auto ticketOf = [&](uint64_t cid) -> nlohmann::json
			{
				for (const auto& pl : alloc->second["players"])
				{
					if (pl.value("characterId", uint64_t{ 0 }) == cid)
					{
						return pl["ticket"];
					}
				}
				return nullptr;
			};
		auto travelOk = [&](const nlohmann::json* t, uint64_t cid)
			{
				return t && cid != 0 && (*t)["ticket"] == ticketOf(cid)
					&& t->value("address", std::string{}) == "localhost:7778" && t->value("matchId", uint64_t{ 0 }) == matchId;
			};
		Check(travelOk(ta, cidA) && travelOk(tb, cidB) && (*ta)["ticket"] != (*tb)["ticket"],
			"1 Ack -> A/B Travel with own ticket (matched by characterId), address, matchId");

		DediStatus(d, DediState::InGame, 2);
		Check(LastRoomState(Drain(A)) == 3 && LastRoomState(Drain(B)) == 3, "1 dedi InGame -> room InGame");
		ExpectResult(C, Request(C, C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), 12, "1 join in-game room -> RoomInGame");

		DediStatus(d, DediState::Idle, 0);
		Check(LastRoomState(Drain(A)) == 0 && LastRoomState(Drain(B)) == 0, "1 dedi Idle -> room back to Waiting");
	}

	// 2) 데디 거절 (ok=false) → ServerFailed, 이어서 늦은 Ack는 무시
	{
		ExpectResult(A, Request(A, C2S_StartRaid, nlohmann::json::object(), S2C_StartRaidResult), 0, "2 start again -> Ok");
		Drain(B);
		auto alloc = RecvWithin(d, 2000);
		const uint64_t matchId = alloc ? alloc->second.value("matchId", uint64_t{ 0 }) : 0;
		Check(matchId > 0, "2 dedi gets Allocate");
		if (matchId == 0)
		{
			return;
		}
		SendNoReply(d, D2S_AllocateAck, { {"matchId", matchId}, {"ok", false} });
		const Packets a = Drain(A);
		const Packets b = Drain(B);
		Check(CancelReasonOf(a) == 2 && LastRoomState(a) == 0 && CancelReasonOf(b) == 2 && LastRoomState(b) == 0,
			"2 Ack ok=false -> StartCancelled(ServerFailed), Waiting");

		SendNoReply(d, D2S_AllocateAck, { {"matchId", matchId}, {"ok", true} });
		Check(Drain(A).empty() && Drain(B).empty(), "2 late Ack -> ignored (no packets)");
		DediStatus(d, DediState::Idle);
		bool gotData = false;
		// 스스로 거절한 데디에게는 S2D_Cancel도 가면 안 된다 (notifyDedi=false).
		Check(!ClosedWithin(d, 300, &gotData) && !gotData, "2 dedi still connected, got no Cancel");
	}

	// 3) 시작 중 멤버 퇴장 → 데디 Cancel, 남은 사람 StartCancelled(MemberLeft)
	{
		ExpectResult(A, Request(A, C2S_StartRaid, nlohmann::json::object(), S2C_StartRaidResult), 0, "3 start -> Ok");
		Drain(B);
		auto alloc = RecvWithin(d, 2000);
		const uint64_t matchId = alloc ? alloc->second.value("matchId", uint64_t{ 0 }) : 0;

		SendNoReply(B, C2S_LeaveRoom, nlohmann::json::object());
		const Packets b = Drain(B);
		const nlohmann::json* leaveRes = FindPacket(b, S2C_LeaveRoomResult);
		Check(leaveRes && IsOk(*leaveRes) && CancelReasonOf(b) == 1, "3 B leave -> StartCancelled(MemberLeft) + LeaveRoomResult(Ok)");
		auto cancel = RecvWithin(d, 1000);
		Check(cancel && cancel->first == static_cast<uint16_t>(S2D_Cancel) && cancel->second.value("matchId", uint64_t{ 0 }) == matchId,
			"3 dedi gets S2D_Cancel(matchId)");
		const Packets a = Drain(A);
		Check(CancelReasonOf(a) == 1 && LastRoomState(a) == 0, "3 A gets StartCancelled(MemberLeft), Waiting");

		DediStatus(d, DediState::Idle);
		Check(IsOk(JoinApproved(B, A, roomId)), "3 B rejoins waiting room");
		Drain(A);
	}

	// 4) Ack 5초 초과 → 데디 끊김 → StartCancelled(ServerFailed)
	{
		DediStatus(d, DediState::Idle);
		const auto start = std::chrono::steady_clock::now(); // 서버 startedAt과 같은 기준 (StartRaid 직전)
		ExpectResult(A, Request(A, C2S_StartRaid, nlohmann::json::object(), S2C_StartRaidResult), 0, "4 start -> Ok");
		auto alloc = RecvWithin(d, 2000);
		Check(alloc && alloc->first == static_cast<uint16_t>(S2D_Allocate), "4 dedi gets Allocate (will not Ack)");
		// 하트비트(6초)는 유지해서, 끊기는 이유가 Ack 초과(5초)뿐이게 한다.
		bool kicked = false;
		for (int i = 0; i < 5 && !kicked; ++i)
		{
			DediStatus(d, DediState::Idle);
			kicked = ClosedWithin(d, 1500);
		}
		const double sec = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() / 1000.0;
		Check(kicked && sec >= 4.5 && sec < 6.5, "4 no Ack (heartbeat kept) -> dedi kicked after " + std::to_string(sec) + "s");
		const Packets a = Drain(A, 500);
		Check(CancelReasonOf(a) == 2 && LastRoomState(a) == 0 && CancelReasonOf(Drain(B)) == 2, "4 -> StartCancelled(ServerFailed), Waiting");
	}

	// 5) 레이드 중 데디 연결만 끊김 → 30초 동안 방을 유지하고, 같은 instanceId로 돌아오면 이어서 진행
	const nlohmann::json none = nlohmann::json::object();
	const auto startToInGame = [&](Player& dedi, const std::string& step)
		{
			ExpectResult(A, Request(A, C2S_StartRaid, none, S2C_StartRaidResult), 0, step + " start -> Ok");
			Drain(B);
			auto alloc = RecvWithin(dedi, 2000);
			const uint64_t matchId = alloc ? alloc->second.value("matchId", uint64_t{ 0 }) : 0;
			SendNoReply(dedi, D2S_AllocateAck, { {"matchId", matchId}, {"ok", true} });
			DediStatus(dedi, DediState::InGame, 2);
			Check(LastRoomState(Drain(A)) == 3 && LastRoomState(Drain(B)) == 3, step + " room InGame before dedi loss");
		};
	{
		auto d2 = RegisterTestDedi(io, "dedi2", *key);
		Check(d2.has_value(), "5 dedi2 registered");
		if (!d2)
		{
			return;
		}
		startToInGame(*d2, "5");

		d2->socket.close();
		Check(Drain(A, 500).empty() && Drain(B).empty(), "5 dedi lost in game -> room is kept (no packet)");
		ExpectResult(A, Request(A, C2S_StartRaid, none, S2C_StartRaidResult), 22, "5 start while waiting for dedi -> AlreadyStarting");

		auto d3 = RegisterTestDedi(io, "dedi3", *key);
		Check(d3.has_value(), "5 dedi reconnects with same instanceId");
		if (!d3)
		{
			return;
		}
		DediStatus(*d3, DediState::InGame, 2);
		Drain(A);
		Drain(B);
		DediStatus(*d3, DediState::Idle); // 새 연결의 보고가 방에 반영되면 다시 이어진 것이다
		Check(LastRoomState(Drain(A)) == 0 && LastRoomState(Drain(B)) == 0, "5 raid end from reconnected dedi -> room Waiting");

		// 6) 30초 안에 돌아오지 않음 → 방 Waiting
		startToInGame(*d3, "6");
		const auto lostAt = std::chrono::steady_clock::now();
		d3->socket.close();
		const auto update = RecvWithin(A, 35000);
		const double sec = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - lostAt).count() / 1000.0;
		Check(update && LastRoomState({ *update }) == 0 && sec >= 29.0 && sec < 33.0, "6 dedi does not come back -> room Waiting after " + std::to_string(sec) + "s");
		const Packets b = Drain(B);
		Check(LastRoomState(b) == 0 && CancelReasonOf(b) == -1, "6 no StartCancelled");
		ExpectResult(A, Request(A, C2S_StartRaid, none, S2C_StartRaidResult), 23, "6 start after dedi gone -> NoServerAvailable");
	}

	spdlog::info("[raid] done: {} failed (arrival 70s timeout not covered)", g_partyFail);
}

// ===== 2차 town: EnterTown → ExpectPlayer → ExpectAck → TravelToTown, 실패 경로 =====

// RecvWithin과 같지만 본문을 찍지 않는다 (티켓이 들어 있다)
std::optional<std::pair<uint16_t, nlohmann::json>> RecvQuiet(Player& p, int ms)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (p.socket.available() < kHeaderSize)
	{
		if (std::chrono::steady_clock::now() >= deadline)
		{
			return std::nullopt;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}

	auto [id, body] = RecvPacket(p.socket);
	spdlog::info("[town] {} recv id={}", p.name, id);
	return std::make_pair(id, nlohmann::json::parse(body.begin(), body.end(), nullptr, false));
}

// 마을 입장 결과: TravelToTown이면 0 (outTravel에 본문), TownEnterFailed면 reason, 그 밖이나 안 오면 -1
int TownResultOf(Player& p, nlohmann::json* outTravel = nullptr)
{
	auto pkt = RecvQuiet(p, 2000);
	if (!pkt || pkt->second.is_discarded())
	{
		return -1;
	}
	if (pkt->first == static_cast<uint16_t>(PacketId::S2C_TravelToTown))
	{
		if (outTravel)
		{
			*outTravel = pkt->second;
		}
		return 0;
	}
	if (pkt->first == static_cast<uint16_t>(PacketId::S2C_TownEnterFailed))
	{
		return pkt->second.value("reason", -1);
	}
	return -1;
}

// 데디가 S2D_ExpectPlayer를 받았으면 본문, 아니면 nullopt
std::optional<nlohmann::json> RecvExpectPlayer(Player& dedi)
{
	auto pkt = RecvQuiet(dedi, 2000);
	if (!pkt || pkt->first != static_cast<uint16_t>(PacketId::S2D_ExpectPlayer) || pkt->second.is_discarded())
	{
		return std::nullopt;
	}
	return pkt->second;
}

void EnterTown(Player& p)
{
	SendNoReply(p, PacketId::C2S_EnterTown, nlohmann::json::object());
}

void TownAck(Player& dedi, uint64_t characterId, bool ok)
{
	SendOnly(dedi, PacketId::D2S_ExpectAck, { {"characterId", characterId}, {"ok", ok} });
}

// ExpectPlayer의 "pos"가 기대값과 같은가 (float 저장이라 0.01 오차 허용). want가 nullopt면 pos가 없어야 한다
bool ExpectPosIs(const nlohmann::json& expect, std::optional<std::array<double, 4>> want)
{
	auto it = expect.find("pos");
	if (!want)
	{
		return it == expect.end();
	}
	if (it == expect.end() || !it->is_object())
	{
		return false;
	}
	const char* keys[4] = { "x", "y", "z", "yaw" };
	for (int i = 0; i < 4; ++i)
	{
		auto f = it->find(keys[i]);
		if (f == it->end() || !f->is_number() || std::abs(f->get<double>() - (*want)[i]) > 0.01)
		{
			return false;
		}
	}
	return true;
}

void RunTown(const std::string& idPrefix, const std::string& pw)
{
	auto key = LoadDediKeyForTest("config/local.json");
	if (!key)
	{
		spdlog::error("[town] config/local.json에 dedi.key 없음 (MatchServer 폴더에서 실행)");
		++g_partyFail;
		return;
	}

	asio::io_context io;
	asio::ip::tcp::resolver resolver(io);
	const auto endpoints = resolver.resolve("127.0.0.1", "7777");

	// 마을 입장은 방 밖에서만 된다. 그래서 방은 만들지 않고, 선택한 캐릭터 ID를 직접 받아 둔다.
	std::vector<std::unique_ptr<Player>> players;
	uint64_t cids[3] = {};
	const char* names[] = { "A", "B", "C" };
	for (int i = 0; i < 3; ++i)
	{
		auto p = std::make_unique<Player>(Player{ names[i], asio::ip::tcp::socket(io) });
		asio::connect(p->socket, endpoints);
		if (!SetupPlayer(*p, idPrefix + names[i], pw, &cids[i]))
		{
			spdlog::error("[town] setup {} failed, stop", names[i]);
			++g_partyFail;
			return;
		}
		players.push_back(std::move(p));
	}
	Player& A = *players[0];
	Player& B = *players[1];
	Player& C = *players[2];

	using enum PacketId;

	// 1) 마을 데디 없음
	EnterTown(A);
	Check(TownResultOf(A) == static_cast<int>(TownEnterFailReason::NoServer), "1 no dedi -> NoServer");

	// 2) raid 데디만 있음 → FindTown은 town만 고른다
	{
		auto raidDedi = RegisterTestDedi(io, "raidDedi", *key, "raid");
		Check(raidDedi.has_value(), "2 raid dedi registered");
		EnterTown(A);
		Check(TownResultOf(A) == static_cast<int>(TownEnterFailReason::NoServer), "2 raid-only -> NoServer");
	} // 여기서 raid 데디 연결을 닫는다

	// 3) town 데디 등록
	auto townOpt = RegisterTestDedi(io, "town", *key, "town");
	Check(townOpt.has_value(), "3 town dedi registered");
	if (!townOpt)
	{
		return;
	}
	Player& T = *townOpt;
	DediStatus(T, DediState::Idle);

	// 4) A 입장 요청 → 데디가 먼저 ExpectPlayer를 받는다
	EnterTown(A);
	std::string ticketA;
	{
		auto expect = RecvExpectPlayer(T);
		bool ok = expect.has_value();
		if (ok)
		{
			const nlohmann::json& e = *expect;
			ok = IsHexTicket(e.value("ticket", nlohmann::json()))
				&& e.value("characterId", uint64_t{ 0 }) == cids[0]
				&& e.value("accountId", uint64_t{ 0 }) != 0
				&& e.contains("classId") && e["classId"].is_number()
				&& e.contains("name") && e["name"].is_string() && !e["name"].get_ref<const std::string&>().empty()
				&& e.value("expireSec", 0) == 30;
			if (ok)
			{
				ticketA = e["ticket"].get<std::string>();
			}
		}
		Check(ok, "4 town dedi gets ExpectPlayer (32-hex ticket, characterId, accountId, classId, name, expireSec 30)");
	}

	// 5) Ack 전에 다시 요청 → InvalidRequest, 데디에는 두 번째 ExpectPlayer가 오지 않는다
	EnterTown(A);
	Check(TownResultOf(A) == static_cast<int>(TownEnterFailReason::InvalidRequest), "5 enter again while pending -> InvalidRequest");
	ExpectNothing(T, "5 no second ExpectPlayer");

	// 6) Ack ok → A가 같은 티켓으로 TravelToTown
	TownAck(T, cids[0], true);
	{
		nlohmann::json travel;
		const bool ok = TownResultOf(A, &travel) == 0
			&& travel.value("ticket", std::string()) == ticketA
			&& !travel.value("address", std::string()).empty();
		Check(ok, "6 Ack ok -> A TravelToTown with same ticket and address");
	}

	// 7) 이동 중에는 캐릭터를 다시 고를 수 없다
	{
		const int got = ResultOf(Request(A, C2S_SelectCharacter, { {"characterId", cids[0]} }, S2C_SelectCharacterResult));
		Check(got > 0, "7 select character while TownPending -> rejected (got " + std::to_string(got) + ")");
	}

	// 8) Joined → Left 뒤에는 위치가 None이라 다시 들어갈 수 있다 (새 티켓)
	DediStatus(T, DediState::Idle, 1);
	SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[0]} });
	SendOnly(T, D2S_PlayerLeft, { {"characterId", cids[0]} });
	ExpectNothing(A, "8 A gets nothing on Joined/Left");
	EnterTown(A);
	{
		auto expect = RecvExpectPlayer(T);
		Check(expect && expect->value("characterId", uint64_t{ 0 }) == cids[0] && expect->value("ticket", std::string()) != ticketA,
			"8 after Left -> A can enter again with a new ticket");
		TownAck(T, cids[0], true);
		Check(TownResultOf(A) == 0, "8 A TravelToTown again");
	}

	// 8-1~8-4) 마을 위치 저장·전달 (DESIGN 4-4). A는 8에서 TravelToTown을 받은 상태 (TownPending)
	{
		const std::array<double, 4> posA{ 1234.5, -2345.25, 345.75, 90.0 };
		const std::array<double, 4> posInt{ 100.0, 200.0, 300.0, 0.0 };

		// 8-1) Left에 pos → 다시 입장하면 ExpectPlayer에 같은 pos (x, y, z, yaw가 섞이지 않았는지까지)
		DediStatus(T, DediState::Idle, 1);
		SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[0]} });
		SendOnly(T, D2S_PlayerLeft, { {"characterId", cids[0]},
			{"pos", { {"x", posA[0]}, {"y", posA[1]}, {"z", posA[2]}, {"yaw", posA[3]} }} });
		// 데디(T)와 클라(A)는 다른 연결이라 서버 처리 순서가 보장되지 않는다. Left가 먼저 처리되게 잠깐 기다린다 (8과 같음)
		ExpectNothing(A, "8-1 A gets nothing on Joined/Left");
		EnterTown(A);
		{
			auto expect = RecvExpectPlayer(T);
			Check(expect && ExpectPosIs(*expect, posA) && !expect->contains("raidReturn"),
				"8-1 Left with pos -> next ExpectPlayer has same pos (x,y,z,yaw), no raidReturn");
			TownAck(T, cids[0], true);
			Check(TownResultOf(A) == 0, "8-1 A TravelToTown");
		}

		// 8-2) 잘못된 pos (문자열, 범위 밖, 필드 누락) → 데디는 끊기지 않고 퇴장 처리, 위치는 이전 값 유지
		const nlohmann::json badPositions[] = {
			{ {"x", "a"}, {"y", 0}, {"z", 0}, {"yaw", 0} },
			{ {"x", 2000000.0}, {"y", 0}, {"z", 0}, {"yaw", 0} },
			{ {"x", 0}, {"y", 0}, {"z", 0} },
			nlohmann::json::array({ 1, 2, 3, 4 }),
		};
		int badIndex = 0;
		for (const nlohmann::json& bad : badPositions)
		{
			const std::string tag = "8-2." + std::to_string(++badIndex);
			DediStatus(T, DediState::Idle, 1);
			SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[0]} });
			SendOnly(T, D2S_PlayerLeft, { {"characterId", cids[0]}, {"pos", bad} });
			Check(!ClosedWithin(T, 300), tag + " bad pos -> town dedi not disconnected");
			EnterTown(A);
			auto expect = RecvExpectPlayer(T);
			Check(expect && ExpectPosIs(*expect, posA), tag + " bad pos dropped, left processed, previous pos kept");
			TownAck(T, cids[0], true);
			Check(TownResultOf(A) == 0, tag + " A TravelToTown");
		}

		// 8-3) 정수 좌표도 받는다 (언리얼 JSON은 100.0을 100으로 쓸 수 있다)
		DediStatus(T, DediState::Idle, 1);
		SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[0]} });
		SendOnly(T, D2S_PlayerLeft, { {"characterId", cids[0]},
			{"pos", { {"x", 100}, {"y", 200}, {"z", 300}, {"yaw", 0} }} });
		ExpectNothing(A, "8-3 A gets nothing on Joined/Left");
		EnterTown(A);
		{
			auto expect = RecvExpectPlayer(T);
			Check(expect && ExpectPosIs(*expect, posInt), "8-3 integer pos accepted");
			TownAck(T, cids[0], true);
			Check(TownResultOf(A) == 0, "8-3 A TravelToTown");
		}

		// 8-4) 위치 없이 Left → 저장 위치는 그대로 (pos 없는 Left는 위치를 지우지 않는다)
		DediStatus(T, DediState::Idle, 1);
		SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[0]} });
		SendOnly(T, D2S_PlayerLeft, { {"characterId", cids[0]} });
		ExpectNothing(A, "8-4 A gets nothing on Joined/Left");
		EnterTown(A);
		{
			auto expect = RecvExpectPlayer(T);
			Check(expect && ExpectPosIs(*expect, posInt), "8-4 Left without pos -> saved pos kept");
			TownAck(T, cids[0], true);
			Check(TownResultOf(A) == 0, "8-4 A TravelToTown (A stays TownPending for step 11)");
		}
		spdlog::info("[town] 8 position: characterId={} expected in DB (100, 200, 300, 0)", cids[0]);
	}

	// 8-5) 게임을 끈 경우: 클라 끊김 → S2D_Kick → 데디가 Left 대신 PlayerPos(107) → 다시 로그인하면 그 위치. C로 한다
	{
		const std::array<double, 4> posKick{ -11.5, 22.25, 33.75, -90.0 };
		const std::array<double, 4> posLive{ 7.5, 8.5, 9.5, 45.0 };

		DediStatus(T, DediState::Idle, 1);
		EnterTown(C);
		Check(RecvExpectPlayer(T).has_value(), "8-5 dedi gets ExpectPlayer for C");
		TownAck(T, cids[2], true);
		Check(TownResultOf(C) == 0, "8-5 C TravelToTown");
		SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[2]} });
		ExpectNothing(C, "8-5 C gets nothing on Joined");

		C.socket.close();
		auto kick = RecvWithin(T, 2000);
		Check(kick && kick->first == static_cast<uint16_t>(S2D_Kick), "8-5 C disconnected -> dedi gets Kick");
		SendOnly(T, D2S_PlayerPos, { {"characterId", cids[2]},
			{"pos", { {"x", posKick[0]}, {"y", posKick[1]}, {"z", posKick[2]}, {"yaw", posKick[3]} }} });
		Check(!ClosedWithin(T, 300), "8-5 PlayerPos -> town dedi not disconnected");

		C.socket = asio::ip::tcp::socket(io);
		asio::connect(C.socket, endpoints);
		Check(SetupPlayer(C, idPrefix + names[2], pw), "8-5 C logs in again");
		DediStatus(T, DediState::Idle, 1);
		EnterTown(C);
		{
			auto expect = RecvExpectPlayer(T);
			Check(expect && ExpectPosIs(*expect, posKick), "8-5 PlayerPos after Kick -> saved, relogin gets that pos");
			TownAck(T, cids[2], true);
			Check(TownResultOf(C) == 0, "8-5 C TravelToTown again");
		}

		// 8-6) PlayerPos는 마을 상태를 비우지 않는다 (늦게 온 107이 새 접속을 지우면 안 된다). 세션 캐시는 갱신된다
		SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[2]} });
		SendOnly(T, D2S_PlayerPos, { {"characterId", cids[2]},
			{"pos", { {"x", posLive[0]}, {"y", posLive[1]}, {"z", posLive[2]}, {"yaw", posLive[3]} }} });
		ExpectNothing(C, "8-6 C gets nothing on PlayerPos");
		EnterTown(C);
		Check(TownResultOf(C) == static_cast<int>(TownEnterFailReason::InvalidRequest), "8-6 PlayerPos does not clear town state");
		SendOnly(T, D2S_PlayerPos, { {"characterId", cids[2]}, {"pos", "bad"} });
		SendOnly(T, D2S_PlayerLeft, { {"characterId", cids[2]} });
		ExpectNothing(C, "8-6 C gets nothing on Left");
		DediStatus(T, DediState::Idle, 0);
		EnterTown(C);
		{
			auto expect = RecvExpectPlayer(T);
			Check(expect && ExpectPosIs(*expect, posLive), "8-6 PlayerPos updates cached pos, bad pos ignored");
			TownAck(T, cids[2], true);
			Check(TownResultOf(C) == 0, "8-6 C TravelToTown");
		}
		SendNoReply(C, C2S_TownEnterFailed, nlohmann::json::object()); // 11에서 C가 다시 요청할 수 있게 위치를 푼다
		ExpectNothing(C, "8-6 no reply to TownEnterFailed");
	}

	// 8-7) 파티 구분 (roomId): 입장 때 ExpectPlayer에, 마을에 있는 동안 바뀌면 RoomChanged(205)로. B로 한다
	{
		auto roomChanged = [&](uint64_t wantRoomId)
			{
				auto pkt = RecvWithin(T, 2000);
				return pkt && pkt->first == static_cast<uint16_t>(S2D_RoomChanged)
					&& pkt->second.value("characterId", uint64_t{ 0 }) == cids[1]
					&& pkt->second.value("roomId", UINT64_MAX) == wantRoomId;
			};
		auto createRoom = [&]() -> uint64_t
			{
				const nlohmann::json res = Request(B, C2S_CreateRoom, { {"title", "party id"} }, S2C_CreateRoomResult);
				return IsOk(res) ? res["room"].value("roomId", uint64_t{ 0 }) : 0;
			};

		DediStatus(T, DediState::Idle, 0);
		EnterTown(B);
		auto expect = RecvExpectPlayer(T);
		Check(expect && expect->value("roomId", UINT64_MAX) == 0, "8-7 B without room -> ExpectPlayer roomId 0");
		TownAck(T, cids[1], true);
		Check(TownResultOf(B) == 0, "8-7 B TravelToTown");

		uint64_t room = createRoom();
		Check(room != 0 && roomChanged(room), "8-7 create room while TownPending -> RoomChanged");
		Check(IsOk(Request(B, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult)) && roomChanged(0), "8-7 leave room -> RoomChanged 0");

		SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[1]} });
		ExpectNothing(B, "8-7 B gets nothing on Joined");
		const nlohmann::json made = Request(C, C2S_CreateRoom, { {"title", "party id C"} }, S2C_CreateRoomResult);
		const uint64_t roomC = IsOk(made) ? made["room"].value("roomId", uint64_t{ 0 }) : 0;
		ExpectNothing(T, "8-7 C (not in town) creates room -> dedi gets nothing");
		Check(IsOk(JoinApproved(B, C, roomC)) && roomChanged(roomC), "8-7 B joins C's room while InTown -> RoomChanged");
		Check(IsOk(Request(B, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult)) && roomChanged(0), "8-7 B leaves -> RoomChanged 0");
		Drain(C, 200); // B 입장·퇴장 RoomUpdate
		Check(IsOk(Request(C, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult)), "8-7 C leaves room");
		ExpectNothing(T, "8-7 C leaves room -> dedi gets nothing");

		SendOnly(T, D2S_PlayerLeft, { {"characterId", cids[1]} });
		ExpectNothing(B, "8-7 B gets nothing on Left");
	}

	// 8-8) 레이드: Allocate·재입장·마을 복귀에 같은 roomId, 복귀는 raidReturn (저장 위치가 있는 C도 pos 없이). B 방장, C 멤버
	{
		auto raidOpt = RegisterTestDedi(io, "raidDedi2", *key, "raid");
		Check(raidOpt.has_value(), "8-8 raid dedi registered");
		if (!raidOpt)
		{
			return;
		}
		Player& R = *raidOpt;
		auto inGame = [&](int players) // phase 0 = 정비소: 전투 중이 아니라 각자 나갈 수 있다
			{
				SendOnly(R, D2S_Status, { {"state", static_cast<int>(DediState::InGame)}, {"players", players}, {"phase", 0} });
				DediStatus(T, DediState::Idle, 0);
			};
		auto returnedToTown = [&](Player& p, uint64_t cid, uint64_t roomId, const std::string& tag)
			{
				SendNoReply(p, C2S_LeaveRaid, nlohmann::json::object());
				auto expect = RecvExpectPlayer(T);
				Check(expect && expect->value("characterId", uint64_t{ 0 }) == cid && expect->value("roomId", uint64_t{ 0 }) == roomId
					&& expect->value("raidReturn", false) && !expect->contains("pos"), tag + " LeaveRaid -> ExpectPlayer raidReturn + roomId, no pos");
				TownAck(T, cid, true);
				Check(FindPacket(Drain(p), S2C_TravelToTown) != nullptr, tag + " TravelToTown");
				SendOnly(T, D2S_PlayerJoined, { {"characterId", cid} });
				SendOnly(T, D2S_PlayerLeft, { {"characterId", cid} });
				Drain(p, 200);
			};

		DediStatus(R, DediState::Idle, 0);
		DediStatus(T, DediState::Idle, 0);
		const nlohmann::json made = Request(B, C2S_CreateRoom, { {"title", "party raid"} }, S2C_CreateRoomResult);
		const uint64_t roomId = IsOk(made) ? made["room"].value("roomId", uint64_t{ 0 }) : 0;
		Check(roomId != 0 && IsOk(JoinApproved(C, B, roomId)), "8-8 B, C in a room");
		ExpectResult(A, Request(A, C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), 13, "8-8 A requests to join");
		Drain(B);
		SendNoReply(B, C2S_StartRaid, nlohmann::json::object());
		auto rejected = RecvWithin(A, 2000);
		Check(rejected && rejected->first == static_cast<uint16_t>(S2C_JoinRoomResult) && ResultOf(rejected->second) == 12, "8-8 raid start -> A auto rejected: RoomInGame");
		auto alloc = RecvWithin(R, 2000);
		const bool allocOk = alloc && alloc->first == static_cast<uint16_t>(S2D_Allocate) && alloc->second.value("roomId", uint64_t{ 0 }) == roomId;
		Check(allocOk, "8-8 Allocate has roomId");
		if (!allocOk)
		{
			return;
		}
		SendNoReply(R, D2S_AllocateAck, { {"matchId", alloc->second["matchId"]}, {"ok", true} });
		Check(FindPacket(Drain(B), S2C_TravelToRaid) != nullptr, "8-8 B TravelToRaid");
		inGame(2);
		Drain(B);
		Drain(C);

		// B가 게임을 끔 → 다시 로그인 → 레이드 재입장 요청에 roomId
		B.socket.close();
		auto kick = RecvWithin(R, 2000);
		Check(kick && kick->first == static_cast<uint16_t>(S2D_Kick), "8-8 B disconnected in raid -> raid dedi gets Kick");
		B.socket = asio::ip::tcp::socket(io);
		asio::connect(B.socket, endpoints);
		inGame(1);
		Check(SetupPlayer(B, idPrefix + names[1], pw), "8-8 B logs in again");
		EnterTown(B);
		auto rejoin = RecvExpectPlayer(R);
		Check(rejoin && rejoin->value("characterId", uint64_t{ 0 }) == cids[1] && rejoin->value("roomId", uint64_t{ 0 }) == roomId, "8-8 raid rejoin ExpectPlayer has roomId");
		TownAck(R, cids[1], true);
		Check(FindPacket(Drain(B), S2C_TravelToRaid) != nullptr, "8-8 B TravelToRaid again");
		SendOnly(R, D2S_PlayerJoined, { {"characterId", cids[1]} });
		inGame(2);
		Drain(B);
		Drain(C);

		returnedToTown(C, cids[2], roomId, "8-8 C");
		inGame(1);
		returnedToTown(B, cids[1], roomId, "8-8 B");
		DediStatus(R, DediState::Idle, 0);
		Drain(B);
		Drain(C, 200);
		SendNoReply(B, C2S_LeaveRoom, nlohmann::json::object());
		SendNoReply(C, C2S_LeaveRoom, nlohmann::json::object());
		Drain(B);
		Drain(C);
		ExpectNothing(T, "8-8 leaving room outside town -> town dedi gets nothing");
	} // 여기서 raid 데디 연결을 닫는다

	// 9) 데디가 거절 → ServerFailed
	DediStatus(T, DediState::Idle, 0);
	EnterTown(B);
	Check(RecvExpectPlayer(T).has_value(), "9 dedi gets ExpectPlayer for B");
	TownAck(T, cids[1], false);
	Check(TownResultOf(B) == static_cast<int>(TownEnterFailReason::ServerFailed), "9 Ack ok=false -> B ServerFailed");

	// 10) 클라가 이동 실패를 보고하면 위치가 풀려 다시 요청할 수 있다
	EnterTown(B);
	Check(RecvExpectPlayer(T).has_value(), "10 dedi gets ExpectPlayer for B");
	TownAck(T, cids[1], true);
	Check(TownResultOf(B) == 0, "10 B TravelToTown");
	SendNoReply(B, C2S_TownEnterFailed, nlohmann::json::object());
	ExpectNothing(B, "10 no reply to TownEnterFailed");
	EnterTown(B);
	Check(RecvExpectPlayer(T).has_value(), "10 after travel failure report -> B can enter again");
	TownAck(T, cids[1], true);
	Check(TownResultOf(B) == 0, "10 B TravelToTown again");

	// 11) Ack를 안 보내면 (하트비트는 유지) 5초 뒤 데디가 끊기고, 이동 중이던 플레이어 전원 ServerFailed
	DediStatus(T, DediState::Idle, 0);
	EnterTown(C);
	Check(RecvExpectPlayer(T).has_value(), "11 dedi gets ExpectPlayer for C (will not Ack)");
	{
		const auto start = std::chrono::steady_clock::now();
		bool closed = false;
		for (int i = 0; i < 6 && !closed; ++i) // 1.5초씩 최대 9초, 그 사이 Status를 보내 하트비트 끊김과 구분한다
		{
			DediStatus(T, DediState::Idle, 0);
			closed = ClosedWithin(T, 1500);
		}
		const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		Check(closed && sec < 6.5, "11 no Ack (heartbeat kept) -> town dedi kicked after " + std::to_string(sec) + "s");
	}
	Check(TownResultOf(C) == static_cast<int>(TownEnterFailReason::ServerFailed), "11 C -> ServerFailed");
	Check(TownResultOf(A) == static_cast<int>(TownEnterFailReason::ServerFailed), "11 A (pending at that dedi) -> ServerFailed");
	Check(TownResultOf(B) == static_cast<int>(TownEnterFailReason::ServerFailed), "11 B (pending at that dedi) -> ServerFailed");

	// 12) 마을 데디가 없어진 뒤
	EnterTown(B);
	Check(TownResultOf(B) == static_cast<int>(TownEnterFailReason::NoServer), "12 after town dedi gone -> NoServer");

	spdlog::info("[town] done: {} failed (arrival 35s timeout not covered)", g_partyFail);
}

// DESIGN 4-3: worldId만 바꿔 등록해 본다. 거절이면 Ack 대신 끊김
bool RegisterWithWorld(asio::io_context& io, const std::string& name, const std::string& key, const std::string& role,
	const nlohmann::json& worldId, std::optional<Player>* outDedi = nullptr)
{
	Player d = ConnectDedi(io, name);
	nlohmann::json reg = MakeDediRegister(key, role);
	reg["worldId"] = worldId;
	SendOnly(d, PacketId::D2S_Register, reg);
	auto ack = RecvWithin(d, 2000);
	const bool registered = ack && ack->first == static_cast<uint16_t>(PacketId::S2D_RegisterAck);
	if (registered && outDedi)
	{
		outDedi->emplace(std::move(d));
	}
	return registered;
}

// DESIGN 4-3 월드 구분: 데디 worldId 등록 검사, 월드 전용 마을 데디로 입장, 월드 재선택
void RunWorlds(const std::string& idPrefix, const std::string& pw)
{
	auto key = LoadDediKeyForTest("config/local.json");
	if (!key)
	{
		spdlog::error("[worlds] config/local.json에 dedi.key 없음 (MatchServer 폴더에서 실행)");
		++g_partyFail;
		return;
	}

	asio::io_context io;
	asio::ip::tcp::resolver resolver(io);
	const auto endpoints = resolver.resolve("127.0.0.1", "7777");
	using enum PacketId;

	// 1) 등록 검사: 없는 월드, raid인데 0이 아님, 문자열, 음수 → 끊김
	Check(!RegisterWithWorld(io, "w99", *key, "town", 99), "1 town worldId 99 (no such world) -> rejected");
	Check(!RegisterWithWorld(io, "raidW1", *key, "raid", 1), "1 raid worldId 1 -> rejected (raid must be shared)");
	Check(!RegisterWithWorld(io, "wStr", *key, "town", "1"), "1 worldId as string -> rejected");
	Check(!RegisterWithWorld(io, "wNeg", *key, "town", -1), "1 worldId -1 -> rejected");
	Check(RegisterWithWorld(io, "raidW0", *key, "raid", 0), "1 raid worldId 0 -> registered");

	// 2) 월드 1 전용 마을 데디
	std::optional<Player> townOpt;
	Check(RegisterWithWorld(io, "townW1", *key, "town", 1, &townOpt), "2 town worldId 1 -> registered");
	if (!townOpt)
	{
		return;
	}
	Player& T = *townOpt;
	DediStatus(T, DediState::Idle);

	// 플레이어 A (월드 1, 캐릭터 선택까지)
	auto pA = std::make_unique<Player>(Player{ "A", asio::ip::tcp::socket(io) });
	asio::connect(pA->socket, endpoints);
	uint64_t cidA = 0;
	if (!SetupPlayer(*pA, idPrefix + "A", pw, &cidA))
	{
		spdlog::error("[worlds] setup A failed, stop");
		++g_partyFail;
		return;
	}
	Player& A = *pA;

	// 3) 월드 1 플레이어 → 월드 1 데디
	EnterTown(A);
	auto expect = RecvExpectPlayer(T);
	Check(expect && expect->value("characterId", uint64_t{ 0 }) == cidA, "3 world-1 player -> ExpectPlayer at world-1 dedi");
	TownAck(T, cidA, true);
	Check(TownResultOf(A) == 0, "3 A TravelToTown");

	// 4) 마을로 가는 중(TownPending)에는 월드를 다시 고를 수 없다
	Check(ResultOf(Request(A, C2S_SelectWorld, { {"worldId", 1} }, S2C_SelectWorldResult)) == static_cast<int>(AuthResult::InvalidRequest),
		"4 reselect world while TownPending -> InvalidRequest");

	// 5) Joined → Left로 위치가 None이면 다시 고를 수 있고, 캐릭터 선택은 비워진다
	SendOnly(T, D2S_PlayerJoined, { {"characterId", cidA} });
	SendOnly(T, D2S_PlayerLeft, { {"characterId", cidA} });
	ExpectNothing(A, "5 A gets nothing on Joined/Left");
	Check(IsOk(Request(A, C2S_SelectWorld, { {"worldId", 1} }, S2C_SelectWorldResult)), "5 reselect world after leaving town -> Ok");
	EnterTown(A);
	Check(TownResultOf(A) == static_cast<int>(TownEnterFailReason::InvalidRequest), "5 enter town right after reselect -> InvalidRequest (character cleared)");
	ExpectNothing(T, "5 dedi gets no ExpectPlayer");

	// 6) 방 안에서는 월드를 다시 고를 수 없다
	Check(IsOk(Request(A, C2S_SelectCharacter, { {"characterId", cidA} }, S2C_SelectCharacterResult)), "6 select character again");
	Check(IsOk(Request(A, C2S_CreateRoom, { {"title", "worlds test"} }, S2C_CreateRoomResult)), "6 create room");
	Check(ResultOf(Request(A, C2S_SelectWorld, { {"worldId", 1} }, S2C_SelectWorldResult)) == static_cast<int>(AuthResult::InvalidRequest),
		"6 reselect world in room -> InvalidRequest");

	// 7) 월드 2: 월드 1 전용 데디로는 가지 않고, 월드 2 데디가 생기면 그쪽으로 간다
	DediStatus(T, DediState::Idle); // 하트비트
	Check(IsOk(Request(A, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult)), "7 leave room");

	// 캐릭터는 월드마다 따로다: 처음 들어가기 전 0개, 처음 목록을 받을 때 4개 생성, 다시 받아도 그대로
	auto countOf = [&A](int worldId)
		{
			const nlohmann::json resp = Request(A, C2S_WorldList, nlohmann::json::object(), S2C_WorldList);
			if (IsOk(resp))
			{
				for (const auto& w : resp["worlds"])
				{
					if (w.value("worldId", 0) == worldId)
					{
						return w.value("characterCount", -1);
					}
				}
			}
			return -1;
		};
	auto idsOf = [&A]()
		{
			std::vector<uint64_t> ids;
			const nlohmann::json resp = Request(A, C2S_CharacterList, nlohmann::json::object(), S2C_CharacterListResult);
			if (IsOk(resp))
			{
				for (const auto& c : resp["characters"])
				{
					ids.push_back(c.value("characterId", uint64_t{ 0 }));
				}
			}
			return ids;
		};
	const std::vector<uint64_t> world1Ids = idsOf();
	Check(world1Ids.size() == 4, "7 world 1 has 4 characters");
	Check(countOf(1) == 4 && countOf(2) == 0, "7 world list count 4 / 0 before first enter (new account only)");
	Check(IsOk(Request(A, C2S_SelectWorld, { {"worldId", 2} }, S2C_SelectWorldResult)), "7 select world 2");
	const std::vector<uint64_t> world2Ids = idsOf();
	Check(world2Ids.size() == 4, "7 world 2 creates 4 characters");
	Check(std::none_of(world2Ids.begin(), world2Ids.end(),
		[&](uint64_t id) { return std::find(world1Ids.begin(), world1Ids.end(), id) != world1Ids.end(); }), "7 world 2 characters differ from world 1");
	Check(idsOf() == world2Ids, "7 world 2 list again -> same characters");
	Check(countOf(1) == 4 && countOf(2) == 4, "7 world list count 4 / 4 after first enter");
	Check(ResultOf(Request(A, C2S_SelectCharacter, { {"characterId", cidA} }, S2C_SelectCharacterResult)) == static_cast<int>(AuthResult::InvalidRequest),
		"7 world-1 character in world 2 -> InvalidRequest");
	if (world2Ids.empty())
	{
		return;
	}
	const uint64_t cidA2 = world2Ids.front();
	Check(IsOk(Request(A, C2S_SelectCharacter, { {"characterId", cidA2} }, S2C_SelectCharacterResult)), "7 select world-2 character");
	EnterTown(A);
	Check(TownResultOf(A) == static_cast<int>(TownEnterFailReason::NoServer), "7 only world-1 dedi -> NoServer");

	std::optional<Player> town2Opt;
	Check(RegisterWithWorld(io, "townW2", *key, "town", 2, &town2Opt), "7 town worldId 2 -> registered");
	if (!town2Opt)
	{
		return;
	}
	Player& T2 = *town2Opt;
	DediStatus(T2, DediState::Idle);
	EnterTown(A);
	auto expect2 = RecvExpectPlayer(T2);
	Check(expect2 && expect2->value("characterId", uint64_t{ 0 }) == cidA2, "7 world-2 player -> ExpectPlayer at world-2 dedi");
	TownAck(T2, cidA2, true);
	Check(TownResultOf(A) == 0, "7 A TravelToTown");
	ExpectNothing(T, "7 world-1 dedi gets nothing");

	spdlog::info("[worlds] done: {} failed", g_partyFail);
}

// ===== 방 제목 검색 (DESIGN 4-9): 검색어, 정렬, 개수·크기 제한 =====
void RunSearch(const std::string& idPrefix, const std::string& pw)
{
	asio::io_context io;
	asio::ip::tcp::resolver resolver(io);
	const auto endpoints = resolver.resolve("127.0.0.1", "7777");
	using enum PacketId;
	using Ids = std::vector<uint64_t>;

	constexpr int kPlayers = 52; // 목록 제한 50개보다 많게
	std::vector<std::unique_ptr<Player>> players;
	for (int i = 0; i < kPlayers; ++i)
	{
		auto p = std::make_unique<Player>(Player{ "P" + std::to_string(i), asio::ip::tcp::socket(io) });
		asio::connect(p->socket, endpoints);
		// 계정이 많아 캐릭터 이름이 겹치면 가입이 ServerError로 실패할 수 있다. 이 테스트의 대상이 아니라서 다시 시도한다
		bool ready = false;
		for (int attempt = 0; attempt < 5 && !ready; ++attempt)
		{
			ready = SetupPlayer(*p, idPrefix + "x" + std::to_string(i), pw);
		}
		if (!ready)
		{
			spdlog::error("[search] setup {} failed, stop", i);
			++g_partyFail;
			return;
		}
		players.push_back(std::move(p));
	}
	Player& A = *players[0];

	auto create = [&](Player& p, const std::string& title) -> uint64_t
		{
			const nlohmann::json res = Request(p, C2S_CreateRoom, { {"title", title} }, S2C_CreateRoomResult);
			return IsOk(res) ? res["room"].value("roomId", uint64_t{ 0 }) : 0;
		};
	auto leave = [&](Player& p) { return IsOk(Request(p, C2S_LeaveRoom, nlohmann::json::object(), S2C_LeaveRoomResult)); };
	auto list = [&](const nlohmann::json& req) { return Request(A, C2S_RoomList, req, S2C_RoomListResult); };
	auto idsOf = [](const nlohmann::json& res)
		{
			Ids ids;
			if (IsOk(res) && res.contains("rooms"))
			{
				for (const auto& room : res["rooms"])
				{
					ids.push_back(room.value("roomId", uint64_t{ 0 }));
				}
			}
			return ids;
		};
	auto finds = [&](const std::string& keyword, const Ids& want, const std::string& step)
		{
			const nlohmann::json res = list({ {"keyword", keyword} });
			Check(IsOk(res) && idsOf(res) == want, step);
		};

	// 1) 검색어. 결과는 최근에 만든 방부터
	const uint64_t kor = create(*players[1], idPrefix + " 카멘 하드");
	const uint64_t eng = create(*players[2], idPrefix + " Kamen Normal");
	const uint64_t other = create(*players[3], idPrefix + " 발탄");
	Check(kor && eng && other, "1 three rooms created");
	finds(idPrefix + " 카멘", { kor }, "1 korean keyword");
	finds("멘 하", { kor }, "1 middle of title, with space");
	finds("kAMEN nORMAL", { eng }, "1 english ignores case");
	finds(idPrefix, { other, eng, kor }, "1 common keyword -> newest first");
	finds(idPrefix + " 없는방", {}, "1 no match -> Ok with empty list");

	// 2) 전체 목록 (예전 클라와 같은 요청)
	const Ids all = idsOf(list(nlohmann::json::object()));
	auto has = [&](uint64_t id) { return std::find(all.begin(), all.end(), id) != all.end(); };
	Check(has(kor) && has(eng) && has(other), "2 no keyword -> all rooms");
	Check(idsOf(list({ {"keyword", ""} })) == all, "2 empty keyword -> all rooms");

	// 3) 잘못된 검색어
	ExpectResult(A, list({ {"keyword", 1} }), 1, "3 keyword as number -> InvalidRequest");
	ExpectResult(A, list({ {"keyword", nullptr} }), 1, "3 keyword null -> InvalidRequest");
	ExpectResult(A, list({ {"keyword", std::string(65, 'x')} }), 1, "3 65 bytes -> InvalidRequest");
	ExpectResult(A, list({ {"keyword", std::string(64, 'x')} }), 0, "3 64 bytes -> Ok");

	// 4) 없어진 방은 나오지 않는다
	Check(leave(*players[1]), "4 host leaves");
	finds(idPrefix + " 카멘", {}, "4 closed room is not found");
	Check(leave(*players[2]) && leave(*players[3]), "4 others leave");

	// 5) 개수 제한: 52개 중 최근 50개. 잘린 방도 검색으로는 찾는다
	auto createAll = [&](auto titleOf)
		{
			Ids newestFirst;
			for (int i = 0; i < kPlayers; ++i)
			{
				newestFirst.insert(newestFirst.begin(), create(*players[i], titleOf(i)));
			}
			return newestFirst;
		};
	const Ids capRooms = createAll([&](int i) { return idPrefix + " cap" + std::to_string(i) + "."; });
	finds(idPrefix + " cap", Ids(capRooms.begin(), capRooms.begin() + 50), "5 52 rooms -> newest 50");
	finds(idPrefix + " cap0.", { capRooms.back() }, "5 oldest room is found by keyword");
	bool allLeft = true;
	for (auto& p : players)
	{
		allLeft = leave(*p) && allLeft;
	}
	Check(allLeft, "5 all leave");

	// 6) 크기 제한: 제어 문자는 JSON에서 6배(\u0001)로 길어진다. 응답이 버려지지 않고 앞에서부터 담겨 온다
	const std::string longTitle(64, '\x01');
	const Ids longRooms = createAll([&](int) { return longTitle; });
	const Ids got = idsOf(list({ {"keyword", longTitle} }));
	spdlog::info("[search] size limit: {} rooms", got.size());
	Check(got.size() > 10 && got.size() < 50 && std::equal(got.begin(), got.end(), longRooms.begin()), "6 body limit -> shorter list, newest first");

	spdlog::info("[search] done: {} failed", g_partyFail);
}

// ===== 채팅 (DESIGN 4-8): 전체(같은 마을·같은 레이드), 파티, 귓속말, 도배 제한 =====
void RunChat(const std::string& idPrefix, const std::string& pw)
{
	auto key = LoadDediKeyForTest("config/local.json");
	if (!key)
	{
		spdlog::error("[chat] config/local.json에 dedi.key 없음 (MatchServer 폴더에서 실행)");
		++g_partyFail;
		return;
	}

	asio::io_context io;
	asio::ip::tcp::resolver resolver(io);
	const auto endpoints = resolver.resolve("127.0.0.1", "7777");
	using enum PacketId;

	std::vector<std::unique_ptr<Player>> players;
	uint64_t cids[4] = {};
	std::string charNames[4];
	const char* names[] = { "A", "B", "C", "D" };
	for (int i = 0; i < 4; ++i)
	{
		auto p = std::make_unique<Player>(Player{ names[i], asio::ip::tcp::socket(io) });
		asio::connect(p->socket, endpoints);
		if (!SetupPlayer(*p, idPrefix + names[i], pw, &cids[i]))
		{
			spdlog::error("[chat] setup {} failed, stop", names[i]);
			++g_partyFail;
			return;
		}
		const nlohmann::json list = Request(*p, C2S_CharacterList, nlohmann::json::object(), S2C_CharacterListResult);
		if (IsOk(list))
		{
			for (const auto& c : list["characters"])
			{
				if (c.value("characterId", uint64_t{ 0 }) == cids[i])
				{
					charNames[i] = c.value("name", std::string{});
				}
			}
		}
		players.push_back(std::move(p));
	}
	Player& A = *players[0];
	Player& B = *players[1];
	Player& C = *players[2];
	Player& D = *players[3];
	Check(!charNames[0].empty() && !charNames[1].empty() && !charNames[2].empty() && !charNames[3].empty(), "0 character names loaded");

	constexpr int kAll = static_cast<int>(ChatChannel::All);
	constexpr int kParty = static_cast<int>(ChatChannel::Party);
	constexpr int kWhisper = static_cast<int>(ChatChannel::Whisper);

	auto say = [&](Player& p, int channel, const std::string& text) { SendNoReply(p, C2S_Chat, { {"channel", channel}, {"text", text} }); };
	auto whisper = [&](Player& p, const std::string& target, const std::string& text)
		{
			SendNoReply(p, C2S_Chat, { {"channel", kWhisper}, {"text", text}, {"targetName", target} });
		};
	// p가 from(플레이어 번호)이 보낸 채팅을 받는다. 이름은 서버가 붙인 캐릭터 이름이어야 한다
	auto hears = [&](Player& p, int channel, int from, const std::string& text, const std::string& step, const std::string& target = "")
		{
			auto pkt = RecvWithin(p, 2000);
			const bool ok = pkt && pkt->first == static_cast<uint16_t>(S2C_Chat) && pkt->second.value("channel", -1) == channel
				&& pkt->second.value("characterId", uint64_t{ 0 }) == cids[from] && pkt->second.value("name", std::string{}) == charNames[from]
				&& pkt->second.value("text", std::string{}) == text && pkt->second.value("targetName", std::string{}) == target;
			Check(ok, p.name + " " + step);
		};
	auto rejected = [&](Player& p, ChatResult want, const std::string& step) -> nlohmann::json
		{
			auto pkt = RecvWithin(p, 2000);
			Check(pkt && pkt->first == static_cast<uint16_t>(S2C_ChatResult) && ResultOf(pkt->second) == static_cast<int>(want), p.name + " " + step);
			return pkt ? pkt->second : nlohmann::json::object();
		};

	// 1) 보낼 수 없는 상태. 형식이 맞는 채팅은 거절돼도 도배 횟수에 들어간다 (A가 5번)
	say(A, kAll, "hi");
	rejected(A, ChatResult::InvalidRequest, "1 all chat outside town and raid -> InvalidRequest");
	say(A, kParty, "hi");
	rejected(A, ChatResult::NotInParty, "1 party chat without room -> NotInParty");
	whisper(A, "no_such_player", "hi");
	rejected(A, ChatResult::TargetNotFound, "1 whisper to unknown name -> TargetNotFound");
	whisper(A, charNames[0], "hi");
	rejected(A, ChatResult::InvalidRequest, "1 whisper to self -> InvalidRequest");
	say(A, kWhisper, "hi");
	rejected(A, ChatResult::InvalidRequest, "1 whisper without targetName -> InvalidRequest");

	// 2) 도배 제한: 6번째부터 거절. 거절된 것은 세지 않으므로 처음 알려 준 시간만 기다리면 풀린다
	whisper(A, charNames[1], "too fast");
	const int64_t retryAfterMs = rejected(A, ChatResult::TooFast, "2 6th chat in 5s -> TooFast").value("retryAfterMs", int64_t{ 0 });
	const auto retryAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(retryAfterMs + 50);
	Check(retryAfterMs > 0 && retryAfterMs <= 5000, "2 retryAfterMs is 1~5000");
	for (int i = 0; i < 3; ++i)
	{
		say(A, kParty, "still too fast");
		rejected(A, ChatResult::TooFast, "2 other channel is limited too");
	}
	ExpectNothing(B, "2 limited whisper is not delivered");

	// 3) 형식 오류 (도배 횟수에 들어가지 않는다)
	const std::pair<const char*, nlohmann::json> badChats[] = {
		{ "empty text", { {"channel", kWhisper}, {"text", ""}, {"targetName", charNames[2]} } },
		{ "301 bytes", { {"channel", kWhisper}, {"text", std::string(301, 'x')}, {"targetName", charNames[2]} } },
		{ "spaces only", { {"channel", kWhisper}, {"text", "   "}, {"targetName", charNames[2]} } },
		{ "line break", { {"channel", kWhisper}, {"text", "hi\n[SYSTEM] fake"}, {"targetName", charNames[2]} } },
		{ "text as number", { {"channel", kWhisper}, {"text", 1}, {"targetName", charNames[2]} } },
		{ "unknown channel", { {"channel", 3}, {"text", "hi"} } },
		{ "no channel", { {"text", "hi"} } },
	};
	for (const auto& [name, req] : badChats)
	{
		SendNoReply(B, C2S_Chat, req);
		rejected(B, ChatResult::InvalidRequest, std::string("3 ") + name + " -> InvalidRequest");
	}

	// 4) 귓속말: 상대와 본인만 받는다. 클라가 보낸 name은 무시한다
	const std::string longText(300, 'y');
	SendNoReply(B, C2S_Chat, { {"channel", kWhisper}, {"text", longText}, {"targetName", charNames[2]}, {"name", "FakeName"}, {"characterId", 1} });
	hears(C, kWhisper, 1, longText, "4 gets whisper (300 bytes, server-side name)", charNames[2]);
	hears(B, kWhisper, 1, longText, "4 gets own whisper back", charNames[2]);
	ExpectNothing(A, "4 others do not get the whisper");
	ExpectNothing(D, "4 others do not get the whisper");

	std::this_thread::sleep_until(retryAt);
	whisper(A, charNames[1], "안녕");
	hears(B, kWhisper, 0, "안녕", "4 gets whisper after retryAfterMs", charNames[1]);
	hears(A, kWhisper, 0, "안녕", "4 limit is released after retryAfterMs", charNames[1]);
	std::this_thread::sleep_for(std::chrono::milliseconds(5000)); // A의 횟수를 비운다

	// 5) 마을 전체 채팅: A, B, C는 마을, D는 캐릭터 선택 화면
	auto townOpt = RegisterTestDedi(io, "town", *key, "town");
	Check(townOpt.has_value(), "5 town dedi registered");
	if (!townOpt)
	{
		return;
	}
	Player& T = *townOpt;
	DediStatus(T, DediState::Idle);
	for (int i = 0; i < 3; ++i)
	{
		Player& p = *players[i];
		EnterTown(p);
		const bool expected = RecvExpectPlayer(T).has_value();
		TownAck(T, cids[i], true);
		Check(expected && TownResultOf(p) == 0, p.name + " 5 TravelToTown");
		if (i == 2)
		{
			say(p, kAll, "loading");
			rejected(p, ChatResult::InvalidRequest, "5 all chat while loading town -> InvalidRequest");
		}
		SendOnly(T, D2S_PlayerJoined, { {"characterId", cids[i]} });
		ExpectNothing(p, "5 nothing on Joined");
	}
	say(A, kAll, "town");
	hears(A, kAll, 0, "town", "5 gets own town chat");
	hears(B, kAll, 0, "town", "5 gets town chat");
	hears(C, kAll, 0, "town", "5 gets town chat");
	ExpectNothing(D, "5 not in town -> no town chat");

	// 6) 파티 채팅: C(마을) 방에 D(캐릭터 선택)가 들어간다. 있는 곳이 달라도 들린다
	const nlohmann::json made = Request(C, C2S_CreateRoom, { {"title", "chat test"} }, S2C_CreateRoomResult);
	const uint64_t roomId = IsOk(made) ? made["room"].value("roomId", uint64_t{ 0 }) : 0;
	Check(roomId != 0 && IsOk(JoinApproved(D, C, roomId)), "6 C, D in a room");
	Drain(C, 200);
	say(C, kParty, "party");
	hears(C, kParty, 2, "party", "6 gets own party chat");
	hears(D, kParty, 2, "party", "6 gets party chat outside town");
	ExpectNothing(A, "6 not in party -> no party chat");
	ExpectNothing(B, "6 not in party -> no party chat");

	// 7) 레이드: 전체 채팅이 마을과 레이드로 나뉘고, 귓속말은 서로 통한다
	auto raidOpt = RegisterTestDedi(io, "raid", *key, "raid");
	Check(raidOpt.has_value(), "7 raid dedi registered");
	if (!raidOpt)
	{
		return;
	}
	Player& R = *raidOpt;
	DediStatus(R, DediState::Idle);
	DediStatus(T, DediState::Idle, 3);
	SendNoReply(C, C2S_StartRaid, nlohmann::json::object());
	auto alloc = RecvQuiet(R, 2000);
	const bool allocOk = alloc && alloc->first == static_cast<uint16_t>(S2D_Allocate);
	Check(allocOk, "7 raid dedi gets Allocate");
	if (!allocOk)
	{
		return;
	}
	SendNoReply(R, D2S_AllocateAck, { {"matchId", alloc->second["matchId"]}, {"ok", true} });
	auto traveled = [&](Player& p) // 티켓이 있어 본문을 찍지 않고 받는다
		{
			bool found = false;
			while (auto pkt = RecvQuiet(p, 300))
			{
				found = found || pkt->first == static_cast<uint16_t>(S2C_TravelToRaid);
			}
			return found;
		};
	Check(traveled(C), "7 C TravelToRaid");
	Check(traveled(D), "7 D TravelToRaid");
	SendOnly(R, D2S_Status, { {"state", static_cast<int>(DediState::InGame)}, {"players", 2}, {"phase", 0} });
	DediStatus(T, DediState::Idle, 2);
	Drain(C, 200);
	Drain(D, 200);

	say(C, kAll, "raid");
	hears(C, kAll, 2, "raid", "7 gets own raid chat");
	hears(D, kAll, 2, "raid", "7 gets raid chat");
	ExpectNothing(A, "7 town does not hear raid all chat");
	ExpectNothing(B, "7 town does not hear raid all chat");
	say(A, kAll, "town2");
	hears(A, kAll, 0, "town2", "7 gets own town chat");
	hears(B, kAll, 0, "town2", "7 gets town chat");
	ExpectNothing(C, "7 raid does not hear town all chat");
	ExpectNothing(D, "7 raid does not hear town all chat");
	SendOnly(R, D2S_Status, { {"state", static_cast<int>(DediState::InGame)}, {"players", 2}, {"phase", 0} });
	DediStatus(T, DediState::Idle, 2);
	say(D, kParty, "raid party");
	hears(C, kParty, 3, "raid party", "7 gets party chat in raid");
	hears(D, kParty, 3, "raid party", "7 gets own party chat in raid");
	whisper(D, charNames[0], "from raid");
	hears(A, kWhisper, 3, "from raid", "7 (town) gets whisper from raid", charNames[0]);
	hears(D, kWhisper, 3, "from raid", "7 (raid) gets own whisper back", charNames[0]);

	// 8) 접속을 끊은 사람에게 귓속말
	B.socket.close();
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	whisper(A, charNames[1], "are you there");
	rejected(A, ChatResult::TargetNotFound, "8 whisper to offline player -> TargetNotFound");

	spdlog::info("[chat] done: {} failed", g_partyFail);
}

// ===== 자동 매칭 (DESIGN 4-10): 신청·취소 → 4명 모임 → 수락·거절·무응답·이탈 =====

// 플레이어 여러 명 + 마을 데디 + 빈 레이드 데디(없으면 서버가 4명을 모으지 않는다). 기다리는 동안 데디 하트비트를 계속 보낸다 (6초 끊기면 서버가 데디를 끊는다)
struct MatchBench
{
	asio::io_context io;
	std::vector<std::unique_ptr<Player>> players;
	std::vector<uint64_t> cids;
	std::string key;
	std::optional<Player> town;
	std::optional<Player> raid;
	DediState raidState = DediState::Idle;
	std::chrono::steady_clock::time_point lastBeat;

	Player& P(int i) { return *players[i]; }

	void Beat()
	{
		const auto now = std::chrono::steady_clock::now();
		if (now - lastBeat < std::chrono::seconds(1))
		{
			return;
		}
		lastBeat = now;
		if (town)
		{
			DediStatus(*town, DediState::Idle, static_cast<int>(players.size()));
		}
		if (raid)
		{
			DediStatus(*raid, raidState);
		}
	}

	// 레이드 데디 상태를 바꿔 바로 알린다. 방에 묶이지 않은 데디가 InGame이면 "빈 서버 없음"이 된다
	void SetRaid(DediState state)
	{
		raidState = state;
		DediStatus(*raid, state);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	// 티켓이 있는 패킷: 본문을 찍지 않고 받는다. id가 아니면 discarded
	nlohmann::json Quiet(Player& p, PacketId id)
	{
		auto pkt = RecvQuiet(p, 2000);
		return pkt && pkt->first == static_cast<uint16_t>(id) ? pkt->second : nlohmann::json(nlohmann::json::value_t::discarded);
	}

	// 다음 패킷 하나. ms 안에 안 오면 nullopt
	std::optional<std::pair<uint16_t, nlohmann::json>> Next(int i, int ms)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
		while (std::chrono::steady_clock::now() < deadline)
		{
			Beat();
			if (auto pkt = RecvWithin(P(i), 50))
			{
				return pkt;
			}
		}
		return std::nullopt;
	}

	// 다음 패킷이 S2C_MatchingState이고 값이 맞는가. mode가 -1이면 mode·waitedSec이 없어야 한다. waitedSec을 돌려준다 (실패하면 -1)
	int64_t State(int i, MatchingState state, int mode, MatchingReason reason, const std::string& step, int ms = 2500)
	{
		auto pkt = Next(i, ms);
		const bool ok = pkt && pkt->first == static_cast<uint16_t>(PacketId::S2C_MatchingState)
			&& pkt->second.value("state", -1) == static_cast<int>(state) && pkt->second.value("mode", -1) == mode
			&& pkt->second.value("reason", -1) == static_cast<int>(reason) && pkt->second.contains("waitedSec") == (mode != -1);
		Check(ok, P(i).name + " " + step);
		return ok ? pkt->second.value("waitedSec", int64_t{ -1 }) : -1;
	}

	void Failed(int i, MatchingResult want, const std::string& step)
	{
		auto pkt = Next(i, 2000);
		Check(pkt && pkt->first == static_cast<uint16_t>(PacketId::S2C_MatchingFailed) && ResultOf(pkt->second) == static_cast<int>(want), P(i).name + " " + step);
	}

	void Start(int i, const std::string& step)
	{
		SendNoReply(P(i), PacketId::C2S_StartMatching, nlohmann::json::object());
		Check(State(i, MatchingState::Queued, 0, MatchingReason::Requested, step + " start -> Queued") == 0, P(i).name + " " + step + " waitedSec 0");
	}

	void Cancel(int i, const std::string& step)
	{
		SendNoReply(P(i), PacketId::C2S_CancelMatching, nlohmann::json::object());
		State(i, MatchingState::None, -1, MatchingReason::Cancelled, step + " cancel -> None");
	}

	void Answer(int i, uint64_t checkId, bool accept)
	{
		SendNoReply(P(i), PacketId::C2S_AnswerMatch, { {"checkId", checkId}, {"accept", accept} });
	}

	// 이 사람들이 모두 같은 수락 창을 받는다. checkId를 돌려준다 (실패하면 0)
	uint64_t Found(const std::vector<int>& who, const std::string& step, int* outAcceptSec = nullptr, int ms = 2500)
	{
		uint64_t checkId = 0;
		bool ok = true;
		for (int i : who)
		{
			auto pkt = Next(i, ms);
			if (!pkt || pkt->first != static_cast<uint16_t>(PacketId::S2C_MatchFound) || pkt->second.value("total", 0) != 4)
			{
				ok = false;
				continue;
			}
			const uint64_t id = pkt->second.value("checkId", uint64_t{ 0 });
			ok = ok && id != 0 && (checkId == 0 || checkId == id);
			checkId = id;
			if (outAcceptSec)
			{
				*outAcceptSec = pkt->second.value("acceptSec", 0);
			}
		}
		Check(ok, step + " -> same MatchFound for 4");
		return ok ? checkId : 0;
	}

	// i가 수락하고 4명 모두 accepted 수를 받는다
	void Accept(int i, const std::vector<int>& who, uint64_t checkId, int accepted, const std::string& step)
	{
		Answer(i, checkId, true);
		bool ok = true;
		for (int m : who)
		{
			auto pkt = Next(m, 2000);
			ok = ok && pkt && pkt->first == static_cast<uint16_t>(PacketId::S2C_MatchAccepted) && pkt->second.value("checkId", uint64_t{ 0 }) == checkId
				&& pkt->second.value("accepted", 0) == accepted && pkt->second.value("total", 0) == 4;
		}
		Check(ok, step + " " + P(i).name + " accepts -> " + std::to_string(accepted) + "/4 for all");
	}

	bool ToTown(int i)
	{
		EnterTown(P(i));
		std::optional<nlohmann::json> expect;
		while (auto pkt = RecvQuiet(*town, 2000)) // 방 테스트가 남긴 S2D_RoomChanged는 건너뛴다
		{
			if (pkt->first == static_cast<uint16_t>(PacketId::S2D_ExpectPlayer))
			{
				expect = std::move(pkt->second);
				break;
			}
		}
		if (!expect)
		{
			return false;
		}
		TownAck(*town, cids[i], true);
		const bool traveled = TownResultOf(P(i)) == 0;
		SendOnly(*town, PacketId::D2S_PlayerJoined, { {"characterId", cids[i]} });
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		return traveled;
	}

	// classes[i] 클래스(1~4)의 캐릭터를 고른다. 새 계정에는 클래스별 캐릭터가 하나씩 있다
	bool Setup(const std::string& idPrefix, const std::string& pw, const std::vector<int>& classes)
	{
		auto loaded = LoadDediKeyForTest("config/local.json");
		if (!loaded)
		{
			spdlog::error("[match] config/local.json에 dedi.key 없음 (MatchServer 폴더에서 실행)");
			return false;
		}
		key = *loaded;
		asio::ip::tcp::resolver resolver(io);
		const auto endpoints = resolver.resolve("127.0.0.1", "7777");
		for (size_t i = 0; i < classes.size(); ++i)
		{
			const std::string name(1, static_cast<char>('A' + i));
			players.push_back(std::make_unique<Player>(Player{ name, asio::ip::tcp::socket(io) }));
			Player& p = *players.back();
			asio::connect(p.socket, endpoints);
			bool ready = false;
			for (int attempt = 0; attempt < 5 && !ready; ++attempt) // 캐릭터 이름이 겹치면 가입이 실패할 수 있다 (RunSearch와 같음)
			{
				ready = SetupPlayer(p, idPrefix + name, pw);
			}
			uint64_t cid = 0;
			if (ready)
			{
				const nlohmann::json list = Request(p, PacketId::C2S_CharacterList, nlohmann::json::object(), PacketId::S2C_CharacterListResult);
				if (IsOk(list))
				{
					for (const auto& c : list["characters"])
					{
						if (c.value("classId", 0) == classes[i])
						{
							cid = c.value("characterId", uint64_t{ 0 });
						}
					}
				}
			}
			if (cid == 0 || !IsOk(Request(p, PacketId::C2S_SelectCharacter, { {"characterId", cid} }, PacketId::S2C_SelectCharacterResult)))
			{
				spdlog::error("[match] setup {} failed", name);
				return false;
			}
			cids.push_back(cid);
		}
		town = RegisterTestDedi(io, "town", key, "town");
		raid = RegisterTestDedi(io, "raid", key, "raid");
		Beat();
		return town && raid;
	}
};

void RunMatch(const std::string& idPrefix, const std::string& pw)
{
	using enum PacketId;
	constexpr auto kNone = MatchingState::None;
	constexpr auto kQueued = MatchingState::Queued;
	enum { A, B, C, D, E, F, G };

	MatchBench t;
	if (!t.Setup(idPrefix, pw, { 2, 3, 4, 1, 2, 1, 3 })) // D, F가 홀리나이트
	{
		++g_partyFail;
		return;
	}
	const nlohmann::json none = nlohmann::json::object();

	// 1) 신청할 수 없는 상태
	SendNoReply(t.P(A), C2S_StartMatching, none);
	t.Failed(A, MatchingResult::InvalidRequest, "1 start outside town -> InvalidRequest");
	bool inTown = true;
	for (int i = A; i <= G; ++i)
	{
		inTown = t.ToTown(i) && inTown;
	}
	Check(inTown, "1 all in town");
	const nlohmann::json made = Request(t.P(E), C2S_CreateRoom, { {"title", "match test"} }, S2C_CreateRoomResult);
	const uint64_t roomId = IsOk(made) ? made["room"].value("roomId", uint64_t{ 0 }) : 0;
	SendNoReply(t.P(E), C2S_StartMatching, none);
	t.Failed(E, MatchingResult::InvalidRequest, "1 start in a room -> InvalidRequest");
	SendNoReply(t.P(A), C2S_CancelMatching, none);
	t.Failed(A, MatchingResult::InvalidRequest, "1 cancel without matching -> InvalidRequest");
	t.Answer(A, 1, true);
	t.Failed(A, MatchingResult::CheckExpired, "1 answer without check -> CheckExpired");

	// 2) 신청하면 방 입장 신청이 지워지고, 대기 중에는 방을 만들거나 신청할 수 없다
	ExpectResult(t.P(A), Request(t.P(A), C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), static_cast<int>(RoomResult::JoinPending), "2 join request -> JoinPending");
	Check(LastJoinRequests(Drain(t.P(E))) == std::vector<uint64_t>{ t.cids[A] }, "2 E sees the request");
	t.Start(A, "2");
	Check(LastJoinRequests(Drain(t.P(E))) == std::vector<uint64_t>{}, "2 request is removed when matching starts");
	SendNoReply(t.P(A), C2S_StartMatching, none);
	t.Failed(A, MatchingResult::InvalidRequest, "2 start twice -> InvalidRequest");
	ExpectResult(t.P(A), Request(t.P(A), C2S_CreateRoom, { {"title", "x"} }, S2C_CreateRoomResult), 1, "2 create room while queued -> InvalidRequest");
	ExpectResult(t.P(A), Request(t.P(A), C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), 1, "2 join room while queued -> InvalidRequest");
	t.Cancel(A, "2");
	Check(IsOk(Request(t.P(E), C2S_LeaveRoom, none, S2C_LeaveRoomResult)), "2 E leaves room");

	// 3) 홀나 2명 + 다른 클래스 2명은 안 모이고, 다른 클래스가 한 명 더 오면 홀나 한 명만 들어간다
	for (int i : { D, F, A, B })
	{
		t.Start(i, "3");
	}
	Check(!t.Next(D, 1500) && !t.Next(A, 100), "3 two holy knights + 2 -> no match yet");
	t.Start(C, "3");
	int acceptSec = 0;
	const uint64_t check1 = t.Found({ D, A, B, C }, "3 D A B C", &acceptSec);
	Check(acceptSec > 0, "3 acceptSec is sent");
	Check(!t.Next(F, 300), "3 second holy knight stays in queue");
	t.Cancel(F, "3");

	// 4) 수락 창: 잘못된 답, 연타, 거절
	SendNoReply(t.P(A), C2S_CancelMatching, none);
	t.Failed(A, MatchingResult::InvalidRequest, "4 cancel during check -> InvalidRequest");
	ExpectResult(t.P(A), Request(t.P(A), C2S_CreateRoom, { {"title", "x"} }, S2C_CreateRoomResult), 1, "4 create room during check -> InvalidRequest");
	t.Answer(A, check1 + 100, true);
	t.Failed(A, MatchingResult::CheckExpired, "4 wrong checkId -> CheckExpired");
	t.Answer(F, check1, true);
	t.Failed(F, MatchingResult::CheckExpired, "4 answer to someone else's check -> CheckExpired");
	SendNoReply(t.P(A), C2S_AnswerMatch, { {"checkId", check1} });
	t.Failed(A, MatchingResult::InvalidRequest, "4 no accept field -> InvalidRequest");
	t.Accept(A, { D, A, B, C }, check1, 1, "4");
	t.Answer(A, check1, true);
	Check(!t.Next(A, 300) && !t.Next(D, 50), "4 accept twice is not counted");
	t.Answer(B, check1, false);
	t.State(B, kNone, -1, MatchingReason::Cancelled, "4 declines -> None");
	for (int i : { D, A, C })
	{
		t.State(i, kQueued, 0, MatchingReason::OtherDeclined, "4 other declined -> Queued again");
	}
	t.Answer(A, check1, true);
	t.Failed(A, MatchingResult::CheckExpired, "4 late answer to old check -> CheckExpired");

	// 5) 무응답: 답하지 않은 두 명만 취소되고, 수락한 사람은 기다린 시간을 유지한다
	t.Start(E, "5");
	const uint64_t check2 = t.Found({ D, A, C, E }, "5 D A C E");
	Check(check2 != check1, "5 new checkId");
	t.Accept(D, { D, A, C, E }, check2, 1, "5");
	t.Accept(A, { D, A, C, E }, check2, 2, "5");
	const auto checkedAt = std::chrono::steady_clock::now();
	t.State(C, kNone, -1, MatchingReason::AcceptTimeout, "5 no answer -> None", acceptSec * 1000 + 3000);
	const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - checkedAt).count();
	Check(waitedMs >= acceptSec * 1000 - 500 && waitedMs <= acceptSec * 1000 + 1500, "5 timeout after about acceptSec (" + std::to_string(waitedMs) + "ms)");
	t.State(E, kNone, -1, MatchingReason::AcceptTimeout, "5 no answer -> None");
	for (int i : { D, A })
	{
		Check(t.State(i, kQueued, 0, MatchingReason::OtherDeclined, "5 accepted -> Queued again") >= acceptSec, t.P(i).name + " 5 waitedSec is kept");
	}

	// 6) 수락 창에서 마을을 나감, 접속을 끊음
	t.Start(B, "6");
	t.Start(E, "6");
	t.Found({ D, A, B, E }, "6 D A B E");
	SendOnly(*t.town, D2S_PlayerLeft, { {"characterId", t.cids[E]} });
	t.State(E, kNone, -1, MatchingReason::Unavailable, "6 left town -> None");
	for (int i : { D, A, B })
	{
		t.State(i, kQueued, 0, MatchingReason::OtherDeclined, "6 other left -> Queued again");
	}
	t.Start(C, "6");
	t.Found({ D, A, B, C }, "6 D A B C");
	t.P(B).socket.close();
	for (int i : { D, A, C })
	{
		t.State(i, kQueued, 0, MatchingReason::OtherDeclined, "6 other disconnected -> Queued again");
	}

	// 7) 마을 데디가 끊김 (수락 창 4명 + 대기 1명)
	t.Start(F, "7");
	t.Start(G, "7");
	t.Found({ D, A, C, G }, "7 D A C G");
	t.town->socket.close();
	t.town.reset();
	for (int i : { D, A, C, G, F })
	{
		const Packets got = Drain(t.P(i), 500);
		const bool ok = !got.empty() && got.back().first == static_cast<uint16_t>(S2C_MatchingState)
			&& got.back().second.value("state", -1) == static_cast<int>(kNone) && got.back().second.value("reason", -1) == static_cast<int>(MatchingReason::Unavailable);
		Check(ok, t.P(i).name + " 7 town dedi lost -> ends with None");
	}
	Check(!t.Next(D, 1500), "7 no match after town dedi is lost");
	t.town = RegisterTestDedi(t.io, "town", t.key, "town");
	Check(t.town && t.ToTown(D) && t.ToTown(A) && t.ToTown(C) && t.ToTown(G), "7 back in town");

	// 8) 빈 레이드 서버가 없으면 모으지 않고, 수락하는 사이 없어지면 시간을 유지한 채 다시 대기한다
	const std::vector<int> team = { D, A, C, G };
	t.SetRaid(DediState::InGame);
	for (int i : team)
	{
		t.Start(i, "8");
	}
	uint64_t check3 = 0;
	if (t.Next(D, 2500))
	{
		// 이 PC의 실행기가 진짜 레이드 데디를 띄울 수 있는 설정이다. 띄우지 않도록 수락하지 않고 건너뛴다
		spdlog::warn("[match] SKIP 8 (raid launcher is usable on this PC)");
		t.P(E).socket.close();
		++g_partyFail;
		return;
	}
	Check(true, "8 no raid server -> no MatchFound");
	const nlohmann::json hostRoom = Request(t.P(E), C2S_CreateRoom, { {"title", "no server"} }, S2C_CreateRoomResult);
	ExpectResult(t.P(E), Request(t.P(E), C2S_StartRaid, none, S2C_StartRaidResult), static_cast<int>(StartRaidResult::NoServerAvailable), "8 host start -> NoServerAvailable (minMembersToStart 1)");
	t.SetRaid(DediState::Idle);
	check3 = t.Found(team, "8 raid server is back, D A C G");
	t.SetRaid(DediState::InGame);
	for (int n = 0; n < 4; ++n)
	{
		t.Accept(team[n], team, check3, n + 1, "8");
	}
	for (int i : team)
	{
		Check(t.State(i, kQueued, 0, MatchingReason::ServerFailed, "8 no server after accept -> Queued again") >= 2, t.P(i).name + " 8 waitedSec is kept");
	}
	Check(!t.Next(D, 2500), "8 no repeated MatchFound without server");
	const nlohmann::json rooms = Request(t.P(E), C2S_RoomList, { {"keyword", "자동 매칭"} }, S2C_RoomListResult);
	Check(IsOk(rooms) && rooms["rooms"].empty(), "8 failed room is removed");

	// 9) 모두 수락 → 방 생성, 레이드 시작
	while (RecvQuiet(*t.town, 100)) {} // 앞에서 쌓인 패킷을 비운다
	t.SetRaid(DediState::Idle);
	const uint64_t check4 = t.Found(team, "9 D A C G");
	for (int n = 0; n < 4; ++n)
	{
		t.Accept(team[n], team, check4, n + 1, "9");
	}
	uint64_t matchRoom = 0;
	for (int i : team)
	{
		t.State(i, kNone, -1, MatchingReason::Started, "9 all accepted -> Started");
		auto pkt = t.Next(i, 2000);
		bool ok = pkt && pkt->first == static_cast<uint16_t>(S2C_JoinRoomResult) && IsOk(pkt->second) && MemberCount(pkt->second) == 4;
		if (ok)
		{
			const nlohmann::json& room = pkt->second["room"];
			const uint64_t id = pkt->second.value("roomId", uint64_t{ 0 });
			ok = id != 0 && (matchRoom == 0 || matchRoom == id) && room.value("roomId", uint64_t{ 0 }) == id && room.value("state", -1) == static_cast<int>(RoomState::Starting);
			matchRoom = id;
			for (int n = 0; n < 4; ++n) // 오래 기다린 순서, 첫 사람만 방장
			{
				ok = ok && room["members"][n].value("characterId", uint64_t{ 0 }) == t.cids[team[n]] && room["members"][n].value("isHost", false) == (n == 0);
			}
		}
		Check(ok, t.P(i).name + " 9 gets JoinRoomResult Ok with the room, D is host");
	}
	std::vector<uint64_t> changed;
	while (auto pkt = RecvQuiet(*t.town, 200))
	{
		if (pkt->first == static_cast<uint16_t>(S2D_RoomChanged) && pkt->second.value("roomId", uint64_t{ 0 }) == matchRoom)
		{
			changed.push_back(pkt->second.value("characterId", uint64_t{ 0 }));
		}
	}
	Check(changed == std::vector<uint64_t>{ t.cids[D], t.cids[A], t.cids[C], t.cids[G] }, "9 town dedi gets RoomChanged for 4");

	const nlohmann::json alloc = t.Quiet(*t.raid, S2D_Allocate);
	const bool allocOk = !alloc.is_discarded() && alloc["players"].size() == 4 && alloc.value("roomId", uint64_t{ 0 }) == matchRoom;
	Check(allocOk, "9 raid dedi gets Allocate for 4");
	if (!allocOk)
	{
		return;
	}
	SendNoReply(*t.raid, D2S_AllocateAck, { {"matchId", alloc["matchId"]}, {"ok", true} });
	for (int i : team)
	{
		const nlohmann::json travel = t.Quiet(t.P(i), S2C_TravelToRaid);
		bool mine = false;
		for (const auto& p : alloc["players"])
		{
			mine = mine || (!travel.is_discarded() && p["characterId"] == t.cids[i] && p["ticket"] == travel["ticket"]);
		}
		Check(mine, t.P(i).name + " 9 TravelToRaid with own ticket");
	}
	t.SetRaid(DediState::InGame);
	for (int i : team)
	{
		auto pkt = t.Next(i, 2000);
		Check(pkt && pkt->first == static_cast<uint16_t>(S2C_RoomUpdate) && pkt->second["room"].value("state", -1) == static_cast<int>(RoomState::InGame), t.P(i).name + " 9 raid in game");
	}
	SendNoReply(t.P(A), C2S_StartMatching, none);
	t.Failed(A, MatchingResult::InvalidRequest, "9 start in raid -> InvalidRequest");

	spdlog::info("[match] done: {} failed", g_partyFail);
}

// 홀나가 없을 때. 설정된 시간(기본 2분)을 실제로 기다린다
void RunMatchQuick(const std::string& idPrefix, const std::string& pw)
{
	MatchBench t;
	if (!t.Setup(idPrefix, pw, { 2, 3, 4, 2 }) || !t.ToTown(0) || !t.ToTown(1) || !t.ToTown(2) || !t.ToTown(3))
	{
		spdlog::error("[matchquick] setup failed");
		++g_partyFail;
		return;
	}
	for (int i : { 0, 1, 2 })
	{
		t.Start(i, "1");
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(3000)); // D는 3초 늦게. 앞의 3명이 먼저 빠른 매칭이 된다
	t.Beat();
	t.Start(3, "1");
	const int64_t quickAfter = t.State(0, MatchingState::Queued, 1, MatchingReason::Requested, "2 becomes quick", 125000);
	spdlog::info("[matchquick] quick after {}s", quickAfter);
	t.State(1, MatchingState::Queued, 1, MatchingReason::Requested, "2 becomes quick");
	t.State(2, MatchingState::Queued, 1, MatchingReason::Requested, "2 becomes quick");
	Check(!t.Next(3, 1000), "2 D has not waited enough -> no match yet");

	const std::vector<int> team = { 0, 1, 2, 3 };
	const uint64_t check1 = t.Found(team, "3 no holy knight, all waited", nullptr, 5000);
	t.Answer(1, check1, false);
	t.State(1, MatchingState::None, -1, MatchingReason::Cancelled, "4 declines -> None");
	for (int i : { 0, 2, 3 })
	{
		Check(t.State(i, MatchingState::Queued, 1, MatchingReason::OtherDeclined, "4 stays quick") >= quickAfter, t.P(i).name + " 4 waitedSec is kept");
	}
	Check(!t.Next(3, 1500), "4 quick change is not sent twice");
	t.Start(1, "5");
	Check(!t.Next(0, 1500), "5 new player has to wait 2 minutes again -> no match");
	spdlog::info("[matchquick] done: {} failed", g_partyFail);
}

// 레이드 클리어 기록과 주간 입장 제한 (raid.weeklyLock true, minMembersToStart 1 필요).
// afterRestart: 같은 계정으로 서버를 다시 켠 뒤 실행. DB에서 읽은 기록으로도 막히는지 본다
void RunClear(const std::string& idPrefix, const std::string& pw, bool afterRestart)
{
	using enum PacketId;
	enum { A, B, C, D };
	using Ids = std::vector<uint64_t>;
	const nlohmann::json none = nlohmann::json::object();
	constexpr int kWeek = 7 * 24 * 60 * 60;

	MatchBench t;
	if (!t.Setup(idPrefix, pw, { 1, 2, 3, 4 }))
	{
		++g_partyFail;
		return;
	}

	// 원하는 패킷이 올 때까지 다른 패킷은 건너뛴다
	const auto until = [&](int i, PacketId id)
		{
			for (int n = 0; n < 10; ++n)
			{
				auto pkt = t.Next(i, 2000);
				if (!pkt)
				{
					break;
				}
				if (pkt->first == static_cast<uint16_t>(id))
				{
					return pkt->second;
				}
			}
			return nlohmann::json(nlohmann::json::value_t::discarded);
		};
	const auto drain = [&](const std::vector<int>& who) { for (int i : who) { Drain(t.P(i)); } };
	const auto createRoom = [&](int i)
		{
			const nlohmann::json made = Request(t.P(i), C2S_CreateRoom, { {"title", "clear test"} }, S2C_CreateRoomResult);
			Check(IsOk(made), t.P(i).name + " create room");
			return IsOk(made) ? made["room"].value("roomId", uint64_t{ 0 }) : 0;
		};
	const auto expectLocked = [&](int host, const Ids& ids, const std::string& step)
		{
			t.Beat();
			const nlohmann::json j = Request(t.P(host), C2S_StartRaid, none, S2C_StartRaidResult);
			ExpectResult(t.P(host), j, static_cast<int>(StartRaidResult::RaidLocked), step + " start -> RaidLocked");
			const int64_t left = j.is_discarded() ? 0 : j.value("resetInSec", int64_t{ 0 });
			Check(!j.is_discarded() && j.value("characterIds", Ids{}) == ids && left > 0 && left <= kWeek, step + " locked ids and time to reset");
		};
	uint64_t matchId = 0;
	// 시작해서 InGame까지. who는 접속 중인 멤버 (who[0]이 방장)
	const auto play = [&](const std::vector<int>& who, const std::string& step)
		{
			t.SetRaid(DediState::Idle);
			while (RecvQuiet(*t.raid, 100)) {}
			ExpectResult(t.P(who[0]), Request(t.P(who[0]), C2S_StartRaid, none, S2C_StartRaidResult), 0, step + " start -> Ok");
			const nlohmann::json alloc = t.Quiet(*t.raid, S2D_Allocate);
			if (alloc.is_discarded())
			{
				Check(false, step + " Allocate");
				return false;
			}
			matchId = alloc.value("matchId", uint64_t{ 0 });
			SendNoReply(*t.raid, D2S_AllocateAck, { {"matchId", matchId}, {"ok", true} });
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			for (int i : who)
			{
				while (RecvQuiet(t.P(i), 100)) {} // 티켓이 든 TravelToRaid는 찍지 않는다
			}
			t.SetRaid(DediState::InGame);
			drain(who);
			return true;
		};
	const auto names = [](const nlohmann::json& cleared)
		{
			Ids ids;
			if (!cleared.is_discarded() && cleared.contains("record"))
			{
				for (const auto& m : cleared["record"]["members"])
				{
					ids.push_back(m.value("characterId", uint64_t{ 0 }));
				}
			}
			return ids;
		};

	if (afterRestart)
	{
		createRoom(B);
		expectLocked(B, { t.cids[B] }, "R B (from DB)");
		createRoom(D);
		Check(play({ D }, "R D was not in any clear,"), "R D can play");
		return;
	}

	// 1) A·B가 시작. 전멸·중단이 아니라 실패 결과면 잠기지 않는다
	const uint64_t room = createRoom(A);
	Check(IsOk(JoinApproved(t.P(B), t.P(A), room)), "1 B joins");
	drain({ A, B });
	if (!play({ A, B }, "1"))
	{
		return;
	}
	SendNoReply(*t.raid, D2S_Result, { {"matchId", matchId}, {"result", 1} });
	drain({ A, B });

	// 2) 다시 시작(안 잠김) → B가 끊긴 상태에서 클리어. 같이 시작했으므로 B도 기록된다
	if (!play({ A, B }, "2 after fail"))
	{
		return;
	}
	t.P(B).socket.close();
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	drain({ A });
	SendNoReply(*t.raid, D2S_Result, { {"matchId", matchId}, {"result", 0} });
	const nlohmann::json first = until(A, S2C_RaidCleared);
	const Ids party = { t.cids[A], t.cids[B] };
	Check(!first.is_discarded() && first.value("matchId", uint64_t{ 0 }) == matchId && first.contains("record"), "2 A gets RaidCleared with record");
	const bool wasEmpty = !first.is_discarded() && first.value("firstClear", false);
	if (wasEmpty)
	{
		Check(names(first) == party && first["record"].value("clearedAt", int64_t{ 0 }) > 0, "2 first clear of the server: A, B (B was offline)");
	}
	else
	{
		spdlog::warn("[clear] DB already has a first clear, skip the firstClear=true check");
	}
	SendNoReply(*t.raid, D2S_Result, { {"matchId", matchId}, {"result", 0} });
	Check(until(A, S2C_RaidCleared).is_discarded(), "2 duplicate result is ignored");

	// 3) A는 같은 주에 다시 못 간다
	t.SetRaid(DediState::Idle);
	drain({ A });
	expectLocked(A, { t.cids[A] }, "3 A");

	// 4) 끊겼던 B도 다시 접속하면 잠겨 있다. 매칭도 안 된다
	{
		asio::ip::tcp::resolver resolver(t.io);
		t.P(B).socket = asio::ip::tcp::socket(t.io);
		asio::connect(t.P(B).socket, resolver.resolve("127.0.0.1", "7777"));
		Check(SetupPlayer(t.P(B), idPrefix + "B", pw)
			&& IsOk(Request(t.P(B), C2S_SelectCharacter, { {"characterId", t.cids[B]} }, S2C_SelectCharacterResult)), "4 B logs in again");
	}
	// 비어 있던 자기 방 자리로 돌아온다. 방 갱신이 먼저 오므로 마을 결과까지 건너뛰며 읽는다
	EnterTown(t.P(B));
	while (auto pkt = RecvQuiet(*t.town, 2000))
	{
		if (pkt->first == static_cast<uint16_t>(S2D_ExpectPlayer))
		{
			break;
		}
	}
	TownAck(*t.town, t.cids[B], true);
	bool traveled = false;
	while (auto pkt = RecvQuiet(t.P(B), 2000))
	{
		if (pkt->first == static_cast<uint16_t>(S2C_TravelToTown))
		{
			traveled = true;
			break;
		}
	}
	Check(traveled, "4 B in town");
	SendNoReply(*t.town, D2S_PlayerJoined, { {"characterId", t.cids[B]} });
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	drain({ B });
	ExpectResult(t.P(B), Request(t.P(B), C2S_LeaveRoom, none, S2C_LeaveRoomResult), 0, "4 B leaves its old room");
	drain({ A });
	const nlohmann::json match = Request(t.P(B), C2S_StartMatching, none, S2C_MatchingFailed);
	ExpectResult(t.P(B), match, static_cast<int>(MatchingResult::RaidLocked), "4 matching -> RaidLocked");
	Check(!match.is_discarded() && match.value("resetInSec", int64_t{ 0 }) > 0, "4 matching time to reset");

	// 5) 잠긴 사람도 방에는 들어갈 수 있지만, 있으면 시작을 막고 누구인지 알려 준다
	const uint64_t room2 = createRoom(C);
	Check(IsOk(JoinApproved(t.P(B), t.P(C), room2)), "5 locked B can join a room");
	drain({ B, C });
	expectLocked(C, { t.cids[B] }, "5 C with locked B");
	ExpectResult(t.P(B), Request(t.P(B), C2S_LeaveRoom, none, S2C_LeaveRoomResult), 0, "5 B leaves");
	drain({ C });

	// 6) 두 번째 클리어는 최초가 아니고, 기록은 첫 파티 그대로
	if (!play({ C }, "6"))
	{
		return;
	}
	SendNoReply(*t.raid, D2S_Result, { {"matchId", matchId}, {"result", 0} });
	const nlohmann::json second = until(C, S2C_RaidCleared);
	Check(!second.is_discarded() && !second.value("firstClear", true) && names(second) == names(first), "6 second clear: firstClear false, record unchanged");
	Check(until(A, S2C_RaidCleared).is_discarded(), "6 A does not get another party's clear");

	spdlog::info("[clear] done: {} failed", g_partyFail);
}

// 파티방 준비 확인 (raid.readyCheckSec > 0 필요). A가 방장, B·C가 멤버, D는 입장 신청자
void RunReady(const std::string& idPrefix, const std::string& pw)
{
	using enum PacketId;
	enum { A, B, C, D };
	using Ids = std::vector<uint64_t>;
	const nlohmann::json none = nlohmann::json::object();

	MatchBench t;
	if (!t.Setup(idPrefix, pw, { 1, 2, 3, 4 }))
	{
		++g_partyFail;
		return;
	}
	const std::vector<int> team = { A, B, C };

	// 다음 패킷이 id인가. 아니면 discarded
	const auto take = [&](int i, PacketId id, int ms = 2000)
		{
			auto pkt = t.Next(i, ms);
			return pkt && pkt->first == static_cast<uint16_t>(id) ? pkt->second : nlohmann::json(nlohmann::json::value_t::discarded);
		};
	const auto roomState = [&](const std::vector<int>& who, RoomState state, const std::string& step)
		{
			bool ok = true;
			for (int i : who)
			{
				const nlohmann::json j = take(i, S2C_RoomUpdate);
				ok = ok && !j.is_discarded() && j["room"].value("state", -1) == static_cast<int>(state);
			}
			Check(ok, step + " RoomUpdate state " + std::to_string(static_cast<int>(state)) + " for all");
		};
	int acceptSec = 0;
	// 방장이 시작 → 51 Ok, 전원 RoomUpdate(ReadyCheck), 52. checkId를 돌려준다
	const auto begin = [&](const std::vector<int>& who, const std::string& step)
		{
			t.Beat();
			ExpectResult(t.P(A), Request(t.P(A), C2S_StartRaid, none, S2C_StartRaidResult), 0, step + " start -> Ok");
			Ids ids;
			for (int i : who)
			{
				ids.push_back(t.cids[i]);
			}
			uint64_t checkId = 0;
			bool ok = true;
			for (int i : who)
			{
				const nlohmann::json update = take(i, S2C_RoomUpdate);
				const nlohmann::json check = take(i, S2C_ReadyCheck);
				ok = ok && !update.is_discarded() && update["room"].value("state", -1) == static_cast<int>(RoomState::ReadyCheck)
					&& !check.is_discarded() && check["members"].get<Ids>() == ids && check["accepted"].get<Ids>() == Ids{ t.cids[A] };
				if (ok)
				{
					checkId = check.value("checkId", uint64_t{ 0 });
					acceptSec = check.value("acceptSec", 0);
				}
			}
			Check(ok && checkId != 0 && acceptSec > 0, step + " ReadyCheck for all, host already accepted");
			return checkId;
		};
	const auto answer = [&](int i, uint64_t checkId, bool accept) { SendNoReply(t.P(i), C2S_ReadyResponse, { {"checkId", checkId}, {"accept", accept} }); };
	const auto accepted = [&](const std::vector<int>& who, int i, uint64_t checkId, const std::string& step)
		{
			answer(i, checkId, true);
			bool ok = true;
			for (int m : who)
			{
				const nlohmann::json j = take(m, S2C_ReadyState);
				ok = ok && !j.is_discarded() && j.value("checkId", uint64_t{ 0 }) == checkId && j.value("characterId", uint64_t{ 0 }) == t.cids[i];
			}
			Check(ok, step + " " + t.P(i).name + " accepts -> ReadyState for all");
		};
	const auto cancelled = [&](const std::vector<int>& who, CancelReason reason, const Ids& ids, const std::string& step, int ms = 2000)
		{
			bool ok = true;
			for (int i : who)
			{
				const nlohmann::json j = take(i, S2C_StartCancelled, ms);
				ok = ok && !j.is_discarded() && j.value("reason", -1) == static_cast<int>(reason) && j.value("characterIds", Ids{}) == ids;
			}
			Check(ok, step + " StartCancelled reason " + std::to_string(static_cast<int>(reason)) + " for all");
			roomState(who, RoomState::Waiting, step);
		};
	const auto quietAll = [&](const std::vector<int>& who, const std::string& step)
		{
			bool ok = true;
			for (int i : who)
			{
				ok = !t.Next(i, 200) && ok;
			}
			Check(ok, step);
		};

	// 준비: B·C 입장, D는 신청만
	const nlohmann::json made = Request(t.P(A), C2S_CreateRoom, { {"title", "ready test"} }, S2C_CreateRoomResult);
	const uint64_t roomId = IsOk(made) ? made["room"].value("roomId", uint64_t{ 0 }) : 0;
	Check(IsOk(JoinApproved(t.P(B), t.P(A), roomId)) && IsOk(JoinApproved(t.P(C), t.P(A), roomId)), "0 B, C join");
	ExpectResult(t.P(D), Request(t.P(D), C2S_JoinRoom, { {"roomId", roomId} }, S2C_JoinRoomResult), static_cast<int>(RoomResult::JoinPending), "0 D request");
	for (int i : team)
	{
		Drain(t.P(i));
	}

	// 1) 묻는 동안: 다시 시작·입장 수락 거절, 잘못된 번호·연타 무시, 거절하면 취소
	ExpectResult(t.P(B), Request(t.P(B), C2S_StartRaid, none, S2C_StartRaidResult), static_cast<int>(StartRaidResult::NotHost), "1 member start -> NotHost");
	const uint64_t check1 = begin(team, "1");
	ExpectResult(t.P(A), Request(t.P(A), C2S_StartRaid, none, S2C_StartRaidResult), static_cast<int>(StartRaidResult::AlreadyStarting), "1 start twice -> AlreadyStarting");
	ExpectResult(t.P(A), Request(t.P(A), C2S_AnswerJoinRequest, { {"characterId", t.cids[D]}, {"accept", true} }, S2C_AnswerJoinResult), static_cast<int>(RoomResult::RoomInGame), "1 accept join during check -> RoomInGame");
	answer(B, check1 + 100, true);
	answer(D, check1, true);
	answer(A, check1, true);
	SendNoReply(t.P(B), C2S_ReadyResponse, { {"checkId", check1} });
	quietAll(team, "1 wrong checkId, outsider, host again, no accept field -> ignored");
	accepted(team, B, check1, "1");
	answer(B, check1, true);
	quietAll(team, "1 accept twice is not counted");
	Check(!RecvWithin(*t.raid, 100), "1 raid dedi is not allocated yet");
	answer(C, check1, false);
	cancelled(team, CancelReason::Declined, { t.cids[C] }, "1 C declines");
	answer(C, check1, true);
	quietAll(team, "1 late answer is ignored");

	// 2) 무응답
	const uint64_t check2 = begin(team, "2");
	Check(check2 != check1, "2 new checkId");
	answer(C, check1, true);
	quietAll(team, "2 answer to old check is ignored");
	accepted(team, B, check2, "2");
	cancelled(team, CancelReason::ReadyTimeout, { t.cids[C] }, "2 C no answer", acceptSec * 1000 + 3000);

	// 3) 묻는 동안 퇴장. 나간 본인도 취소를 받는다
	begin(team, "3");
	SendNoReply(t.P(C), C2S_LeaveRoom, none);
	cancelled(team, CancelReason::MemberLeft, { t.cids[C] }, "3 C leaves");
	Check(IsOk(take(C, S2C_LeaveRoomResult)), "3 C LeaveRoomResult");
	Check(MemberCount(take(A, S2C_RoomUpdate)) == 2 && MemberCount(take(B, S2C_RoomUpdate)) == 2, "3 two members left");

	// 4) 레이드 서버: 처음부터 없으면 묻지 않고, 묻는 동안 없어지면 취소
	const std::vector<int> pair = { A, B };
	t.SetRaid(DediState::InGame);
	const nlohmann::json noServer = Request(t.P(A), C2S_StartRaid, none, S2C_StartRaidResult);
	if (IsOk(noServer))
	{
		spdlog::warn("[ready] stop (raid launcher is usable on this PC)"); // 수락하지 않으므로 진짜 데디는 뜨지 않는다
		++g_partyFail;
		return;
	}
	ExpectResult(t.P(A), noServer, static_cast<int>(StartRaidResult::NoServerAvailable), "4 no server -> not asked");
	quietAll(pair, "4 no ReadyCheck");
	t.SetRaid(DediState::Idle);
	const uint64_t check4 = begin(pair, "4");
	t.SetRaid(DediState::InGame);
	accepted(pair, B, check4, "4");
	cancelled(pair, CancelReason::NoServer, {}, "4 server is gone after accept");
	t.SetRaid(DediState::Idle);

	// 5) 모두 수락 → 시작. 대기 중이던 신청(D)은 거절된다
	Check(IsOk(JoinApproved(t.P(C), t.P(A), roomId)), "5 C joins again");
	for (int i : team)
	{
		Drain(t.P(i));
	}
	const uint64_t check5 = begin(team, "5");
	accepted(team, C, check5, "5");
	Check(!RecvWithin(*t.raid, 100), "5 not allocated before everyone accepts");
	accepted(team, B, check5, "5");
	roomState(team, RoomState::Starting, "5");
	roomState(team, RoomState::Starting, "5 (join request removed)");
	ExpectResult(t.P(D), take(D, S2C_JoinRoomResult), static_cast<int>(RoomResult::RoomInGame), "5 D request -> RoomInGame");
	const auto arrive = [&](size_t players, const std::vector<int>& who, const std::string& step)
		{
			const nlohmann::json alloc = t.Quiet(*t.raid, S2D_Allocate);
			const bool ok = !alloc.is_discarded() && alloc["players"].size() == players;
			Check(ok, step + " Allocate for " + std::to_string(players));
			if (!ok)
			{
				return false;
			}
			SendNoReply(*t.raid, D2S_AllocateAck, { {"matchId", alloc["matchId"]}, {"ok", true} });
			bool traveled = true;
			for (int i : who)
			{
				traveled = !t.Quiet(t.P(i), S2C_TravelToRaid).is_discarded() && traveled;
			}
			Check(traveled, step + " TravelToRaid for all");
			t.SetRaid(DediState::InGame);
			roomState(who, RoomState::InGame, step);
			return traveled;
		};
	if (!arrive(3, team, "5"))
	{
		return;
	}

	// 6) 레이드 중 끊긴 오프라인 자리는 묻지 않는다. 묻는 동안 돌아오면 취소
	t.P(C).socket.close();
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	t.SetRaid(DediState::Idle);
	for (int i : pair)
	{
		Drain(t.P(i));
	}
	begin(pair, "6 offline C is not asked,");
	{
		asio::ip::tcp::resolver resolver(t.io);
		t.P(C).socket = asio::ip::tcp::socket(t.io);
		asio::connect(t.P(C).socket, resolver.resolve("127.0.0.1", "7777"));
		const bool ready = SetupPlayer(t.P(C), idPrefix + "C", pw)
			&& IsOk(Request(t.P(C), C2S_SelectCharacter, { {"characterId", t.cids[C]} }, S2C_SelectCharacterResult));
		Check(ready, "6 C logs in again");
		EnterTown(t.P(C));
	}
	cancelled(pair, CancelReason::MemberReturned, { t.cids[C] }, "6 C comes back");

	// 7) 혼자면 묻지 않고 바로 시작
	while (auto pkt = RecvQuiet(*t.raid, 100)) // C가 끊길 때 온 S2D_Kick을 비운다. 준비 확인 취소는 데디에 아무것도 보내지 않는다
	{
		Check(pkt->first == static_cast<uint16_t>(S2D_Kick), "7 raid dedi got only Kick");
	}
	t.Beat();
	const nlohmann::json solo = Request(t.P(D), C2S_CreateRoom, { {"title", "solo"} }, S2C_CreateRoomResult);
	Check(IsOk(solo), "7 D creates room");
	ExpectResult(t.P(D), Request(t.P(D), C2S_StartRaid, none, S2C_StartRaidResult), 0, "7 solo start -> Ok");
	arrive(1, { D }, "7 no ReadyCheck,");

	spdlog::info("[ready] done: {} failed", g_partyFail);
}

int main(int argc, char* argv[])
{
	// 사용법: dummy_client.exe [번호] [모드] [모드별 인자...]
	//   모드: normal(기본) | split | split6 | merge | oversize
	//         register <id> <password>
	//         login    <id> <password>
	//         loginecho <id> <password>   (로그인 → Echo 3번 → 재로그인 거절 확인)
	//         chars    <id> <password>   (로그인 → 캐릭터 목록)
	//         charsnologin               (로그인 없이 목록 요청 → 서버가 끊어야 정상)
	//         world    <id> <password>   (로그인 → 월드 목록·선택 검사 → 11초 대기 → 타임아웃 안 걸리는지)
	//         selectchar <id> <password> (5-A: 캐릭터 선택 거절·성공·변경 검사)
	//         room     <id> <password>   (5-B: 방 생성·목록. 두 번 돌려서 끊김 정리도 확인)
	//         party    <idPrefix> <password> (5-C: 계정 <prefix>A~E를 가입·로그인해 입장·퇴장·브로드캐스트·해산 검사)
	//         join     <idPrefix> <password> (4-7: 계정 <prefix>A~G로 입장 신청·수락·거절·취소·자동 거절 검사)
	//         search   <idPrefix> <password> (4-9: 계정 <prefix>x0~x51로 방 제목 검색, 목록 개수·크기 제한 검사)
	//         chat     <idPrefix> <password> (4-8: 계정 <prefix>A~D로 전체·파티·귓속말·도배 제한 검사. MatchServer 폴더에서 실행)
	//         match    <idPrefix> <password> (4-10: 계정 <prefix>A~G로 자동 매칭 신청·취소·수락·거절·무응답·이탈·레이드 시작 검사. raid.minMembersToStart 1 필요. MatchServer 폴더에서 실행)
	//         matchquick <idPrefix> <password> (4-10: 계정 <prefix>A~D로 빠른 매칭 전환 검사. 기본 설정이면 2분 넘게 걸림)
	//         clear    <idPrefix> <password> (4-12: 계정 <prefix>A~D로 클리어 기록·주간 제한 검사. 클리어 기록이 DB에 남는다. MatchServer 폴더에서 실행)
	//         clearcheck <idPrefix> <password> (4-12: clear 뒤 서버를 다시 켜고 같은 계정으로 실행)
	//         ready    <idPrefix> <password> (4-11: 계정 <prefix>A~D로 파티방 준비 확인 검사. raid.readyCheckSec > 0, minMembersToStart 1 필요. MatchServer 폴더에서 실행)
	//         dedi                        (1차-a: 데디 등록·하트비트·거절 7가지. MatchServer 폴더에서 실행, 약 25초)
	//         raid     <idPrefix> <password> (1차-b: 계정 <prefix>A~C로 시작 성공·거절·늦은 Ack·이탈·Ack 초과·데디 끊김. minMembersToStart<=2 필요)
	//   주의: 3-3부터 normal/split/merge는 로그인 없이 Echo를 보내므로 서버가 끊는 게 정상
	int clientNo = argc > 1 ? std::stoi(argv[1]) : 0;
	std::string mode = argc > 2 ? argv[2] : "normal";

	try
	{
		asio::io_context io;
		asio::ip::tcp::socket socket(io);
		asio::ip::tcp::resolver resolver(io);

		// 127.0.0.1:7777 -> endpoint로 바꾸고 연결.
		asio::connect(socket, resolver.resolve("127.0.0.1", "7777"));
		spdlog::info("[client {}] connected to server (my port {})", clientNo, socket.local_endpoint().port());

		if (mode == "normal")        RunNormal(socket, clientNo);
		else if (mode == "split")    RunSplit(socket, clientNo, 3);
		else if (mode == "split6")   RunSplit(socket, clientNo, 6);
		else if (mode == "merge")    RunMerge(socket, clientNo);
		else if (mode == "oversize") RunOversize(socket, clientNo);
		else if (mode == "register")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> register <id> <password>");
				return 1;
			}
			RunRegister(socket, clientNo, argv[3], argv[4]);
		}
		else if (mode == "login")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> login <id> <password>");
				return 1;
			}
			RunLogin(socket, clientNo, argv[3], argv[4]);
		}
		else if (mode == "loginecho")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> loginecho <id> <password>");
				return 1;
			}
			RunLoginEcho(socket, clientNo, argv[3], argv[4]);
		}
		else if (mode == "chars")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> chars <id> <password>");
				return 1;
			}
			RunChars(socket, clientNo, argv[3], argv[4]);
		}
		else if (mode == "charsnologin") RunCharsNoLogin(socket, clientNo);
		else if (mode == "world")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> world <id> <password>");
				return 1;
			}
			RunWorld(socket, clientNo, argv[3], argv[4]);
		}
		else if (mode == "selectchar")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> selectchar <id> <password>");
				return 1;
			}
			RunSelectChar(socket, clientNo, argv[3], argv[4]);
		}
		else if (mode == "room")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> room <id> <password>");
				return 1;
			}
			RunRoom(socket, clientNo, argv[3], argv[4]);
		}
		else if (mode == "party")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> party <idPrefix> <password>");
				return 1;
			}
			socket.close(); // party는 자기 연결 5개를 따로 만든다
			RunParty(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "join")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> join <idPrefix> <password>");
				return 1;
			}
			socket.close(); // join은 자기 연결 7개를 따로 만든다
			RunJoin(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "raid")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> raid <idPrefix> <password>");
				return 1;
			}
			socket.close(); // raid는 플레이어 3 + 데디 연결을 따로 만든다
			RunRaid(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "town")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> town <idPrefix> <password>");
				return 1;
			}
			socket.close(); // town은 플레이어 3 + 데디 연결을 따로 만든다
			RunTown(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "worlds")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> worlds <idPrefix> <password>");
				return 1;
			}
			socket.close(); // worlds는 플레이어 + 데디 연결을 따로 만든다
			RunWorlds(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "search")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> search <idPrefix> <password>");
				return 1;
			}
			socket.close(); // search는 자기 연결 52개를 따로 만든다
			RunSearch(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "chat")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> chat <idPrefix> <password>");
				return 1;
			}
			socket.close(); // chat은 플레이어 4 + 데디 연결을 따로 만든다
			RunChat(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "clear" || mode == "clearcheck")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> {} <idPrefix> <password>", mode);
				return 1;
			}
			socket.close(); // 플레이어 + 데디 연결을 따로 만든다
			RunClear(argv[3], argv[4], mode == "clearcheck");
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "ready")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> ready <idPrefix> <password>");
				return 1;
			}
			socket.close(); // 플레이어 + 데디 연결을 따로 만든다
			RunReady(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "match" || mode == "matchquick")
		{
			if (argc < 5)
			{
				spdlog::error("usage: dummy_client.exe <no> {} <idPrefix> <password>", mode);
				return 1;
			}
			socket.close(); // 플레이어 + 마을 데디 연결을 따로 만든다
			mode == "match" ? RunMatch(argv[3], argv[4]) : RunMatchQuick(argv[3], argv[4]);
			return g_partyFail == 0 ? 0 : 1;
		}
		else if (mode == "dedi")
		{
			socket.close(); // dedi는 자기 연결을 따로 만든다
			RunDedi();
			return g_partyFail == 0 ? 0 : 1;
		}
		else
		{
			spdlog::error("unknown mode: {} (normal|split|split6|merge|oversize|register|login|loginecho|chars|charsnologin|world|selectchar|room|party|join|raid|town|worlds|search|chat|match|matchquick|ready|dedi)", mode);
			return 1;
		}

		spdlog::info("[client {}] closing", clientNo);
	}
	catch (const std::exception& e)
	{
		spdlog::error("[client {}] client error: {}", clientNo, e.what());
		return 1;
	}
}
