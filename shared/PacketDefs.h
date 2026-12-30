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
	S2C_CharacterListResult		= 21, // 고른 월드의 캐릭터만 (처음이면 4개를 만든다). 월드를 고르기 전이면 모든 월드. slot 오름차순, 실패면 result만.
								  // {"result":0, "characters":[{"characterId":1,"worldId":1,"slot":0,"classId":1,"name":"...","level":1}]}
	C2S_SelectCharacter			= 22, // {"characterId":1} InWorld + 위치 None + 방 없음일 때만 (처음 고르기). 마을 안(InTown)이면 거절 -> 24를 쓴다
	S2C_SelectCharacterResult	= 23, // 성공 {"result":0,"characterId":1,"switchedInTown":false}, 실패 시 reason(문자열)은 선택
	C2S_SwitchCharacter			= 24, // {"characterId":2,"switchRequestId":1}  마을 안(InTown)에서만. switchRequestId는 1~int32 최대의 양의 정수 (클라가 정한 거래 번호)
									  // 방 없음/Waiting이고 내 다른 캐릭터(같은 월드)만. 서버가 도착을 확인하기 전에는 이전 캐릭터를 마을에서 내보내지 않는다. 파티는 승인 시 떠난다(복구해도 되돌리지 않음)
	S2C_SwitchCharacterResult	= 25, // {"switchRequestId":1,"stage":"...","characterId":2} stage는 아래 중 하나
									  // "accepted": characterId=대상. 어떤 Travel보다 먼저.  "rejected": characterId=대상(잘못된 요청이면 0), reason(문자열) 선택. 이동·변경 없음
									  // "recovering": characterId=이전 캐릭터, townReason(숫자, TownEnterFailReason) 선택. 곧 이전 캐릭터의 S2C_TravelToTown이 온다
									  // "completed": characterId=실제로 도착한 캐릭터, restored(bool: 이전 캐릭터로 복구되어 도착했으면 true)
									  // "failed": characterId=이전 캐릭터, keptPrevious(bool: 아직 이전 마을에 연결되어 있음), townReason(숫자) 선택. 거래 끝
									  // 같은 거래의 S2C_TravelToTown/S2C_TravelToRaid에는 switchRequestId와 characterId가 같이 실린다

	// 월드 선택 (LoggedIn에서만 선택 가능, 선택하면 InWorld)
	C2S_WorldList				= 30, // 본문 없음.
	S2C_WorldList				= 31, // {"result":0, "worlds":[{"worldId":1, "name":"루페온", "population":3, "characterCount":4}]}  characterCount는 내 캐릭터 수 (DB 실패면 빠진다)
	C2S_SelectWorld				= 32, // {"worldId":1}
	S2C_SelectWorldResult		= 33, // {"result":0, "worldId":1}  (실패면 result만. 없는 월드·이미 선택함 → InvalidRequest)

	// 방 (InWorld + 캐릭터 선택 후, 파티방은 월드 공용이라 월드로 거르지 않는다.)
	C2S_RoomList				= 40, // {"keyword":"..."} 선택, 0~64바이트(UTF-8). 없거나 비면 전체. 목록은 InWorld면 받을 수 있다 (캐릭터 선택 전이어도)
	S2C_RoomListResult			= 41, // {"result":0, "rooms":[{"roomId":1,"title":"...","hostName":"...","memberCount":1, "maxMembers":4}]}
	C2S_CreateRoom				= 42, // {"title":"..."} (1~64바이트).
	S2C_CreateRoomResult		= 43, // {"result":0, "room":{"roomId":1,"title":"...","state":0,"maxMembers":4,
	                                  // "members":[{"characterId":21,"name":"...","classId":1,"level":1,"worldId":1,"isHost":true}],
	                                  // "joinRequests":[{"characterId":22,"name":"...","classId":1,"level":1,"worldId":1}]}}
	
	C2S_JoinRoom				= 44, // {"roomId":1}
	S2C_JoinRoomResult			= 45, // {"result":0,"roomId":1,"room":{...}}  room은 Ok일 때만. 신청하면 13(대기 중)이 먼저 오고, 나중에 0 또는 거절 사유가 온다
	C2S_LeaveRoom				= 46,
	S2C_LeaveRoomResult			= 47, // {"result":0}  (방에 없으면 1)
	S2C_RoomUpdate				= 48, // {"room":{...}}  인원·입장 신청이 바뀌면 "남아 있는 다른 멤버"에게. 요청한 본인은 Result로 받는다
	S2C_RoomClosed				= 49, // {"roomId":1}  방장이 나가서 해산됨 → 남은 멤버에게. 받은 클라는 방 밖 상태로

	// 레이드 시작 (방장만).
	C2S_StartRaid				= 50, // 본문 없음
	S2C_StartRaidResult			= 51, // {"result":0}  방장에게만. Ok는 "시작 처리를 시작했다" (이후 실패는 StartCancelled)
									  // RaidLocked면 {"result":24,"characterIds":[21],"resetInSec":3600}: 이번 주에 이미 깬 멤버, 초기화까지 남은 초

	// 준비 확인. 서버 설정 raid.readyCheckSec가 0이면 쓰지 않고 바로 시작한다. 방장은 시작을 누른 것이 수락이다.
	S2C_ReadyCheck				= 52, // {"checkId":1,"acceptSec":20,"members":[21,22],"accepted":[21]}  캐릭터 ID. 방 멤버 전원, 수락 창을 띄운다
	C2S_ReadyResponse			= 53, // {"checkId":1,"accept":true}  지금 창의 checkId가 아니면 무시한다 (응답 없음)
	S2C_ReadyState				= 54, // {"checkId":1,"characterId":22}  누가 수락할 때마다 전원에게. 거절은 55로 끝난다
	S2C_StartCancelled			= 55, // {"reason":1,"characterIds":[22]}  방 멤버 전원 (CancelReason). characterIds는 준비 확인이 취소됐을 때만: 거절·무응답·이탈한 사람
	S2C_TravelToRaid			= 56, // {"address":"host:port","ticket":"...","matchId":1}  각자 자기 티켓만. 캐릭터 전환 중 재입장이면 "switchRequestId","characterId"도
	// 57: S2C_RaidEnded (3차)
	S2C_RaidCleared				= 58, // {"matchId":1,"firstClear":true,"record":{"clearedAt":1797973200,"members":[{"characterId":21,"name":"...","classId":1}]}}
									  // 클리어를 DB에 저장한 뒤, 그 레이드 안에 있는 사람에게. firstClear: 이번이 전 서버 최초. record: 최초 클리어 기록 (저장 실패면 없음)

	S2C_TravelToTown			= 60, // {"address":"ip:port","ticket":"..."}  캐릭터 전환 중이면 "switchRequestId","characterId"도 (복구 포함)
	S2C_TownEnterFailed			= 61, // {"reason":1} -> 1 NoServer, 2 ServerFailed, 3 TimeOut. 캐릭터 전환 중에는 보내지 않고 25(recovering/failed)로 알린다
	C2S_TownEnterFailed			= 62, // 본문 없음(일반) 또는 {"switchRequestId":1,"characterId":2} (전환 중 이동 실패 보고). 전환 중에는 현재 거래와 다른/태그 없는 보고를 무시한다
	C2S_LeaveRaid				= 63,
	C2S_EnterTown				= 64, //  캐릭터 선택 후 마을 입장 요청 -> TravelToTown 또는 TownEnterFailed.	

	// 방 입장 요청 (방장 승인제). 신청은 C2S_JoinRoom(44), 신청자가 받는 결과는 전부 S2C_JoinRoomResult(45).
	// 대기 목록은 방 JSON의 "joinRequests"로 방 전원에게 간다 (S2C_RoomUpdate).
	C2S_AnswerJoinRequest		= 70, // {"characterId":1,"accept":true}  방장만
	S2C_AnswerJoinResult		= 71, // {"result":0,"characterId":1}
	C2S_CancelJoinRequest		= 72, // {"roomId":1}
	S2C_CancelJoinResult		= 73, // {"result":0,"roomId":1}


	// 채팅. 보낸 사람의 이름은 서버가 세션에서 붙인다. (클라가 보낸 값을 믿지 않는다).
	C2S_Chat					= 80, // {"channel":0,"text":"...","targetName":"..."}  text 1~300바이트. targetName은 귓속말만
	S2C_Chat					= 81, // {"channel":0,"characterId":1,"name":"...","text":"...","targetName":"..."}  받는 사람 + 보낸 본인
	S2C_ChatResult				= 82, // {"result":4,"channel":0,"retryAfterMs":1200}  실패했을 때만. retryAfterMs는 TooFast만

	// 자동 매칭 (혼자만). 대기열·수락 확인은 서버가 관리한다.
	C2S_StartMatching			= 90, // 본문 없음. 마을 안, 방 없음일 때만
	S2C_MatchingFailed			= 91, // {"result":1}  신청·취소·수락이 거절됐을 때만 (MatchingResult). RaidLocked면 "resetInSec"도
	C2S_CancelMatching			= 92, // 본문 없음. 대기 중일 때만 (수락 창에서는 95로 거절)
	S2C_MatchingState			= 93, // {"state":1,"mode":0,"waitedSec":12,"reason":0}  내 매칭 상태가 바뀔 때. mode·waitedSec은 Queued만. 수락 창(ReadyCheck)은 94가 대신한다
	S2C_MatchFound				= 94, // {"checkId":1,"acceptSec":20,"total":4}  수락 창을 띄운다
	C2S_AnswerMatch				= 95, // {"checkId":1,"accept":true}
	S2C_MatchAccepted			= 96, // {"checkId":1,"accepted":2,"total":4}  누가 수락할 때마다 4명에게

	// 100 ~ 199: 데디 -> 서버.
	D2S_Register				= 100, // {"instanceId","ip","port","build","key","role":"raid|town","worldId":0(선택, town만 0이 아닐 수 있음)}
	                                   // "launchId":1 (선택, raid만): 실행 인자 -LaunchId 값 그대로. 없거나 0이면 포트로 찾는다 (수동 실행, 옛 빌드)
	                                   // 연결의 첫 패킷이어야 한다. key가 틀리면 응답 없이 끊는다.
	D2S_Status					= 101, // {"state":0,"players":0,"phase":0}  2초마다 (하트비트 겸용). 6초 동안 없으면 끊는다. phase: 레이드 전투 중 1, 정비소 0 (없으면 1)
	D2S_Result					= 102, // {"matchId":1,"result":0}
	D2S_AllocateAck				= 103, // {"matchId":1,"ok":true}  Allocate를 받고 티켓을 저장한 뒤
	D2S_ExpectAck				= 104, // {"characterId":1,"ok":true,"ticket":"..."}  ticket(선택): S2D_ExpectPlayer로 받은 값을 실패 응답(ok:false)에도 그대로 되돌린다.
		                                   // 캐릭터 전환 중(마을·레이드 재입장)에는 필수이고 현재 대기 중인 티켓과 같아야 한다. 일반 흐름은 생략할 수 있지만 보내면 비교한다. 다르면 무시.
	D2S_PlayerJoined			= 105, // {"characterId":1}
	D2S_PlayerLeft				= 106, // {"characterId":1, "pos":{"x":0,"y":0,"z":0,"yaw":0}}  pos는 선택(town만): 퇴장 위치 → DB 저장 (4-4)
	D2S_PlayerPos				= 107, // {"characterId":1, "pos":{...}} town만. 위치 저장 전용: 킥으로 나갈 때 (4-4)

	// 200 ~ 299: 서버 -> 데디.
	S2D_RegisterAck				= 200, // {"serverId":1}
	S2D_Allocate				= 201, // {"matchId":1,"roomId":1,"expireSec":30,"players":[{"characterId":1,"ticket":"...","name":"...","classId":1}]}
	S2D_Kick					= 202, // {"characterId":1,"reason":1}
	S2D_Cancel					= 203, // {"matchId":1}  시작 처리 중 취소 → 티켓 폐기, Idle로
	S2D_ExpectPlayer			= 204, // {"ticket","characterId", "accountId", "classId", "name", "expireSec":30, "roomId":0(0 = 방 없음),
	                                   //  "pos":{...}(선택, town: 저장 위치), "raidReturn":true(선택, town: 레이드 복귀 → RaidReturn TargetPoint)}
	S2D_RoomChanged				= 205, // {"characterId":1,"roomId":0}  town만: 마을에 있는 동안 방이 바뀜 (0 = 방 없음). 데디가 PartyId로 쓴다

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
	Ok						= 0,
	InvalidRequest			= 1, // 월드·캐릭터 안 고름, 이미 방에 있음, 제목 길이
	ServerError				= 5,
	RoomNotFound			= 10, // 5-C
	RoomFull				= 11, // 5-C
	RoomInGame				= 12, // 시작 중, 레이드 중인 방에 입장.
	JoinPending				= 13, // 신청 접수, 방장 응답 대기 중.
	JoinRejected			= 14, // 방장이 거절.
	TooManyJoinRequests		= 15, // 동시 신청 3개 초과, 또는 방의 대기 목록이 가득 참.
	JoinRequestNotFound		= 16, // 수락·거절·취소할 신청이 없음 (이미 취소했거나 끊김).
};

