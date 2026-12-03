#pragma once
#include <cstdint>

constexpr uint16_t kServerPort = 7777;
// 16KB 넘으면 종료.
constexpr uint16_t kMaxBodySize = 16 * 1024;

#pragma pack(push,1)
struct PacketHeader
{
	uint16_t bodyLen;
	uint16_t id;
};

#pragma pack(pop)

constexpr uint16_t kHeaderSize = sizeof(PacketHeader);
static_assert(kHeaderSize == 4);

enum class PacketId : uint16_t
{
	// 0 ~ 99:  클라 <-> 서버
	C2S_Echo					= 1,
	S2C_Echo					= 2,

	C2S_Register				= 10,  // {"id":"...", "password":"..."}
	S2C_RegisterResult			= 11,  // {"result":0}
	C2S_Login					= 12,  // {"id":"...", "password":"..."}
	S2C_LoginResult				= 13,  // {"result":0, "accountId":1}  (성공일 때만 accountId)

	// 로그인 후 (LoggedIn에서만 받음).
	C2S_CharacterList			= 20, // 계정은 세션의 accountId로 판단 (클라에서 보낸 값을 믿지 않는다).
	S2C_CharacterListResult		= 21, // slot 오름차순, 실패면 result만.
								  // {"result":0, "characters":[{"characterId":1,"slot":0,"classId":1,"name":"...","level":1}]}
	C2S_SelectCharacter			= 22, // {"characterId":1}  InWorld에서만. 방에 들어가 있으면 거절
	S2C_SelectCharacterResult	= 23, // {"result":0, "characterId":1}  (남의 캐릭터·없는 캐릭터 → InvalidRequest)

	// 월드 선택 (LoggedIn에서만 선택 가능, 선택하면 InWorld)
	C2S_WorldList				= 30, // 본문 없음.
	S2C_WorldList				= 31, // {"result":0, "worlds":[{"worldId":1, "name":"루페온", "population":3}]}
	C2S_SelectWorld				= 32, // {"worldId":1}
	S2C_SelectWorldResult		= 33, // {"result":0, "worldId":1}  (실패면 result만. 없는 월드·이미 선택함 → InvalidRequest)

	// 방 (InWorld + 캐릭터 선택 후, 파티방은 월드 공용이라 월드로 거르지 않는다.)
	C2S_RoomList				= 40, // 본문 없음. 목록은 InWorld면 받을 수 있다 (캐릭터 선택 전이어도)
	S2C_RoomListResult			= 41, // {"result":0, "rooms":[{"roomId":1,"title":"...","hostName":"...","memberCount":1, "maxMembers":4}]}
	C2S_CreateRoom				= 42, // {"title":"..."} (1~64바이트).
	S2C_CreateRoomResult		= 43, // {"result":0, "room":{"roomId":1,"title":"...","maxMembers":4,
	                                  // "members":[{"characterId":21,"name":"...","classId":1,"level":1,"worldId":1,"isHost":true}]}}
	
	C2S_JoinRoom				= 44, // {"roomId":1}
	S2C_JoinRoomResult			= 45, // {"result":0, "room":{...}}  (실패: 1 상태·필드, 10 없는 방, 11 꽉 참)
	C2S_LeaveRoom				= 46,
	S2C_LeaveRoomResult			= 47, // {"result":0}  (방에 없으면 1)
	S2C_RoomUpdate				= 48, // {"room":{...}}  인원이 바뀌면 "남아 있는 다른 멤버"에게. 요청한 본인은 Result로 받는다
	S2C_RoomClosed				= 49, // {"roomId":1}  방장이 나가서 해산됨 → 남은 멤버에게. 받은 클라는 방 밖 상태로

	// 100 ~ 199: 데디 -> 서버 
	D2S_Register				= 100,
	D2S_Status					= 101,
	D2S_Result					= 102,

	// 200 ~ 299: 서버 -> 데디
	S2D_RegisterAck				= 200,
	S2D_Allocate				= 201,
};

enum class AuthResult : uint8_t
{
	Ok						= 0,
	InvalidRequest			= 1, // 필드 누락, 타입 불일치, 길이 초과 (JSON 자체가 깨지면 응답 없이 연결 종료)
	IdTaken					= 2, // 가입: 이미 있는 아이디.
	NicknameTaken			= 3, // 사용 안 함 (2026-11-29 계정 닉네임 제거). 언리얼 enum과 번호를 맞추려고 비워 둔다
	WrongCredentials		= 4, // 로그인: ID가 없거나 비밀번호가 틀림 (구분 안함)
	ServerError				= 5, // DB 오류 등
};

enum class RoomResult : uint8_t
{
	Ok = 0,
	InvalidRequest = 1, // 월드·캐릭터 안 고름, 이미 방에 있음, 제목 길이
	ServerError = 5,
	RoomNotFound = 10, // 5-C
	RoomFull = 11, // 5-C
};