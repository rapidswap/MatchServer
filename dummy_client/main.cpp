#include <spdlog/spdlog.h>
#include <asio.hpp>
#include "PacketDefs.h"
#include <chrono>
#include <cstring>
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
	Expect(clientNo, "select world 1 again", SendJsonAndPrint(socket, clientNo, PacketId::C2S_SelectWorld, { {"worldId", 1} }), AuthResult::InvalidRequest);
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
		else
		{
			spdlog::error("unknown mode: {} (normal|split|split6|merge|oversize|register|login|loginecho|chars|charsnologin|world|selectchar|room)", mode);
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