enum class ChatChannel : uint8_t
{
	All						= 0, // 지금 있는 곳: 같은 월드의 마을, 또는 같은 레이드.
	Party					= 1, // 같은 방.
	Whisper					= 2, // 이름으로 찾은 접속자 한 명.
};

enum class ChatResult : uint8_t
{
	InvalidRequest			= 1, // 빈 글, 300바이트 초과, 제어 문자, 나에게 귓속말, 보낼 수 없는 상태(로딩 중 전체 채팅 등).
	NotInParty				= 2, 
	TargetNotFound			= 3, // 없는 이름, 접속 안 함(구분하지 않음).
	TooFast					= 4, // 도배 제한. retryAfterMs 뒤에 다시 보낼 수 있다.
};

enum class MatchingState : uint8_t
{
	None					= 0, // 매칭 안함.
	Queued					= 1, // 대기 중.
	ReadyCheck				= 2, // 4명이 모여 수락을 기다림.
};

enum class MatchingMode : uint8_t
{
	Custom					= 0, // 맞춤 매칭: 홀리나이트 정확히 1명.
	Quick					= 1, // 빠른 매칭: 2분이 지나서 클래스 제한 없이.
};

enum class MatchingResult : uint8_t
{
	InvalidRequest			= 1, // 마을 밖, 방에 있음, 이미 매칭 중, 취소할 매칭이 없음.
	CheckExpired			= 2, // 이미 끝난 수락 확인에 답함.
	RaidLocked				= 3, // 이번 주에 이미 클리어함.
};

// S2C_MatchingState가 온 이유.
enum class MatchingReason : uint8_t
{
	Requested				= 0, // 내가 신청함. 또는 맞춤 -> 빠른으로 바뀜.
	Cancelled				= 1, // 내가 취소하거나 거절함.
	AcceptTimeout			= 2, // 20초 안에 답하지 않음.
	OtherDeclined			= 3, // 다른 사람 때문에 무산 -> 다시 대기.
	ServerFailed			= 4, // 레이드 서버를 못 구함 -> 다시 대기.
	Unavailable				= 5, // 마을을 나감 등으로 매칭이 풀림.
	Started					= 6, // 모두 수락 -> 레이드 시작.
};

// 데디 상태. 언리얼 데디 쪽과 번호를 맞춘다.(D2S_Status의 "state").
enum class DediState : uint8_t
{
	Idle					= 0, // 비어있음, 할당 가능.
	Reserved				= 1, // 서버가 할당을 보냄, 데디 Ack 대기 (서버만 쓰는 상태).
	WaitingForPlayers		= 2, // Ack함, 플레이어 도착 대기 (도착 게이트).
	InGame					= 3, // 레이드 진행 중.
};

// 방 상태 (방 JSON의 "state"). 언리얼과 번호를 맞춘다.
enum class RoomState : uint8_t
{
	Waiting					= 0, // 모집 중.
	ReadyCheck				= 1, // 방장이 시작을 눌러 멤버의 수락을 기다림.
	Starting				= 2, // 데디 할당 ~ 전원 도착 전.
	InGame					= 3, // 레이드 진행 중.
};

enum class StartRaidResult : uint8_t
{
	Ok						= 0,
	InvalidRequest			= 1, // 방에 없음.
	ServerError				= 5,
	NotHost					= 20,
	NotEnoughMembers		= 21, // 인원 < minMembersToStart.
	AlreadyStarting			= 22, // 방이 Waiting이 아님.
	NoServerAvailable		= 23, // 빈 데디 없음.
	RaidLocked				= 24, // 이번 주에 이미 클리어한 멤버가 있음 (수요일 06시 초기화).
};

enum class CancelReason : uint8_t
{
	MemberLeft				= 1, // 시작 중 멤버 이탈·끊김.
	ServerFailed			= 2, // 데디 거절·Ack 초과·데디 끊김.
	PlayersMissing			= 3, // 70초 안에 전원 도착 안함.
	ReadyTimeout			= 4, // 준비 확인: 제한 시간 안에 답하지 않은 사람이 있음.
	Declined				= 5, // 준비 확인: 거절한 사람이 있음.
	NoServer				= 6, // 모두 수락했는데 빈 레이드 서버가 없어짐.
	MemberReturned			= 7, // 준비 확인 중 오프라인 멤버가 돌아옴. 묻지 않은 사람을 데려가지 않도록 취소한다.
};

// 데디 역할. D2S_Register의 "role" 문자열을 서버 안에서는 이걸로 들고 있는다.
enum class DediRole :uint8_t
{
	Raid					= 0, // 매치 단위 할당 (allocate).
	Town					= 1, // 상시 실행, 플레이어 단위 입장(ExpectPlayer)
};

enum class TownEnterFailReason : uint8_t
{
	NoServer				= 1, // 등록된 마을 데디 없음.
	ServerFailed			= 2, // 거절,Ack 5초 초과,데디 끊김.
	TimeOut					= 3, // 티켓 받고 30초안에 도착 안 함.
	InvalidRequest			= 4, // 캐릭터 미선택, 방 안, 이미 이동 중.
};

enum class KickReason : uint8_t
{
	DuplicateLogin			= 1, // 같은 계정이 다른 곳에서 로그인.
	Disconnected			= 2, // MatchServer TCP가 끊김.
};