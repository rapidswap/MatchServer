# 설계 문서

## 1. 전체 구조

- **외부 인증 서비스(EOS 등)는 쓰지 않는다** (2026-11-19 결정). 계정, 로그인, 방, 데디 할당을 모두 직접 만든다.
  - 이유: 계정 DB, 비밀번호 해시, 로그인 세션, 서버 권한 보상 저장까지 서버 파트에서 직접 설명할 수 있어야 한다
- **TCP 매칭 서버 (이 저장소)**: 회원가입/로그인(MySQL 계정 DB), 로그인 세션 확립, 플레이어 정보, 방, 데디 서버 관리/할당
- **MySQL**: 계정, 플레이어 정보, (이후) 보상/전적. TCP 서버만 접속한다. 클라와 데디 서버는 DB에 직접 붙지 않는다
- **언리얼 데디케이티드 서버**: 실제 게임(리플리케이션, 게임 로직). 게임 로직은 클라 팀원이 담당
- 리슨 서버가 아니라 데디 서버를 쓴다. 이유: 매칭 후 접속할 고정 주소가 필요, 서버 권한/검증, 방장 이탈 시 게임 종료 문제

## 2. 역할 분담

- 서버 파트(사용자): TCP 서버, 데디 서버와 TCP 서버 연동(상태 보고, 입장 티켓 검증, 결과 보고)
- 클라 파트(팀원): 데디 서버 접속 이후의 게임 전체, 로비/로그인/방 UI. 서버 권한 구조(서버가 판정, 클라는 요청/표시)로 만들 것
- 서버 쪽은 클라가 쓸 수 있게 `Login()`, `CreateRoom()`, `RequestMatch()` 같은 함수와 결과 이벤트로 감싼 언리얼용 클라이언트 래퍼를 제공한다
- 팀에 공유하는 것은 패킷 정의와 클라용 래퍼뿐. 서버 내부 코드는 이 저장소에서 사용자가 관리한다

## 3. 로그인 흐름

ID + 비밀번호, MySQL 계정 DB (2026-11-19 결정, M1에 포함).

1. 클라가 TCP 서버에 연결한다. 이 시점의 Session은 "로그인 전" 상태라 회원가입/로그인 패킷만 받는다
2. 회원가입: `C2S_Register(id, password)` -> 서버가 salt를 만들어 비밀번호를 해시하고 `accounts`에 INSERT -> `S2C_RegisterResult`
3. 로그인: `C2S_Login(id, password)` -> 서버가 `accounts`에서 해시를 읽어 대조 -> `S2C_LoginResult(성공, 플레이어 정보)`
4. 성공하면 계정을 Session에 붙이고(SessionManager), 이후부터 방 요청을 받는다
5. 일정 시간(예: 10초) 안에 로그인하지 않으면 서버가 끊는다

- **DB 쿼리는 로직 스레드에서 직접 하지 않는다.** 쿼리는 블로킹이라 로직 스레드가 멈추면 모든 유저가 멈춘다.
  로직 스레드 -> DB 스레드(전용 io_context 또는 큐)로 요청을 넘기고, 결과를 다시 로직 스레드로 post한다
- 비밀번호는 평문 저장 금지. salt + 느린 해시(argon2/bcrypt 계열, 예: libsodium `crypto_pwhash`)로 저장한다
- 로그인 실패 응답은 "ID 없음"과 "비밀번호 틀림"을 구분하지 않는다 (계정 존재 여부 노출 방지)
- SQL은 prepared statement로만 실행한다 (SQL 인젝션 방지)
- 비밀번호가 TCP 평문으로 오간다. M1은 LAN/로컬 시연이라 허용하고, 이후 TLS 적용을 검토한다
- DB 접속 정보는 커밋하지 않는 로컬 설정 파일(`config/local*.json` 등)에서 읽는다
- 중복 로그인 정책(기존 연결을 끊는다), 재접속, 로그아웃 시 저장, 연결 끊긴 유저의 방 정리가 필요하다

테이블 (실제 정의는 `db/migrations/V###__*.sql`, 적용은 `db/migrate.ps1`):
```sql
CREATE TABLE accounts (
  account_id    BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  login_id      VARCHAR(32)  NOT NULL UNIQUE,
  password_hash VARCHAR(128) NOT NULL,   -- salt와 파라미터를 포함한 해시 문자열
  created_at    DATETIME     NOT NULL DEFAULT CURRENT_TIMESTAMP,
  last_login_at DATETIME     NULL
);
```
- 2026-11-29: 계정 닉네임(`nickname`) 제거 (V003). 가입은 ID + 비밀번호만 받고, 화면에 보이는 이름은 캐릭터 이름이다
  - `AuthResult::NicknameTaken = 3`은 언리얼 enum과 번호를 맞추려고 지우지 않고 비워 둔다 (번호 재사용 금지)
  - 서버는 `nickname` 필드를 무시하므로 서버를 먼저 배포하고 언리얼을 나중에 바꿔도 가입이 깨지지 않는다
- 2026-12-18: 캐릭터 위치 테이블 `character_positions` 추가 (V004, 4-4). 키 `(character_id, zone_id)`, 값 `x`·`y`·`z`·`yaw` (FLOAT). `zone_id` 1 = 마을. 행이 없으면 저장 위치 없음
  - 읽기는 `ListCharacters`의 `LEFT JOIN ... ON ... AND zone_id = 1`, 쓰기는 `SaveTownPosition`(`INSERT ... ON DUPLICATE KEY UPDATE`)
- 2026-12-28: 레이드 클리어 기록 `raid_clears`, `raid_clear_members` 추가 (V005, 4-12)
- 2026-12-29: 월드별 캐릭터 `characters.world_id` 추가 (V006, 4-3). `UNIQUE(account_id, world_id, slot)`. 기존 캐릭터는 월드 1

## 4. 데디 서버 연동

데디 서버가 TCP 서버에 클라이언트처럼 접속해 연결을 유지한다.

1. 데디 서버 시작 -> `D2S_Register` (instanceId, role, ip, port, build, key). role은 `raid`/`town` (4-2)
2. 2초마다 `D2S_Status` (Idle/InGame, 인원, 레이드 전투 여부 `phase`). 하트비트 겸용, 6초 이상 없으면 죽은 서버로 제거
3. 매칭 성사 -> TCP 서버가 빈 서버를 골라 `S2D_Allocate` (matchId, 플레이어별 1회용 티켓)를 데디 서버에 **먼저** 전달
4. 동시에 클라에게 `서버 주소 + 본인 티켓` 전달 -> 클라가 `ClientTravel("IP:Port?Ticket=xxx")`
5. 데디 서버 GameMode::PreLogin에서 받아둔 티켓과 대조, 없으면 입장 거부
6. 게임 종료 -> `D2S_Result` -> TCP 서버가 MMR/전적 저장, 서버를 Idle로 복귀
- 티켓을 미리 내려주는 이유: PreLogin에서 TCP 서버 왕복(비동기 대기) 없이 즉시 판단
- 연결이 끊기면 데디 서버가 3초마다 재접속하고 매번 Register를 다시 보낸다 (어느 쪽이 재시작해도 복구)
- 할당 직후 하트비트 전 중복 할당을 막기 위해 Reserved 상태를 둔다
- 테스트 모드: 데디 서버를 `-NoAuth`로 실행하면 TCP 연결/티켓 검사를 생략 (계획, 미구현). 현재 언리얼은 에디터 빌드(`WITH_EDITOR`)에서만 티켓 없는 접속을 허용한다 (`AEKGameModeBase::PreLogin`)
- 티켓에는 만료 시간(약 30초)을 둔다

### 4-1. 레이드 시작 설계 (6단계, 2026-12-04 확정)

방장이 시작 → 서버가 데디 할당 → 데디 수락 → 클라 이동 → 데디 PreLogin 티켓 검사 → 전원 도착 시 레이드 시작.
각 결정 아래 `→`는 그렇게 정한 이유다.

#### 결정

- 데디 준비: 최종은 요청 때 프로세스 실행(A2). 1차는 데디 1개를 손으로 켜 두고 같은 등록 프로토콜로 붙인다
  → A2 = "등록·할당 프로토콜 + 프로세스 실행기"다. 프로토콜은 A1과 같으니 먼저 만들고, 실행기(포트 배정·부팅 대기·종료 정리·서버 빌드 필요)는 4차로 미룬다
- 티켓: 데디에게 먼저 전달(B1), 데디의 `D2S_AllocateAck`를 받은 뒤에 클라에게 보낸다(C2)
  → PreLogin은 동기 함수라 서버 왕복을 기다릴 수 없다. Ack를 기다리면 "클라가 데디보다 먼저 도착해서 거절"이 생기지 않는다
- 티켓은 `ticket → characterId`로 묶는다. 클라는 `?Ticket=..?CharacterId=..`로 접속하고, PreLogin은 존재·일치·만료를 보고 통과하면 즉시 삭제한다
  → 남의 티켓은 CharacterId가 안 맞아 막히고, 같은 티켓 재사용은 이미 지워져 막힌다. 거절은 PreLogin 에러 문자열로 끝 (월드 입장 전이라 따로 끊을 대상이 없고, 클라는 NetworkFailure로 메시지를 받는다)
  → 나중 주의: 재접속·관전은 1회용 티켓과 충돌한다 → 서버가 새 티켓을 재발급하는 흐름이 따로 필요
- 시작 조건: 방장만, 인원 ≥ `minMembersToStart`(설정값, 기본 4, 개발 1), 전원 준비 확인(2차)
  → 레이드는 4인 콘텐츠지만 4인 고정이면 클라 2개로 테스트할 수 없다
- 준비 확인: 방장이 시작을 누르면 전원에게 수락 창, 제한 시간 안에 안 누른 사람 이름을 표시 (로스트아크 방식)
  → 상시 토글보다 "지금 시작한다"는 순간이 분명하고, 누가 막고 있는지 바로 보인다
- 전원 도착 게이트: 데디는 티켓 목록 인원이 모두 PostLogin해야 레이드(보스·타이머)를 시작한다. 60초 안에 다 안 오면 Aborted
  → 나머지끼리 시작하지 않는다는 규칙을 서버 권한으로 강제한다. 게이트는 공용 `AEKGameModeBase`에 두고 RaidGameMode(세진)와 협의
- 방은 레이드 중에도 유지한다. 방 JSON에 `state`(Waiting, ReadyCheck, Starting, InGame)
  → 레이드 후 같은 파티로 파티창에 돌아와야 한다. 세션에 별도 상태를 두지 않고 `roomId` → 방 `state`로 판단 (같은 정보를 두 곳에 두면 어긋난다)
- 시작 처리 중(ReadyCheck/Starting) 퇴장은 막지 않고 시작을 취소한다: `S2D_Cancel` → 데디 Idle, 티켓 폐기, 방 Waiting, `S2C_StartCancelled{MemberLeft}`
  → 끊김은 거절할 수 없고, 의도적 퇴장을 서버가 막으면 UI와 상태가 어긋난다. 대신 UI가 그동안 퇴장 버튼을 비활성화
- Starting/InGame 방에 입장 요청은 거절 (`RoomResult::RoomInGame = 12`)
  → 할당된 티켓 수와 방 인원이 어긋나면 안 된다
- 방장이 나가면 해산이 아니라 방장 위임 (다음 멤버에게). 해산은 마지막 사람이 나갈 때만 (3차, 기존 5-C 규칙 변경. 2026-12-15 구현: 위임 대상은 `members.front()`, 입장 순서)
  → "방 유지"와 충돌한다. 레이드 중 방장이 튕겼다고 파티 전체가 흩어지면 안 된다
- 레이드 중 한 명이 튕기면(데디가 감지 → `D2S_PlayerLeft`) 지금은 레이드 종료 → 전원 파티창으로 (`S2C_RaidEnded`)
  → 최종 목표(남은 사람 진행, 복귀 시 관전, 재시도 전 대기)는 재접속 티켓이 필요해서 나중에
- 복귀 위치: L_Town + 파티창. 마을 데디가 없으면 L_Login부터
  → 레이드 후 자연스러운 위치는 마을이다. 마을 데디는 M1 이후라 그 전에는 갈 곳이 없으면 로그인으로
- 빈 데디가 없을 때: `StartRaidResult = NoServerAvailable`, 방은 Waiting 그대로, UI "서버 혼잡". 실행기 이후의 "최대 수 도달"·"실행 실패"도 같은 코드 (로그만 구분)
  → 클라 입장에서는 셋 다 "지금 못 들어감"이라 처리가 같다. 대기열은 M3 이후 Could
- 데디가 죽음(TCP 끊김·하트비트 6초): 서버가 감지 → 방에 `ServerFailed`(취소 또는 RaidEnded), 방 Waiting. 클라는 언리얼 TravelFailure/NetworkFailure로 따로 감지
  → 죽은 프로세스는 에러를 보낼 수 없다. 감지 신호가 서버 쪽과 클라 쪽 두 개라 각각 처리한다
- 데디 ↔ MatchServer 연결만 끊김: 레이드는 계속하고 데디가 3초마다 재접속 + Register. 결과를 보낼 때까지 복구 안 되면 그때 결과 처리를 정한다. 복귀 후 그 사람이 다시 들어오기 전까지 다음 시작은 불가
  → 레이드 진행에는 MatchServer가 필요 없다 (결과 보고 때만 필요). 서버 문제로 파티가 손해 보면 안 된다
- 클라 ↔ MatchServer 연결 끊김(레이드 중): 서버가 데디에 `S2D_Kick` → 데디가 그 클라를 내보낸다
  → 세션이 없는 사람이 레이드에 남으면 결과·보상을 저장할 수 없다. 클라 스스로 나가는 방식은 클라를 믿어야 해서 서버 지시로 한다
- 데디 쪽 언리얼 코드는 클라용 `UEKNetSubsystem`과 분리한 별도 서브시스템(`UEKDediLinkSubsystem` 가칭), `ShouldCreateSubsystem()`으로 데디에서만 생성. 소켓·프레이밍(`FEKNetWorker`)은 공유
  → 같은 외부 서버라도 하는 일이 다르다 (클라: 로그인·방·UI 델리게이트 / 데디: 등록·하트비트·티켓, 끊기면 재접속). 한 클래스면 함수마다 "클라냐 데디냐" 분기가 생긴다

#### 상태

```
방:   Waiting ─StartRaid→ ReadyCheck ─전원 수락→ Starting ─전원 도착→ InGame ─Result→ Waiting
              ReadyCheck/Starting 에서 시간 초과·거절·이탈·서버 없음·Ack 실패·게이트 초과 → Waiting (StartCancelled)
              (ReadyCheck는 `raid.readyCheckSec`가 0이거나 혼자면 건너뛴다 → 4-11)

데디: Idle ─Allocate→ Reserved ─Ack→ WaitingForPlayers ─전원 PostLogin→ InGame ─Result→ Idle
      Reserved: Ack 5초 없음 → 취소, Idle / WaitingForPlayers: 60초 초과 → Aborted
      어느 상태든 하트비트 6초 없음 → Dead (목록에서 제거, 방에 ServerFailed)
```
→ 데디 Reserved가 있어야 Ack 전에 같은 데디를 다른 방에 또 주지 않는다

#### 시퀀스 (1차, 성공 경로)

```
방장 → C2S_StartRaid
서버: 방장인가, 인원 ≥ min, 방 Waiting, Idle 데디 있음 → S2C_StartRaidResult(Ok)
서버: 방 Starting, 데디 Reserved, matchId·플레이어별 티켓 생성 → S2D_Allocate
데디: 티켓 목록 저장, WaitingForPlayers, 60초 게이트 시작 → D2S_AllocateAck
서버: 각 멤버에게 S2C_TravelToRaid(주소, 자기 티켓, matchId)
클라: ClientTravel("ip:port?Ticket=..?CharacterId=..")
데디: PreLogin 검사 통과 → 티켓 삭제 → PostLogin, 인원이 다 차면 InGame → D2S_Status(InGame)
서버: 방 InGame → 멤버에게 RoomUpdate
```

#### 시간 제한 (설정값)

| 항목 | 값 | 이유 |
|---|---|---|
| 준비 확인 | `raid.readyCheckSec`, 권장 20초 (매칭 수락과 같게, 4-11) | 사람이 반응하는 시간 |
| Ack 대기 | 5초 | LAN 왕복은 짧다. 넘으면 데디 이상 |
| 티켓 만료 | 30초 (TravelToRaid 송신부터) | PreLogin은 맵 로딩 전에 일어난다 |
| 도착 게이트 | 60초 (Ack부터) | 티켓 만료 + 로딩 시간보다 길어야 "만료"로 오판하지 않는다 |
| 하트비트 | 2초 간격, 6초 초과 시 Dead | 3번 연속 놓치면 죽은 것으로 |
| 최소 인원 | 실제 규칙 4. 코드 기본값은 현재 2(`aeab538`, 테스트용), 개발 1 | 테스트 |

#### 패킷

클라 ↔ 서버 (50번대):

| 번호 | 이름 | 본문 | 비고 |
|---|---|---|---|
| 50 | `C2S_StartRaid` | 없음 | 방장 |
| 51 | `S2C_StartRaidResult` | `{"result"}` Ok, NotHost, NotEnoughMembers, AlreadyStarting, NoServerAvailable | 방장에게만 |
| 52 | `S2C_ReadyCheck` | `{"checkId","acceptSec","members":[...],"accepted":[...]}` | 전원 (4-11) |
| 53 | `C2S_ReadyResponse` | `{"checkId","accept"}` | (4-11) |
| 54 | `S2C_ReadyState` | `{"checkId","characterId"}` | 전원, 수락할 때마다 (4-11) |
| 55 | `S2C_StartCancelled` | `{"reason","characterIds":[...]}` reason: MemberLeft, ServerFailed, PlayersMissing, ReadyTimeout, Declined, NoServer, MemberReturned. characterIds는 준비 확인 취소 때만 | 전원 |
| 56 | `S2C_TravelToRaid` | `{"address":"ip:port","ticket","matchId"}` | 각자 자기 티켓만 |
| 57 | `S2C_RaidEnded` | `{"reason"}` | 전원, 3차 |

데디 ↔ 서버 (100/200번대):

| 번호 | 이름 | 본문 | 비고 |
|---|---|---|---|
| 100 | `D2S_Register` | `{"instanceId","ip","port","build","key","role","worldId"(선택),"launchId"(선택)}` | 시작·재접속마다. 연결의 첫 패킷, key가 틀리면 응답 없이 끊음. worldId는 4-3, launchId는 실행기 프로세스 식별 |
| 200 | `S2D_RegisterAck` | `{"serverId"}` | 번호는 서버가 정한다 |
| 101 | `D2S_Status` | `{"state","players","phase"}` | 2초마다, 하트비트 겸용. phase는 레이드 전투 중 1·정비소 0, 없으면 1 (2026-12-16) |
| 201 | `S2D_Allocate` | `{"matchId","roomId","expireSec":30,"players":[{"characterId","ticket","name","classId"}]}` | |
| 103 | `D2S_AllocateAck` | `{"matchId","ok"}` | C2 |
| 203 | `S2D_Cancel` | `{"matchId"}` | 시작 처리 중 취소 |
| 106 | `D2S_PlayerLeft` | `{"characterId","pos"?}` | 마을은 처리, 레이드는 3차 (104는 마을용 `D2S_ExpectAck`). pos는 4-4 |
| 107 | `D2S_PlayerPos` | `{"characterId","pos"}` | 마을만. 위치 저장 전용, 킥으로 나갈 때 (4-4) |
| 102 | `D2S_Result` | 설계 `{"matchId","outcome","missing":[...]}` outcome: Cleared, Failed, Aborted. 현재 `PacketDefs.h` 주석은 `{"matchId","result"}` | 미처리 |
| 205 | `S2D_RoomChanged` | `{"characterId","roomId"}` | 마을만. 마을에 있는 동안 방이 바뀜, 0 = 방 없음 (4-6) |
| 202 | `S2D_Kick` | `{"characterId","reason"}` (`PacketDefs.h` 기준) | 마을만 처리 (4-2 단계 5), 레이드는 3차 |

#### 단계

| 차수 | 내용 | 완료 기준 |
|---|---|---|
| 1차 (12/7 목표) | 데디 등록·하트비트(100/200/101), StartRaid → Allocate → Ack → TravelToRaid, 데디 PreLogin 티켓 검사, 방 `state` | 클라 2개(min 1~2)가 데디 맵에 들어감, 잘못된 티켓 거절 |
| 2차 | 준비 확인(52~54, 4-11에서 구현), 게이트 초과 Aborted, StartCancelled 전체 | 안 누른 사람 이름 표시, 안 온 사람 때문에 취소 |
| 3차 | 방장 위임, 레이드 중 이탈 → 종료 → 복귀(57/104), S2D_Kick, 데디 재접속 | 한 명 튕기면 전원 파티창(L_Town) |
| 4차 | 프로세스 실행기(A2) | 데디를 손으로 안 켜도 됨 |

1차 순서: 서버 데디 등록·하트비트(+ dummy_client 데디 흉내) → StartRaid·Allocate·Ack·TravelToRaid → 언리얼 데디 서브시스템·PreLogin. 언리얼 데디 빌드는 소스 엔진이 있는 PC에서만 되므로 마지막 단계가 일정상 가장 위험하다.

#### 1차-b 서버 설계 (StartRaid → Allocate → Ack → TravelToRaid, 2026-12-04)

1차-a(데디 등록·하트비트, `D2S_Register`/`D2S_Status`, dummy_client `dedi`)는 완료. 아래는 그다음 단계.

**선택**

- 매치 정보는 `Room`에 둔다 (`state`, `matchId`, `dediSessionId`, `startedAt`, `acked`, `tickets`) + `DediInfo.roomId` 역링크
  → Ack·Status는 데디 세션에서 오고 이탈은 방에서 시작된다. 양쪽에서 한 번에 찾는다. 별도 Match는 결과 처리(3차)에서 필요하면 분리. 두 링크는 `BeginStart`/`ResetStart`에서만 쓰고 지운다
- 티켓은 libsodium `randombytes_buf` 128비트(hex 32자, 암호용 난수라 추측 불가), `characterId → ticket`으로 Ack까지 방에 보관, Travel 송신 후 비운다
  → 입장권은 추측할 수 없어야 한다(`mt19937`은 출력을 보면 예측 가능). Ack 전에는 클라에게 줄 수 없으니 그때까지 들고 있어야 한다
- 데디 할당 상태(Reserved/WaitingForPlayers)의 주인은 서버. `D2S_Status`는 `players`와 InGame 진입 신호로만 쓴다
  → 데디 보고는 최대 2초 늦다. 덮어쓰면 Reserved 중 늦은 Idle 때문에 같은 데디가 두 방에 할당된다
- Ack 5초 초과는 그 데디를 끊는다 (정리는 `OnDisconnected` 한 곳)
  → 같은 PC에서 5초 무응답은 멈춘 데디다. 재사용하면 다음 방도 실패한다
- 실패 경로는 1차에 다 넣고 `CancelStart(room, reason, notifyDedi)` 하나로 모은다. `S2C_StartCancelled`는 1차 최소판(`reason`만)
  → 하나라도 빠지면 방이 Starting에 갇힌다. 알림이 없으면 클라 UI가 "시작 중"에 멈춘다
- 방 InGame은 데디 `D2S_Status(InGame)`(전원 도착) 기준. 서버도 `startedAt`부터 70초 안전장치
  → 도착은 데디만 안다. 다른 프로세스를 기다리는 상태에는 서버 쪽 시간 제한이 반드시 있어야 한다
- 설정은 `GameConfig{dediKey, minMembersToStart}`로 묶는다. `"raid":{"minMembersToStart":1}`, 없으면 2(현재 코드 기본값, 테스트용 `aeab538`. 실제 규칙은 4). 데디는 첫 번째 Idle
  → 최소 인원의 안전한 기본값은 실제 규칙(4). 데디 고르기 기준은 실행기(4차)와 함께

**데이터·enum**

```
RoomState: Waiting=0, ReadyCheck=1, Starting=2, InGame=3   — 방 JSON에 "state"
StartRaidResult: Ok=0, InvalidRequest=1, ServerError=5, NotHost=20, NotEnoughMembers=21, AlreadyStarting=22, NoServerAvailable=23
CancelReason: MemberLeft=1, ServerFailed=2, PlayersMissing=3, ReadyTimeout=4, Declined=5, NoServer=6, MemberReturned=7
RoomResult::RoomInGame=12
```

**이벤트별 (검사 → 변경 → 전송)**

| 이벤트 | 검사 | 변경 | 전송 |
|---|---|---|---|
| E1 `C2S_StartRaid` | 방에 있음 → 방장 → Waiting → 인원 ≥ min → Idle·`roomId==0` 데디 | `BeginStart`: matchId·티켓 발급, 방 Starting, 데디 Reserved, 양쪽 링크 | 방장 `StartRaidResult(Ok)`, 데디 `S2D_Allocate`, 나머지 `RoomUpdate` |
| E2 `D2S_AllocateAck` | `dedi.roomId`의 방, `matchId` 일치, Starting·`!acked` (아니면 무시: 늦은·중복 Ack) | ok=false → `CancelStart(ServerFailed, false)` + 데디 Idle / ok=true → `acked`, 데디 WaitingForPlayers, 티켓 비움 | 멤버마다 `S2C_TravelToRaid{ip:port, 자기 티켓, matchId}` |
| E3 `D2S_Status` | state=InGame, 방 Starting·acked | 방·데디 InGame | `RoomUpdate(InGame)` |
| E4 `OnTick` | Starting·!acked·5초 / Starting·acked·70초 | 데디 Disconnect / `CancelStart(PlayersMissing, true)` | |
| E5 멤버 이탈 (`LeaveRoom`) | 방 Starting | 빼기 **전에** `CancelStart(MemberLeft, true)` (방장도 취소 먼저, 위임은 그다음). InGame 이탈은 1차엔 그냥 뺀다 (Kick·종료는 3차) | |
| E6 데디 끊김 | 연결된 방이 Starting / InGame | `CancelStart(ServerFailed, false)` / 1차 임시: 방 Waiting + `RoomUpdate` (3차에 `RaidEnded`) → 그다음 `dedis_.Remove` | |
| `C2S_JoinRoom` | 방이 Waiting 아님 | | `RoomInGame(12)` |
| E7 레이드 종료 (1차 임시, 2026-12-06 추가) | 묶인 데디가 InGame에서 `D2S_Status(Idle)` | `ResetStart`, 데디 Idle·`roomId=0` (3차에 `D2S_Result`로 교체) | `RoomUpdate(Waiting)` |
| E8 전투 여부 (2026-12-16 추가) | 묶인 데디의 `D2S_Status`, 방 InGame | `room.inCombat = (phase == 1)`. `ResetStart`에서 false | |
| 마지막 멤버 이탈 (InGame) | 방 InGame | `ResetStart`로 링크만 끊는다. 데디는 계속 InGame, 이후 보고 state가 그대로 반영 | |
| 중복 로그인 킥 | 기존 세션이 방에 있음 | `OnDisconnected`를 기다리지 않고 즉시 `LeaveRoom` (같은 캐릭터가 방에 두 번 들어가는 틈 방지) | |

`CancelStart(room, reason, notifyDedi)`: ① notifyDedi이고 데디가 살아 있으면 `S2D_Cancel{matchId}` ② 데디가 이 방에 묶였으면 notifyDedi와 상관없이 Idle·`roomId=0` ③ 방 Waiting, matchId·dediSessionId·acked·tickets 초기화 ④ 멤버 전원 `S2C_StartCancelled{reason}` + `RoomUpdate(Waiting)`
→ 죽은 데디·스스로 거절한 데디에는 보낼 필요가 없다(notifyDedi=false)
→ E7이 늦은 옛 보고로 잘못 발동하지 않는 이유: 서버가 데디를 InGame으로 바꾸는 건 그 데디의 InGame 보고를 받은 뒤이고, TCP는 순서를 지킨다

Travel을 받은 클라도 MatchServer TCP는 유지한다 (`StartCancelled`·`RaidEnded`를 받아야 한다).

**구현 파트**: A 데이터·설정·enum → B E1 → C E2·E3 → D `CancelStart`·E4~E6·Join 거절 → E dummy_client `raid` 모드 (성공, Ack 거절, Ack 초과, 멤버 이탈, 데디 끊김, 늦은 Ack 무시)

### 4-2. 마을 입장 설계 (2026-12-08 확정, MatchServer 구현 `ad9a075`)

캐릭터 선택 → 클라가 마을 입장 요청 → 서버가 마을 데디에 플레이어를 미리 알림 → 데디 수락 → 클라 이동 → 데디 PreLogin 티켓 검사.
레이드(4-1)와 같은 "티켓을 데디에 먼저 보낸다" 방식이고, 단위가 방이 아니라 플레이어 한 명이다.

#### 결정
- 데디 역할: `D2S_Register`에 `"role":"raid"|"town"` 필수. 없거나 모르는 값이면 등록 거절 후 끊는다
  → 같은 실행 파일을 맵과 `-DediRole`만 바꿔 띄운다. 역할을 추측(맵 이름 등)하지 않고 명시해야 실수가 로그에 드러난다
- 데디 선택: 레이드 할당(`FindIdle`)은 raid 데디만, 마을은 `FindTown`으로 인원이 가장 적은 town 데디
- 첫 마을 입장은 클라가 요청한다(`C2S_EnterTown`). 마을 밖에서 캐릭터를 선택하면 서버가 이동을 먼저 시작하지 않는다
  → 요청-응답 순서를 지켜야 기존 클라·더미 테스트의 "다음 패킷이 응답" 가정이 깨지지 않는다
- 데디에 보내는 정보: `{ticket, characterId, accountId, classId, name, expireSec}`. 클라 URL에는 티켓과 CharacterId만
  → 이름·직업은 클라가 보낸 값을 믿지 않는다. 데디는 티켓으로 미리 받은 값을 찾는다
- 플레이어 위치 `PlayerLocation`(None → TownPending → InTown → InRaid, 재입장 중 RaidRejoinPending — 4-5)을 로그인 상태와 따로 둔다. `C2S_EnterTown`은 위치가 `None`이고 방이 없거나 `Waiting`일 때만 받는다.
- `C2S_SelectCharacter`는 월드를 고른 뒤 위치가 `None`이고 방이 없을 때 받는다. 마을 내 재선택에는 `C2S_SwitchCharacter`를 쓴다. 선택 대상은 그 월드에서 계정이 소유한 캐릭터여야 한다.
- 첫 마을 입장 실패 시 클라는 캐릭터 선택 화면에 머문다. MatchServer TCP가 끊긴 경우만 로그인 화면으로 이동한다.

#### 마을 내 캐릭터 전환
- `C2S_SwitchCharacter`(24)에 `characterId`와 양의 32비트 정수 `switchRequestId`를 넣는다. `InTown`에서 방이 없거나 `Waiting`인 경우에만 현재와 다른 내 캐릭터를 고를 수 있다.
- 서버는 `S2C_SwitchCharacterResult`(25)로 같은 `switchRequestId`와 `stage`, `characterId`를 보낸다. 거절은 `rejected`와 선택 필드인 문자열 `reason`으로 알린다.
- 승인(`accepted`) 뒤 서버가 새 입장을 준비한다. 클라는 `C2S_EnterTown`을 다시 보내지 않는다. 마을 이동 또는 레이드 재입장 패킷에 `switchRequestId`와 대상 `characterId`가 붙는다. 실패 보고 `C2S_TownEnterFailed`에도 두 값을 붙인다.
- 전환 중 `D2S_ExpectAck`는 `S2D_ExpectPlayer`에서 받은 `ticket`을 그대로 돌려줘야 한다. 타임아웃 뒤 늦은 응답이 같은 캐릭터의 다음 요청을 승인하지 않게 한다. 새 클라를 쓰기 전에 MatchServer와 마을·레이드 데디를 함께 갱신한다.
- 전환 중에는 이전 캐릭터와 마을 연결 정보를 보관한다. 새 데디가 `D2S_PlayerJoined`로 도착을 확인한 뒤에만 이전 접속을 정리하고 `completed`를 보낸다. 이전 파티·매칭은 전환을 승인할 때 정리하며 실패해도 복원하지 않는다.
- 기존 접속을 유지할 수 있으면 `failed`에 이전 `characterId`와 `keptPrevious: true`를 보낸다. 새 접속을 이미 시도했거나 기존 연결이 없으면 먼저 `recovering`을 보내고 이전 캐릭터의 마을 티켓을 발급한다. 복귀에 성공하면 `completed`에 `restored: true`를 붙이고, 복귀까지 실패하면 `failed`와 `keptPrevious: false`로 끝낸다. 실패 이유 코드는 `townReason`으로 전달한다.

#### 시퀀스 (성공 경로)
```mermaid
sequenceDiagram
    participant C as 클라
    participant M as MatchServer
    participant T as 마을 데디
    C->>M: C2S_EnterTown (64, 본문 없음)
    M->>T: S2D_ExpectPlayer (204) {ticket, characterId, accountId, classId, name, expireSec}
    T->>M: D2S_ExpectAck (104) {characterId, ok}
    M->>C: S2C_TravelToTown (60) {address, ticket}
    C->>T: ClientTravel address?Ticket=..?CharacterId=..
    T->>M: D2S_PlayerJoined (105) {characterId}
    T->>M: D2S_PlayerLeft (106) {characterId}
```

#### 시간 제한과 실패
| 상황 | 처리 | 클라 |
|---|---|---|
| 마을 데디 없음 | | `S2C_TownEnterFailed{1 NoServer}` |
| 캐릭터 미선택·진행 중 방(`Starting`/`InGame`)·이미 이동 중 | | `{4 InvalidRequest}` |
| 데디 `ok:false` | 위치 None으로 | `{2 ServerFailed}` |
| Ack 5초 초과 | 해당 요청이 전환 중이거나 그 데디에 전환 중인 이전 캐릭터가 남아 있으면 그 입장만 실패 처리한다. 그 외에는 마을 데디를 끊는다 | 입장만 실패하면 `{3 TimeOut}`, 연결을 끊으면 `{2 ServerFailed}`. 전환은 25번 상태 응답 |
| 마을 데디 끊김 | 그 데디로 가던 플레이어 전부 실패 처리 | `{2 ServerFailed}` |
| Ack 뒤 35초(`kTicketExpireSec` 30 + 5) 안에 `PlayerJoined` 없음 | 위치 None으로 | `{3 TimeOut}` |
| 클라 `ClientTravel` 실패 | 클라가 `C2S_TownEnterFailed`(62) | 위치 None으로 |

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | 패킷·enum, 데디 role 등록, `FindTown` | 완료 `01bc64d` |
| 2 | 위치 상태, `SendToTown`, ExpectAck, 타임아웃, Joined/Left | 완료 `ad9a075`, dummy_client `town` 모드 `f962dd9` |
| 3 | 언리얼 town 데디 (등록, ExpectPlayer 저장, PreLogin, 같은 CharacterId 중복 시 기존 접속 킥) | 완료 (EK PR 42 `5eee86ef`) |
| 4 | 언리얼 클라 이동·실패 처리 | 완료 (EK PR 43 `51eaa87e`) |
| 5 | `S2D_Kick` (중복 로그인, MatchServer TCP 끊김 → 마을에서 킥) | 완료 (아래 "단계 5 결정") |
| 6 | 레이드 → 마을 복귀 (`D2S_Result`, `C2S_LeaveRaid` → `SendToTown`) | 완료 `6933a85`, `3ee3371` (InGame 중 개인 나가기 거절 — 2026-12-16부터 전투 중(`inCombat`)일 때만 거절, 정비소에서는 허용(E8), 결과 후 방 Waiting·파티 유지, Aborted면 전원 복귀. 언리얼은 Cleared만 보고. 전멸은 결과가 아니라 정비소 복귀라 Failed는 보고하지 않음(EK ADR 0004), Aborted 보고는 후속) |

#### 단계 5 결정: 마을 킥 (2026-12-11)
- 버그: 같은 계정이 다른 곳에서 로그인하면 MatchServer는 옛 TCP만 끊었다. 마을 데디는 몰랐고, 데디의 중복 검사는 CharacterId만 봐서 같은 계정의 다른 캐릭터로 들어오면 두 캐릭터가 함께 마을에 남았다
- `KickFromTown(player, reason)`: 위치가 `TownPending`·`InTown`이면 그 마을 데디에 `S2D_Kick{characterId, reason}`을 보내고 위치를 None으로.
  - 중복 로그인: 옛 세션을 끊기 전에 바로 (방에서 바로 빼는 것과 같은 이유: `OnDisconnected`를 기다리면 새 세션이 먼저 들어올 수 있다)
  - `OnDisconnected`: 클라 TCP가 끊기면 게임 연결도 끊는다 (위에서 이미 비웠으면 아무것도 안 함)
- 마을 내 캐릭터 전환은 위의 별도 경로를 쓴다. 승인 시점에는 이전 연결을 킥하지 않는다.
- `TownPending`이어도 보낸다. 같은 TCP라 `ExpectPlayer`보다 늦게 도착하므로 데디는 받은 티켓을 지울 수 있다. 늦게 온 `ExpectAck`·`PlayerJoined`는 위치가 None이라 기존 규칙대로 무시된다
- reason: `KickReason` `DuplicateLogin=1`, `Disconnected=2`
- 데디(EK): 그 CharacterId의 아직 안 쓴 티켓·도착 데이터를 지우고, 접속 중이면 `KickPlayer`. 킥한 PC는 `PlayerLeft`를 보내지 않는다(`SilentLeaves`). 서버는 이미 위치를 비웠고, Left가 늦게 오면 같은 캐릭터로 다시 들어온 새 연결을 지울 수 있다
  → 이 경우 위치는 `D2S_PlayerPos`(107)로 따로 보낸다 (4-4)
- 킥된 클라는 엔진 네트워크 오류로 기본 맵으로 간다. "연결이 끊겼습니다" 알림과 로그인 화면 이동은 클라 UI에서 처리한다(후속)
- 레이드 데디 킥(4-1 3차)은 범위 밖. 레이드 데디는 `S2D_Kick`을 무시한다

배포 주의: role을 보내지 않는 옛 데디 빌드는 `01bc64d` 이후 MatchServer에 등록할 수 없다. 서버 PC의 MatchServer와 데디 빌드는 함께 교체한다.

### 4-3. 월드 구분 설계 (2026-12-11 확정)

월드는 `kWorlds`에 루페온(1), 실리안(2) 두 개다 (2026-12-29 실리안 추가). 마을을 나누려면 두 마을 데디를 `-WorldId=1`, `-WorldId=2`로 띄운다. 값이 없는 공용 마을 데디에는 두 월드 사람이 같이 들어간다.

월드(서버)는 처음에 **꼬리표로만 구분**하고 데디는 모든 월드가 같이 쓴다. 나중에 월드를 실제로 나누면 **마을 데디만 월드별**로 띄운다.
그때 코드를 바꾸지 않고 데디 실행 인자(`-WorldId=`)만 바꾸면 되도록 지금 길을 만들어 둔다.

#### 결정
- 방(파티)은 월드 통합이다. 방 목록·입장은 월드를 보지 않고, 멤버는 각자 자기 `worldId`를 가진다 (`RoomMember.worldId`)
  → 다른 월드 친구와도 레이드를 할 수 있게 한다
- 레이드 데디는 월드 공용 풀이다. `FindIdle`은 월드를 보지 않는다
  → 한 방에 여러 월드 사람이 섞이므로 레이드 데디는 특정 월드에 속할 수 없다
- 마을 데디만 월드에 속할 수 있다. `D2S_Register`에 `"worldId"`를 **선택 필드**로 둔다. 없거나 0이면 "모든 월드 공용"
  → 지금 데디는 전부 0이라 동작이 그대로다. 옛 데디 빌드도 그대로 등록된다(배포 순서 문제 없음)
- 등록 검사: 0이 아닌 `worldId`는 `kWorlds`에 있어야 한다. raid 데디가 0이 아닌 값을 보내면 등록 거절 후 끊는다
  → 잘못 띄운 데디를 조용히 받아 주면 원인을 찾기 어렵다. role 필수와 같은 이유
- 마을 고르기: `FindTown(worldId)`는 `dedi.worldId == 0 || dedi.worldId == worldId`인 town 데디 중 인원이 가장 적은 것
  → 공용 데디와 전용 데디가 섞여 있어도 동작한다. 전용 데디 우선 여부는 월드를 실제로 나눌 때 정한다
- 레이드 → 마을 복귀는 같은 방이라도 각자 자기 `worldId`의 마을로 간다 (4-2 단계 6에서 사용)
- 월드 재선택: `InWorld`이고 방에 없고(`roomId == 0`) 위치가 `None`이면 `C2S_SelectWorld`를 다시 받는다. 같은 월드·다른 월드 모두. 방이나 마을에 있으면 `InvalidRequest`
  → 캐릭터 선택 화면에서 뒤로 가 다시 고르는 흐름이 막혀 있었다. 방·마을에 있는 동안 월드가 바뀌면 상태가 꼬인다
- 캐릭터는 월드마다 따로다 (2026-12-29, V006. 처음에는 계정 공용이었다)
  - 가입할 때는 첫 월드의 4개만 만든다. 다른 월드는 그 월드에서 캐릭터 목록을 처음 읽을 때 4개를 만든다. 기존 계정도 따로 처리할 필요가 없고 월드가 늘어도 그대로 된다
  - 이름은 전체에서 하나. 파티와 귓속말을 월드끼리 같이 써서 겹치면 누군지 구분할 수 없다
  - `C2S_CharacterList`는 고른 월드의 것만, 월드를 고르기 전이면 모든 월드의 것을 준다 (이때는 만들지 않는다)
  - `C2S_SelectCharacter`는 세션의 월드로 다시 조회해 다른 월드의 내 캐릭터도 거절한다. 조회하는 사이 월드를 다시 골라도 거절한다
  - `S2C_WorldList`의 `characterCount`는 그 월드의 내 캐릭터 수. DB 조회가 실패하면 이 필드만 빠지고 월드는 고를 수 있다
  - 마을 위치(4-4)와 주간 입장 제한(4-12)은 캐릭터별이라 월드별로도 나뉜다. 같은 계정이 월드마다 한 번씩 깰 수 있다

#### 시퀀스 (마을 입장, 월드 1)
```mermaid
sequenceDiagram
    participant T as 마을 데디 (-WorldId=0 또는 1)
    participant M as MatchServer
    participant C as 클라 (worldId=1)
    T->>M: D2S_Register {..., role:"town", worldId}
    M->>M: worldId 검사 → DediInfo.worldId 저장
    C->>M: C2S_EnterTown
    M->>M: FindTown(1): worldId 0 또는 1인 town 데디
    M->>T: S2D_ExpectPlayer (이후 4-2와 같음)
```

#### 실패
| 상황 | 처리 |
|---|---|
| 0이 아닌데 `kWorlds`에 없는 `worldId`로 등록 | 등록 거절 후 끊는다 |
| raid 데디가 0이 아닌 `worldId`로 등록 | 등록 거절 후 끊는다 |
| 그 월드(또는 공용) town 데디가 없음 | `S2C_TownEnterFailed{1 NoServer}` (4-2와 같음) |
| 방·마을에 있는 동안 월드 재선택 | `S2C_SelectWorldResult{InvalidRequest}` |

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | `D2S_Register` worldId 선택 필드, 등록 검사, `DediInfo.worldId`, 로그 | 완료 |
| 2 | `FindTown(worldId)`, `SendToTown`이 플레이어 월드 전달 | 완료 |
| 3 | 월드 재선택 허용 (재선택하면 선택한 캐릭터를 비운다) | 완료 |
| 4 | dummy_client `worlds` 모드 (등록 거절 4종, 월드 1 전용 데디 입장, 재선택 허용·거절). 월드 2 플레이어가 월드 1 전용 데디로 가지 않고 월드 2 데디로 가는 것까지 확인 (2026-12-29) | 완료 |
| 5 | 언리얼 데디 `-WorldId=` → Register에 실어 보냄 | 완료 (EK `dd6be522`) |
| 6 | 월드별 캐릭터 (V006, 목록·선택·월드 목록의 캐릭터 수, dummy_client `worlds`) | 서버 완료 (2026-12-29) |

### 4-4. 마을 마지막 위치 저장·복원 설계 (2026-12-11 확정, 2026-12-18 개정)

마을을 떠난 자리를 저장해 두고, 다음에 마을에 들어올 때 그 자리에 스폰한다. 레이드를 다녀오면 항상 마을의 레이드 입구 앞으로 돌아온다.
저장 위치가 없거나 쓸 수 없으면 맵의 PlayerStart로 보낸다.

#### 결정
- 저장 위치는 MatchServer DB의 별도 테이블 `character_positions`에 둔다. 키는 `(character_id, zone_id)`, 값은 `x`, `y`, `z`, `yaw` (FLOAT). `zone_id` 1 = 마을. 행이 없으면 "저장 위치 없음"(첫 접속) (2026-12-18 개정)
  → 데디에는 DB가 없고 데디가 꺼지면 메모리 값도 사라진다. 위치는 캐릭터에 딸린 영구 데이터다
  → 캐릭터의 고정 정보(이름·클래스·레벨)와 자주 바뀌는 상태(위치)를 나눈다. 맵이 늘면 `zone_id`만 추가하고 스키마는 그대로 둔다
  - (12-11 원안: `characters`에 `last_x/y/z/yaw` 컬럼 추가 → 2026-12-18 위 이유로 변경)
- 저장 시점은 마을 데디의 Logout이다. 보통은 `D2S_PlayerLeft`, 킥으로 나가면 `D2S_PlayerPos`(107)로 보낸다 (107은 2026-12-22 추가). 본문에 선택 필드 `"pos":{"x","y","z","yaw"}`를 붙인다. 저장은 `INSERT ... ON DUPLICATE KEY UPDATE`(첫 저장이면 행이 없다)
  → 로그아웃·레이드 이동·연결 끊김이 모두 데디 Logout을 지나므로 한 곳에서 처리된다
- 데디는 `Tick`마다 마을 플레이어의 폰 위치를 기록해 두고, Logout 때 그 마지막 값을 보낸다 (2026-12-22)
  → 엔진은 `GameMode::Logout`보다 먼저 폰을 지운다(`APlayerController::Destroyed` → `PawnLeavingGame`). Logout에서 폰 위치를 읽으면 항상 없다
- 킥으로 나가는 접속(`SilentLeaves`: `S2D_Kick`, 데디의 중복 접속 킥)은 `PlayerLeft` 대신 `D2S_PlayerPos` `{"characterId","pos"}`를 보낸다. MatchServer는 위치만 저장하고 플레이어의 마을 상태는 건드리지 않는다 (2026-12-22)
  → 게임을 끄거나 크래시하면 MatchServer TCP가 끊겨 `S2D_Kick`이 가고, 킥된 접속은 `PlayerLeft`를 보내지 않는다. 그대로면 가장 흔한 종료에서 위치가 저장되지 않는다
  → `PlayerLeft`를 보내면 그 사이 같은 캐릭터로 다시 들어온 새 접속의 상태를 지울 수 있어 저장 전용 패킷으로 나눈다
  - 배포 순서: MatchServer 먼저(또는 함께). 107을 모르는 MatchServer는 허용되지 않은 패킷으로 보고 데디 연결을 끊는다
  - (12-11 원안: 킥된 접속은 위치를 저장하지 않음 → 2026-12-22 위 이유로 변경)
- 데디 비정상 종료 때는 저장되지 않는다(마지막 저장 위치로 돌아감). 주기 저장은 필요해지면 추가한다
- MatchServer는 `pos`를 검사한다. 네 값 모두 유한한 숫자이고 `|x|,|y|,|z| ≤ 1e6`일 때만 저장, 아니면 경고 로그 후 위치만 버린다(퇴장 처리는 그대로)
  → 등록된 데디만 보내는 값이지만 데디 버그로 NaN·쓰레기 값이 DB에 남으면 매 접속이 깨진다
- 저장은 플레이어 세션이 없어도 한다(characterId 기준). 클라가 게임을 끄면 MatchServer TCP가 먼저 끊기고 `PlayerLeft`가 나중에 올 수 있다
  → 지금 `HandleDediPlayerLeft`는 세션을 못 찾으면 무시한다. 위치 저장은 그 검사보다 앞에서 한다. 세션이 있으면 캐시(`CharacterInfo`)도 같이 갱신한다
- 전달: 캐릭터 목록 조회(`ListCharacters`) 때 `LEFT JOIN character_positions ... zone_id = 1`로 위치를 같이 읽어 `CharacterInfo`에 캐시하고(없으면 NULL → 위치 없음), `S2D_ExpectPlayer`에 선택 필드 `"pos"`로 싣는다. 없으면 필드를 뺀다
  → 클라에는 보내지 않는다. 위치는 서버(데디)만 쓴다. 선택 필드라 옛 데디 빌드도 그대로 동작한다(4-3 worldId와 같은 이유)
- 레이드 복귀: 레이드에서 마을로 갈 때(`SendToTown(..., PlayerLocation::InRaid)`: 레이드 종료, `C2S_LeaveRaid`)는 `pos`를 싣지 않고 `"raidReturn":true`를 싣는다. 데디는 액터 태그가 `RaidReturn`인 `TargetPoint`에 스폰하고, 없으면 경고 로그 후 일반 PlayerStart (2026-12-18 개정, 2026-12-22 PlayerStart → TargetPoint)
  → 엔진 `ChoosePlayerStart`는 태그와 상관없이 모든 PlayerStart에서 무작위로 고른다. PlayerStart로 두면 첫 접속자도 레이드 입구에 스폰된다. 플레이어끼리는 충돌하지 않으므로 1개면 된다 (여러 개 두면 돌아가며 쓴다)
  → 레이드는 방 UI로 마을 어디서든 시작할 수 있어 "떠난 자리"가 제각각이다. 돌아오는 곳을 입구 앞 한 곳으로 정한다
  → 레이드에서 돌아오는지는 MatchServer만 안다(데디는 모른다). 그래서 서버가 표시해서 보낸다
  - 레이드로 떠날 때의 마을 Logout도 위치를 저장하지만, 복귀 때는 쓰지 않는다. 복귀 후 마을에서 다시 떠날 때 새 위치로 덮어쓴다
  - 게임을 다시 켰는데 재입장에 실패해 마을로 가는 경우(`FailRaidRejoin`)는 일반 접속처럼 저장 위치를 쓴다(클라 입장에서는 게임을 켜고 마을에 들어온 것)
  - (12-11 원안: 레이드에 들어간 자리로 복귀 → 2026-12-18 위 이유로 변경)
- 데디 스폰(EK): `RestartPlayer`를 오버라이드해 town 데디이고 저장 위치가 있으면 `RestartPlayerAtTransform`, `raidReturn`이면 `RaidReturn` 태그 TargetPoint, 아니면 기본 경로(PlayerStart)
  - 저장 위치는 캡슐을 아래로 200cm 스윕해 설 수 있는지 확인한다: 시작부터 겹치면 벽 안, 아무것도 안 맞으면 허공 (2026-12-22, `FindTeleportSpot`에서 변경: 스폰 전이라 CDO로 검사해야 하는데 `UpdatedPrimitive`가 비어 있으면 검사 없이 통과한다). 실패하면 경고 로그 후 PlayerStart로 (맵 수정으로 벽 안·허공이 된 경우)
  - raid 데디는 저장 위치를 쓰지 않는다(항상 PlayerStart)
  - 저장 위치는 접속당 한 번만 쓴다(꺼내면 지운다)
- PlayerStart 대체 처리(EK `AEKGameModeBase`, 모든 맵 공통): 엔진 `ChoosePlayerStart`가 null이면(유일한 시작 지점이 차 있고 비켜 설 자리도 없음) 맵의 PlayerStart 중 무작위 하나를 쓰고 경고 로그. PlayerStart가 아예 없으면 null 그대로 두고 에러 로그. 기본 Pawn 스폰은 `AdjustIfPossibleButAlwaysSpawn`
  → 엔진 기본은 null일 때 WorldSettings 위치(원점)에 스폰해 맵 밖 검은 화면이 된다(2026-12-11 마을 2인 접속에서 확인)

#### 시퀀스
```mermaid
sequenceDiagram
    participant C as 클라
    participant T as 마을 데디
    participant M as MatchServer
    participant D as DB
    Note over T: 퇴장 (로그아웃·레이드 이동·끊김)
    T->>M: D2S_PlayerLeft {characterId, pos?} (킥이면 D2S_PlayerPos)
    M->>D: INSERT character_positions ... ON DUPLICATE KEY UPDATE
    Note over C,D: 다음 접속
    C->>M: 캐릭터 목록·선택
    M->>D: SELECT ... LEFT JOIN character_positions (zone 1)
    C->>M: C2S_EnterTown
    M->>T: S2D_ExpectPlayer {..., pos?}
    T->>T: Arrivals[characterId]에 보관
    C->>T: 접속 (티켓)
    T->>T: RestartPlayer: 저장 위치 검사 통과 → 그 자리 / 아니면 PlayerStart
    Note over C,D: 레이드 복귀
    M->>T: S2D_ExpectPlayer {..., raidReturn:true}
    T->>T: RestartPlayer: RaidReturn 태그 TargetPoint
```

#### 실패
| 상황 | 처리 |
|---|---|
| `pos` 없음 (첫 접속, 옛 데디) | 저장 안 함 / PlayerStart |
| `pos` 값이 유한하지 않거나 범위 밖 | 경고 로그, 위치만 버림 |
| DB 저장 실패 | 에러 로그, 이전 위치 유지 |
| 저장 위치에 설 수 없음 | 데디 경고 로그, PlayerStart |
| `raidReturn`인데 `RaidReturn` 태그 TargetPoint가 없음 | 데디 경고 로그, 일반 PlayerStart |
| PlayerStart가 차 있고 비켜 설 자리 없음 | 무작위 PlayerStart에 겹쳐 스폰 (캐릭터 이동이 밀어냄) |
| 맵에 PlayerStart 없음 | 데디 에러 로그 (맵 설정 실수) |

알려진 한계: 나가자마자 다시 들어오면 저장보다 목록 조회가 먼저 끝나 한 번 전 위치에 설 수 있다. 세션이 살아 있는 경우는 캐시 갱신으로 막힌다.

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | EK PlayerStart 대체 처리 (`ChoosePlayerStart`, `SpawnDefaultPawnAtTransform`) | 완료 (EK `2024a5c2b`) |
| 2 | DB 마이그레이션 `V004` (`character_positions`), `ListCharacters`·`CharacterInfo`에 위치, `SaveTownPosition` | 완료 (2026-12-18) |
| 3 | `D2S_PlayerLeft` pos 검사·저장, `S2D_ExpectPlayer` pos·`raidReturn` 전달, dummy_client 확인 (`town` 8-1~8-4, `raidReturn`은 4단계 인게임에서 확인) | 완료 (2026-12-18) |
| 4-1 | EK 데디: `ExpectPlayer`의 pos·`raidReturn`을 티켓에 보관, 첫 스폰까지 전달 | 완료 (2026-12-22, 컴파일 확인) |
| 4-2 | `D2S_PlayerPos`(107) 추가(MatchServer·EK), EK 데디: Tick에서 위치 기록, Logout 때 전송 | 완료 (2026-12-22, dummy_client `town` 8-5·8-6 통과, EK는 컴파일 확인·인게임은 4-3에서) |
| 4-3 | EK `AEKTownGameMode`: `RestartPlayer` 복원·검사, 마을 맵 `RaidReturn` TargetPoint 1개, 인게임 확인 | 진행 중 (코드 완료 2026-12-22, 맵 배치·인게임 확인 남음) |

### 4-5. 레이드 재접속 설계 (2026-12-17 확정)
게임을 다시 켠(크래시·강제 종료) 레이드 멤버를 마을 대신 진행 중인 레이드로 돌려보낸다.

#### 결정
- 레이드 중(`InRaid`, 재입장 중 `RaidRejoinPending` 포함) 클라 TCP가 끊기거나 중복 로그인으로 밀려나면 방에서 빼지 않고 자리를 남긴다(`RoomMember.disconnected`, `sessionId=0`). 그 외에는 기존처럼 `LeaveRoom`
  → 세션은 연결의 수명, 멤버 자리는 파티의 수명. 둘을 분리해야 같은 캐릭터가 돌아왔을 때 어느 방·어느 데디인지 다시 찾을 수 있다
- 돌아갈 레이드 데디와 matchId는 플레이어 쪽(`PlayerSession.raidDediSessionId`·`raidMatchId`, 끊기면 `RoomMember`로 복사)에 기록한다. `TravelToRaid` 때 기록하고 마을 도착(`D2S_PlayerJoined`) 때 지운다
  → 클리어(`D2S_Result`) 뒤 `ResetStart`가 방의 데디 링크와 matchId를 지우므로 방만 보고는 돌아갈 곳을 알 수 없다
- 재입장은 클라가 기존처럼 `C2S_EnterTown`을 보낼 때 서버가 판단한다(`TryRejoinRaid`). 끊긴 자리가 있고 그 데디가 아직 `InGame`이면 마을 대신 레이드로 보낸다. 클라에 새 요청을 만들지 않는다
- 레이드 데디에 새 티켓을 주는 데 `S2D_ExpectPlayer`(204)·`D2S_ExpectAck`(104)를 그대로 쓴다. 받는 데디의 role로 분기한다. 패킷을 추가하지 않는다
- 레이드 재입장 Ack가 5초 안에 안 오거나 거절이면 데디를 끊지 않고(다른 파티원이 싸우는 중) 그 사람만 원래 요청대로 마을로 보낸다. 파티 자리는 유지한다(`FailRaidRejoin`, 2026-12-17 수정: 예전에는 방에서 뺐다)
- 재입장은 레이드 데디가 도착을 `D2S_PlayerJoined`(105)로 알려야 끝난다(`RaidRejoinPending` → `InRaid`). Ack 뒤 40초(티켓 30 + 10) 안에 안 오면 이동 실패로 보고 마을로 보낸다 (2026-12-17)
  → Ack만 보고 `InRaid`로 두면 이동에 실패한 사람이 레이드가 끝날 때까지 어디에도 없는 상태로 남는다
- 레이드 중 클라 TCP가 끊기거나 중복 로그인으로 밀려나 자리를 남길 때, 레이드 데디에 `S2D_Kick`(202)을 보내 게임 연결도 끊는다 (2026-12-17)
  → MatchServer 없이 레이드를 계속하면 끝난 뒤 `C2S_LeaveRaid`를 보낼 수 없다. 끊고 다시 켜서 재입장하는 한 가지 길로 통일한다. 크래시라면 데디에 남은 옛 연결을 타임아웃 전에 정리하는 효과도 있다
- 레이드는 그 레이드 안에 **접속한 사람**(`InRaid`, `RaidRejoinPending`, 마을 복귀 중 `TownPending`)이 0명이 되는 순간 끝난다. 마을 도착(`D2S_PlayerJoined`) 뒤와 레이드·복귀 중 끊김 뒤에 서버가 확인하고 `S2D_Cancel{matchId}`를 보낸다(`EndRaidIfEmpty`). 오프라인 자리는 세지 않는다. 전원이 끊긴 경우도 바로 끝낸다 (2026-12-28 개정)
  → 남은 사람이 다 나간 레이드에 끊겼던 사람만 혼자 돌아가는 일이 없게 한다. 재입장은 "파티원이 아직 싸우고 있는 레이드"로만 한다
  → 데디 기준(그 데디를 가리키는 세션)으로 센다. 클리어 뒤 `ResetStart`가 방의 데디 링크와 matchId를 지우므로 방으로는 찾을 수 없다. matchId는 나가거나 끊긴 세션의 `raidMatchId`를 쓴다
  - 레이드 데디의 90초 유예(`RaidEmptyGraceSec`)는 MatchServer 연결을 잃어 Cancel을 못 받을 때의 안전장치로만 남는다
- **오프라인 자리**: 레이드 중 끊긴 자리(`disconnected`, `sessionId=0`)는 레이드가 끝나도 지우지 않고, 그 사람이 다시 들어올 때까지 방에 남긴다. 레이드가 끝나면 자리의 레이드 링크만 지운다(`RemoveDisconnectedMembers`) (2026-12-17)
  - 다시 들어오면(`C2S_EnterTown`) `TryRejoinRaid`가 자리를 되찾는다(방 소속 복구). 그 방의 레이드가 진행 중(데디 `InGame`)이면 재입장, 아니면 파티에 포함된 채 마을로
  - 방장이 레이드를 시작하면 오프라인 자리는 빼고 접속자만 티켓을 받는다(인원 검사도 접속자만). 시작 Ack 때 오프라인 자리에 이번 레이드의 데디·matchId를 기록해서, 레이드 도중 돌아오면 그 레이드로 재입장한다(정비소면 PlayerStart, 전투 중이면 사망 관전)
  - 방에 접속자가 한 명도 없으면 방을 지운다(`LeaveRoom`, `RemoveDisconnectedMembers`). 방장은 접속자에게만 넘긴다
  - 클라에는 멤버의 `online`(bool)으로 알린다
  → 파티는 사람의 단위이고 레이드는 한 판의 단위다. 끊겼다고 파티에서 빠지면 다시 모여야 한다
- 레이드 중(`InGame`) 레이드 데디의 MatchServer 연결만 끊기면 방·끊긴 멤버 링크를 30초(`kRaidDediReconnectGrace`) 동안 지우지 않는다. 같은 `instanceId`로 다시 등록하면 방, 플레이어, 끊긴 멤버가 가리키는 데디 세션을 새 세션으로 옮긴다(`RebindRaidDedi`). 안 오면 예전처럼 정리한다(`ReleaseLostRaidDedi`) (2026-12-17)
  → 데디는 3초마다 재접속하므로 짧은 끊김은 복구된다. 링크를 바로 지우면 레이드는 계속되는데 재입장·결과 보고·마을 복귀가 모두 끊긴다
- 접속한 사람이 없는 방에서 돌아오면 그 사람이 방장이 된다. 끊긴 멤버는 방장으로 표시하지 않는다(`isHost`)
- 정리: 레이드 데디가 `InGame → Idle`이 되거나 끊기면 그 데디를 가리키는 오프라인 자리의 레이드 링크를 지우고, 오프라인 자리만 남은 방은 지운다(`RemoveDisconnectedMembers`)

#### 시퀀스 (성공 경로)
```mermaid
sequenceDiagram
    participant C as 클라(다시 켬)
    participant M as MatchServer
    participant R as 레이드 데디
    C--xM: TCP 끊김 (또는 중복 로그인으로 옛 세션 킥)
    M->>M: InRaid → 자리 유지 (disconnected)
    C->>M: 로그인 → 월드 → 캐릭터 선택 → C2S_EnterTown
    M->>M: TryRejoinRaid: 끊긴 자리 있음, 데디 InGame
    M->>M: 자리 되찾기, RaidRejoinPending
    M->>R: S2D_ExpectPlayer (204) {ticket, characterId, accountId, classId, name, expireSec}
    R->>M: D2S_ExpectAck (104) {characterId, ok}
    M->>M: InRaid
    M->>C: S2C_TravelToRaid {address, ticket, matchId}
    C->>R: 접속 (같은 캐릭터 옛 연결은 데디가 킥)
```

#### 시간 제한과 실패
| 상황 | 처리 |
|---|---|
| 끊긴 자리가 없음 | 기존처럼 마을로 (`SendToTown`) |
| 오프라인 자리는 있는데 레이드가 끝남(데디 없음·`InGame` 아님, 방 `Starting` 포함) | 자리를 되찾고 파티에 포함된 채 마을로 |
| 레이드 데디 Ack 거절 / 5초 무응답 | 파티 자리는 두고 마을로 (`FailRaidRejoin`). 데디는 끊지 않음 |
| Ack 뒤 40초 안에 도착(`D2S_PlayerJoined`) 없음 | 파티 자리는 두고 마을로 (`FailRaidRejoin`) |
| 클라 `ClientTravel` 실패 → `C2S_TownEnterFailed`(62) | 다시 오프라인 자리로, 위치 None. 마을로 보내지 않음 (클라 UI는 이미 실패 처리. 다시 입장하면 레이드가 진행 중이면 재입장, 아니면 마을) |
| 레이드 안 접속자가 0명이 됨 (나머지는 나감 또는 전원 끊김) | 바로 `S2D_Cancel`. 끊긴 사람은 돌아오면 마을, 파티 유지 |
| 레이드 데디의 MatchServer 연결만 끊김 | 30초 대기. 같은 instanceId로 재등록하면 링크 복구, 아니면 정리 |
| 재입장 중 방을 나감 | Ack가 와도 보내지 않음 → 5초 뒤 마을로 |
| 재입장 중 또 끊김 | 자리 유지 (다시 켜면 또 재입장) |
| 레이드 데디 종료(Idle·끊김) | 오프라인 자리의 레이드 링크 삭제(자리는 유지), 오프라인 자리만 남은 방 삭제 |

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | 끊긴 레이드 멤버 자리 유지, 레이드 데디 종료 시 정리 | 완료 `1e3cd8b` |
| 2 | `C2S_EnterTown` 재입장 분기, 레이드 데디 `D2S_ExpectAck`, 5초 타임아웃 | 완료 `8e662ae` |
| 3 | EK 레이드 데디: InGame일 때만 재입장 티켓 받기, 같은 캐릭터 옛 연결 킥 | 완료 (EK `df86e1c3`) |
| 4 | EK 레이드 GameMode: 레이드 단계별 스폰 (정비소 PlayerStart / 레이드 도중 사망 관전 / 클리어 장소) | 완료 (EK `a231f5e1`) |
| 5 | EK 클라: 재입장 시 마을 입장 대기 해제, 로딩 화면 | 완료 (EK `3fe9fc98`) |
| 6 | 끊김 보완: 레이드 데디 킥, 도착 확인, 빈 레이드 유예·전원 퇴장 시 종료, 데디 재접속 복구 (EK 데디는 204·202를 역할과 상관없이 처리) | 완료 (2026-12-17) |
| 7 | 레이드 종료 기준을 "레이드 안 접속자 0명"으로, 끊긴 자리를 오프라인 파티 자리로 유지 (`EndRaidIfEmpty`, `online` 필드) | 완료 (2026-12-17) |
| 8 | dummy_client 재입장 시나리오 | 예정 |

### 4-6. 파티 구분: 데디에 roomId 전달 (2026-12-22)
데디가 같은 파티인지 알 수 있게 방 번호를 보낸다. EK는 이 값을 `AEKPlayerState::PartyId`에 넣고(복제), 전투의 파티 판정(`IsSameParty`)이 쓴다.

- 파티 ID를 따로 만들지 않고 roomId를 쓴다 (방 = 파티). `0`은 방 없음
  → roomId는 서버가 켜져 있는 동안만 유일하다. DB 등에 저장하는 값으로 쓰지 않는다
- 전달 시점
  - 입장할 때: `S2D_ExpectPlayer`(마을 입장, 레이드 재입장)와 `S2D_Allocate`(레이드 시작, 전원 같은 방이라 최상위에 한 번)에 `roomId`
  - 마을에 있는 동안 방이 바뀔 때: `S2D_RoomChanged`(205). 방은 마을에 들어온 뒤 만들고 나가므로 입장 때 한 번 보내는 것으로는 부족하다
- `SetRoomId` 한 곳에서 세션의 roomId를 바꾸고, 위치가 `TownPending`·`InTown`이면 데디에 알린다. 같은 TCP라 `ExpectPlayer`보다 늦게 도착한다
- 레이드 데디에는 205를 보내지 않는다. 레이드 중 방을 나가도 그 레이드가 끝날 때까지 같은 편이다
- 호환: `roomId`가 없으면(옛 MatchServer) 데디는 0으로 둔다. 205를 모르는 옛 데디는 경고 로그만 남긴다
- 확인: dummy_client `town` 8-7(생성·입장·퇴장), 8-8(Allocate·재입장·마을 복귀)

### 4-7. 방 입장 요청: 방장 승인제 (2026-12-22)
`C2S_JoinRoom`(44)은 바로 입장이 아니라 **신청**이다. 신청 목록은 방에 있는 모두가 보고, 방장만 수락·거절한다.

#### 결정
- 모든 방이 승인제다 (자유 입장 방은 없다)
- 방장이 답하지 않으면 계속 대기한다 (시간 제한 없음) → 신청자가 직접 취소할 수 있어야 한다
- 한 사람이 동시에 신청할 수 있는 방은 3개(`kMaxJoinRequest`), 방 하나의 대기 목록은 20명(`kMaxRoomJoinRequests`)까지
  → 대기에 시간 제한이 없어 목록이 끝없이 늘 수 있는데, 목록이 실리는 패킷 본문은 16KB까지다
- 방장이 바뀌면 새 방장이 대기 목록을 그대로 이어받는다
- 대기 목록은 방 JSON의 `joinRequests`로 보낸다. "추가됨·삭제됨" 패킷을 따로 두지 않고 바뀔 때마다 `S2C_RoomUpdate`(48)로 전체 목록을 보낸다
  → 늦게 들어온 멤버와 새 방장에게 목록을 다시 보내는 처리가 필요 없고, 마지막 하나만 받아도 맞다
- 신청은 `Room::joinRequests`에만 저장한다. 세션에는 두지 않는다 (두 곳에 두면 어긋날 수 있다). 신청 개수는 방을 훑어서 센다
- 방장 여부, 방 상태, 인원은 **수락할 때 다시** 검사한다. 신청과 수락 사이에 바뀔 수 있다

#### 시퀀스
```mermaid
sequenceDiagram
    participant A as 신청자
    participant S as MatchServer
    participant R as 방 전원 (방장 포함)
    A->>S: C2S_JoinRoom {roomId}
    S->>A: S2C_JoinRoomResult {13 JoinPending, roomId}
    S->>R: S2C_RoomUpdate (joinRequests에 추가)
    R->>S: C2S_AnswerJoinRequest {characterId, accept} (방장만)
    alt 수락
        S->>A: S2C_JoinRoomResult {0, roomId, room}
        S->>R: S2C_AnswerJoinResult (방장), S2C_RoomUpdate (멤버 추가, 신청 제거)
    else 거절
        S->>A: S2C_JoinRoomResult {14 JoinRejected, roomId}
        S->>R: S2C_AnswerJoinResult (방장), S2C_RoomUpdate (신청 제거)
    end
```

#### 패킷
| 패킷 | 본문 | 비고 |
|---|---|---|
| `C2S_JoinRoom` 44 | `{"roomId"}` | 신청 |
| `S2C_JoinRoomResult` 45 | `{"result","roomId","room"}` | 신청 하나에 두 번 온다: 13(대기) → 0 또는 거절 사유. `room`은 0일 때만. 여러 방에 신청하므로 `roomId`로 구분한다 (`InvalidRequest`에는 없음) |
| `C2S_AnswerJoinRequest` 70 | `{"characterId","accept"}` | 방장만 |
| `S2C_AnswerJoinResult` 71 | `{"result","characterId"}` | 1 방장 아님·필드 오류, 11 꽉 참, 12 시작함, 16 없는 신청 |
| `C2S_CancelJoinRequest` 72 | `{"roomId"}` | 신청자가 취소 |
| `S2C_CancelJoinResult` 73 | `{"result","roomId"}` | 16 없는 신청 |

`RoomResult` 추가: `JoinPending 13`, `JoinRejected 14`, `TooManyJoinRequests 15`, `JoinRequestNotFound 16`

#### 신청이 사라지는 경우
| 상황 | 신청자가 받는 결과 | 처리 |
|---|---|---|
| 방이 꽉 참 | `RoomFull(11)` | `RejectAllJoinRequests` |
| 레이드 시작 | `RoomInGame(12)` | `RejectAllJoinRequests` |
| 방이 없어짐 | `RoomNotFound(10)` | `RejectAllJoinRequests` |
| 신청자가 다른 방에 들어가거나 방을 만듦, 끊김, 중복 로그인, 캐릭터 다시 선택 | 없음 | `RemoveJoinRequests` (모든 방에서) |

- 같은 방에 다시 신청하면 13만 다시 보내고 방에는 알리지 않는다
- 시작이 취소돼 방이 `Waiting`으로 돌아와도 거절된 신청은 돌아오지 않는다. 다시 신청한다

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | MatchServer: 신청·수락·거절·취소, dummy_client `join` | 구현 (2026-12-22) |
| 2 | 언리얼: `EKNetSubsystem` 요청·응답, 콘솔 명령 | 예정 |
| 3 | 언리얼 UI: 방의 신청 목록과 방장의 수락·거절 버튼, 신청자의 대기 표시 | 예정 |

**배포 주의**: 13을 모르는 옛 클라는 방에 들어갈 수 없다. 2·3단계가 들어간 클라와 함께 배포한다.

### 4-8. 채팅: 전체, 파티, 귓속말 (2026-12-22)
채팅은 언리얼 데디를 거치지 않고 MatchServer가 전달한다. 마을과 레이드가 서로 다른 데디라서, 모든 접속자의 위치를 아는 곳은 MatchServer뿐이다.

#### 채널
| 채널 | 받는 사람 | 비교하는 값 | 보낼 수 없으면 |
|---|---|---|---|
| `All` 0 (마을) | 같은 월드의 마을에 있는 사람 | `InTown` + `worldId` | `InvalidRequest` (캐릭터 선택 화면, 마을 로딩 중) |
| `All` 0 (레이드) | 같은 레이드에 있는 사람 | `InRaid` + `raidMatchId` | 위와 같음 |
| `Party` 1 | 같은 방 멤버 (있는 곳은 상관없음) | `roomId` | `NotInParty` |
| `Whisper` 2 | 이름으로 찾은 접속자 한 명 | `character.name` | `TargetNotFound` |

#### 결정
- 전체 채팅은 지금 있는 곳 안에서만 들린다. 마을과 레이드는 서로 들리지 않는다
  → 원작처럼 공대·파티·전체·귓속말로 나누는 것을 생각했다. 지금은 레이드 하나에 한 파티라 레이드의 전체와 파티는 받는 사람이 같다
- 귓속말은 캐릭터를 고른 접속자면 어디에 있든(다른 월드, 로딩 중 포함) 간다. 클라가 받아 두었다가 로딩이 끝나면 보여 준다
  → 로딩이 끝난 사람에게만 보내면 접속 중인 사람도 "찾지 못했습니다"가 된다. 또 레이드는 이동을 시작할 때 `InRaid`가 되어 서버가 로딩 완료를 모른다
- 없는 이름과 접속하지 않은 사람은 구분하지 않고 `TargetNotFound`로 답한다. DB를 조회하지 않는다 (캐릭터 이름은 DB에서 UNIQUE)
- 보낸 사람의 이름과 characterId는 서버가 세션에서 붙인다. 클라가 보낸 값은 읽지 않는다
- 보낸 본인도 같은 `S2C_Chat`을 받아 그때 화면에 띄운다 → 모두 같은 순서로 보이고, 거절된 글이 본인 화면에만 남지 않는다. 성공 응답은 따로 없다
- 서버는 대화를 저장하지 않는다. 맵을 이동해도 남아야 하는 기록은 클라가 보관한다
- 로그에는 채널과 길이만 남긴다. 내용과 귓속말 대상은 남기지 않는다

#### 도배 제한
- 5초(`kChatWindow`) 안에 5번(`kChatBurst`)까지. 넘으면 `TooFast`와 다시 보낼 수 있을 때까지의 시간 `retryAfterMs`를 준다. 연결은 끊지 않는다
  → 글 하나가 받는 사람 수만큼 늘어나고, 세션의 송신 큐에는 개수 제한이 없다
- 최근에 보낸 시각을 `PlayerSession::chatTimes`에 두고 5초가 지난 것을 지운다 (슬라이딩 윈도우). 고정 구간 카운터는 경계 앞뒤로 몰아 보내면 두 배까지 통과한다
- 모든 채널을 합쳐서 센다. `TooFast`로 거절된 것과 형식 오류는 세지 않는다
- 받을 사람이 없어 거절된 것(`NotInParty`, `TargetNotFound` 등)은 센다 → 귓속말로 접속자 이름을 빠르게 훑지 못하게

#### 패킷
| 패킷 | 본문 | 비고 |
|---|---|---|
| `C2S_Chat` 80 | `{"channel","text","targetName"}` | `text` 1~300바이트, 공백뿐이거나 제어 문자(줄바꿈 포함)가 있으면 거절. `targetName`은 귓속말만 |
| `S2C_Chat` 81 | `{"channel","characterId","name","text","targetName"}` | 받는 사람과 보낸 본인. `targetName`은 귓속말만 |
| `S2C_ChatResult` 82 | `{"result","channel","retryAfterMs"}` | 실패했을 때만. `retryAfterMs`는 `TooFast`만 |

`ChatResult`: `InvalidRequest 1`, `NotInParty 2`, `TargetNotFound 3`, `TooFast 4`

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | MatchServer: 세 채널과 도배 제한, dummy_client `chat` | 구현 (2026-12-22) |
| 2 | 언리얼: `EKNetSubsystem` 요청·수신, 최근 기록 보관(맵 이동 후에도 유지), 콘솔 명령 | 예정 |
| 3 | 언리얼 UI: 채팅창, 채널 선택, 거절 안내 문구 | 예정 |

### 4-9. 방 제목 검색 (2026-12-23)
새 패킷 없이 `C2S_RoomList`(40)에 선택 필드 `keyword`를 더했다. 응답(41)의 모양은 그대로다.

- 제목에 `keyword`가 들어 있는 방만 보낸다. 영어 대소문자는 구분하지 않는다. 맞는 방이 없으면 `Ok`와 빈 배열이다
- `keyword`가 없거나 비면 전체 목록이다. 문자열이 아니거나 64바이트를 넘으면 `InvalidRequest`
  → 예전 클라(`{}`)와 예전 서버(`keyword` 무시) 어느 쪽과 섞여도 목록은 나온다
- 최근에 만든 방부터(`roomId` 내림차순) 최대 50개(`kMaxRoomListCount`), 본문 15KB(`kMaxRoomListBytes`)까지만 담는다. 전체 목록에도 적용한다
  → 전에는 방이 많아 본문이 16KB를 넘으면 `SendJson`이 버려서 응답이 아예 오지 않았다. 제목의 따옴표·제어 문자는 JSON에서 길어지므로 개수만으로는 막지 못한다
- 검색은 서버가 한다 → 목록이 잘려도 검색으로는 오래된 방을 찾을 수 있다. 클라가 받은 목록에서 거르면 잘린 방은 찾지 못한다

### 4-10. 자동 매칭 (2026-12-23)
혼자 신청하면 서버가 4명을 모은다. 4명이 모두 수락하면 레이드를 시작한다.

#### 결정
- 파티 단위 신청은 없다. 마을 안에 있고 방이 없을 때만 신청할 수 있다. 매칭 중에는 방을 만들거나 입장 신청을 할 수 없고, 신청해 둔 입장 요청은 매칭을 시작할 때 지운다
  → 지우지 않으면 방장이 수락하는 순간 방과 매칭에 동시에 들어간다
- **맞춤 매칭**: 홀리나이트(`kRequiredClassId` 1) 정확히 1명 + 다른 클래스 3명. 오래 기다린 사람부터 고른다
- **빠른 매칭**: 2분(`quickAfterSec`) 넘게 기다린 사람만 4명. 클래스 제한 없음. 2분은 사람마다 따로 잰다
  → 2분이 지난 사람도 맞춤 파티에 들어갈 수 있다. 둘 다 되면 맞춤을 먼저 만든다
- 수락 제한은 20초(`acceptSec`)이고 서버가 잰다. 답하지 않으면 거절과 같다
- 거절하거나 답하지 않은 사람, 마을을 나가거나 끊긴 사람만 매칭에서 빠진다. 나머지는 처음 신청한 시각(`queuedAt`)을 유지한 채 원래 순서로 다시 기다린다
- 수락 인원 수만 알려 준다. 누가 거절했는지는 알리지 않는다
- 매칭을 만드는 곳은 `TickMatching`(1초마다) 하나다. 신청이나 무산을 처리하는 도중에는 만들지 않는다
  → 최대 1초 늦는 대신, 순회 중인 목록이 바뀌거나 함수가 서로 부르는 일이 없다
- 매칭 중인 사람은 항상 "마을 안 + 방 없음"이다. 그래서 정리는 `InTown`이 풀리는 세 곳(`HandleDediPlayerLeft`, `KickFromTown`, `ReleaseTownPlayers`)에서 `StopMatching`을 부르는 것으로 끝난다. 연결 끊김과 중복 로그인은 `KickFromTown`을 거친다
- 모두 수락하면 서버가 방("자동 매칭")을 만들고 바로 레이드를 시작한다. 방장은 가장 오래 기다린 사람이다. 레이드 서버를 구하는 `TryStartRaid`는 방장 시작(`C2S_StartRaid`)과 같이 쓴다
- 시작이 확정된 뒤에 클라와 마을 데디에 알린다. 클라는 `S2C_JoinRoomResult`(45)의 `Ok`로 방에 들어간다
  → 먼저 알리면 실패했을 때 취소를 다시 보내야 한다. `S2C_RoomUpdate`(48)만 보내면 클라가 자기 방이 아니라고 무시한다
- 레이드 서버가 없으면 4명을 모으지 않고 계속 기다리게 한다 (빈 데디도 없고 `DediLauncher::CanLaunch`도 false)
  → 모으면 수락 → 실패 → 다시 수락 창이 반복된다
- 수락하는 사이에 레이드 서버가 없어지면 방을 지우고 4명 모두 기다린 시간을 유지한 채 다시 대기한다 (`ServerFailed`)
- 시작 처리에 들어간 뒤의 실패(부팅 실패, Ack 초과, 이탈)는 방장 시작과 같다: `S2C_StartCancelled`가 오고 4명은 방에 남는다. 대기열로 돌아가지 않는다
- 고르는 규칙은 `MatchQueue`에만 있다. 네트워크와 방을 모르고 시각을 인자로 받는다 → 2분을 기다리지 않고 규칙을 테스트할 수 있다

#### 상태
```mermaid
stateDiagram-v2
    None: 매칭 안 함
    Queued: 대기 중
    ReadyCheck: 수락 창 (20초)
    None --> Queued: 신청
    Queued --> None: 취소, 마을 나감, 끊김
    Queued --> ReadyCheck: 4명 모임
    ReadyCheck --> None: 내가 거절, 무응답, 마을 나감, 끊김
    ReadyCheck --> Queued: 다른 사람 때문에 무산 (기다린 시간 유지)
    ReadyCheck --> Raid: 4명 모두 수락
    Raid: 방 생성, 레이드 시작
```

#### 패킷
| 패킷 | 본문 | 비고 |
|---|---|---|
| `C2S_StartMatching` 90 | 없음 | |
| `S2C_MatchingFailed` 91 | `{"result"}` | 90·92·95가 거절됐을 때만. 1 `InvalidRequest`, 2 `CheckExpired`(이미 끝난 수락 창), 3 `RaidLocked`(이번 주에 이미 클리어, 4-12) |
| `C2S_CancelMatching` 92 | 없음 | 대기 중일 때만. 수락 창에서는 95로 거절한다 |
| `S2C_MatchingState` 93 | `{"state","mode","waitedSec","reason"}` | `state` 0 없음, 1 대기. `mode`(0 맞춤, 1 빠른)와 `waitedSec`은 대기일 때만. 빠른 매칭으로 바뀔 때도 한 번 온다 |
| `S2C_MatchFound` 94 | `{"checkId","acceptSec","total"}` | 수락 창을 띄운다 (93을 대신한다) |
| `C2S_AnswerMatch` 95 | `{"checkId","accept"}` | `checkId`가 지금 내 수락 창과 같아야 한다 → 이전 창에 늦게 누른 수락이 새 매칭에 적용되지 않는다 |
| `S2C_MatchAccepted` 96 | `{"checkId","accepted","total"}` | 누가 수락할 때마다 4명에게 |

`MatchingReason`: `Requested 0`(빠른 전환 포함), `Cancelled 1`, `AcceptTimeout 2`, `OtherDeclined 3`, `ServerFailed 4`, `Unavailable 5`, `Started 6`

#### 모두 수락한 뒤
```mermaid
sequenceDiagram
    participant C as 클라 4명
    participant S as MatchServer
    participant T as 마을 데디
    participant R as 레이드 데디
    C->>S: C2S_AnswerMatch (4번째 수락)
    S->>S: 방 생성, TryStartRaid
    alt 레이드 서버 있음
        S->>R: S2D_Allocate (빈 데디가 없으면 실행한 뒤 등록되면)
        S->>T: S2D_RoomChanged x4
        S->>C: S2C_MatchingState {0, Started}, S2C_JoinRoomResult {0, room}
        R->>S: D2S_AllocateAck
        S->>C: S2C_TravelToRaid
    else 없음
        S->>S: 방 삭제
        S->>C: S2C_MatchingState {1, ServerFailed}
    end
```

#### 설정
`config/local.json`의 `"matching":{"quickAfterSec":120,"acceptSec":20}` (선택, 1~600초). 없으면 기본값을 쓴다. `quickAfterSec`의 기본값은 테스트하기 쉽게 **임시로 10초**다(설계값은 2분, `server/db/DbConfig.h`). dummy_client `match`는 수락 대기(20초) 뒤에도 맞춤 매칭이라고 보고 검사하므로, 돌릴 때는 `quickAfterSec`를 120으로 둔다.

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1-1 | MatchServer: 대기열 `MatchQueue` | 구현 (2026-12-23) |
| 1-2 | MatchServer: 신청·취소·수락·거절·제한 시간, dummy_client `match`, `matchquick` | 구현 (2026-12-23) |
| 1-3 | MatchServer: 모두 수락하면 방 생성, 레이드 시작. 빈 레이드 서버가 없으면 다시 대기 | 구현 (2026-12-23) |
| 2 | 언리얼: `EKNetSubsystem` 요청·수신, 콘솔 명령 | 예정 |
| 3 | 언리얼 UI: 매칭 버튼, 맞춤·빠른 표시, 수락 창 | 예정 |

### 4-11. 파티방 준비 확인 (2026-12-24)
방장이 시작을 누르면 접속 중인 멤버 모두에게 수락 창을 띄우고, 모두 수락해야 레이드 서버를 할당한다.

#### 결정
- 방장은 시작을 누른 것이 수락이다. 혼자면 묻지 않고 바로 시작한다
- 한 명이라도 거절하거나 제한 시간이 지나거나 나가면 바로 취소하고 방은 유지한다. 누구 때문인지 `characterIds`로 알린다
  → 매칭과 달리 아는 사람끼리라 누가 막았는지 보여 주는 편이 낫다
- 오프라인 자리는 묻지 않고 빼고 시작한다 (기존 시작 규칙과 같다). 묻는 동안 돌아오면 취소한다(`MemberReturned`)
  → 그대로 두면 묻지 않은 사람에게도 티켓이 나가 마을 입장 중에 레이드로 끌려간다
- 레이드 서버가 없으면 묻지 않고 `NoServerAvailable`. 묻는 동안 없어지면 `NoServer`로 취소
- 주간 제한(`RaidLocked`, 4-12)과 이동 중인 멤버는 묻기 전에 먼저 본다. 모두 수락한 뒤에도 한 번 더 보고, 걸리면 `ServerFailed`로 취소한다
  → 다 수락한 다음에 "이미 깬 사람이 있다"고 거절당하지 않게. 묻는 동안 상태가 바뀐 경우는 방장이 다시 시작을 누르면 정확한 이유를 받는다
- 답에는 `checkId`가 있어야 한다. 끝난 창에 늦게 누른 답이 다음 준비 확인에 적용되지 않는다. 맞지 않는 답은 무시한다(응답 없음)
- 묻는 동안 새 입장 신청과 방장의 수락은 `RoomInGame`으로 거절한다. 이미 한 신청은 남아 있다가 시작되면 거절되고, 취소되면 그대로 다시 답할 수 있다
- 자동 매칭으로 모인 첫 레이드는 이미 4명이 수락했으므로 묻지 않는다. 그 방에서 방장이 다시 시작하면 묻는다

#### 시퀀스
```mermaid
sequenceDiagram
    participant H as 방장
    participant S as MatchServer
    participant M as 멤버
    H->>S: C2S_StartRaid (50)
    S->>H: S2C_StartRaidResult Ok (51)
    S->>H: RoomUpdate ReadyCheck (48), S2C_ReadyCheck (52)
    S->>M: RoomUpdate ReadyCheck (48), S2C_ReadyCheck (52)
    M->>S: C2S_ReadyResponse (53)
    S->>H: S2C_ReadyState (54)
    S->>M: S2C_ReadyState (54)
    alt 모두 수락
        S->>S: TryStartRaid
        S->>H: RoomUpdate Starting (48)
        S->>M: RoomUpdate Starting (48)
    else 거절·시간 초과·이탈·서버 없음
        S->>H: S2C_StartCancelled (55), RoomUpdate Waiting (48)
        S->>M: S2C_StartCancelled (55), RoomUpdate Waiting (48)
    end
```

#### 설정
`config/local.json`의 `"raid":{"readyCheckSec":20}` (0~600초). 없으면 0이고, 0이면 준비 확인 없이 바로 시작한다.
→ 수락 창이 없는 클라는 답할 수 없어 레이드를 시작하지 못한다. 클라 UI가 배포된 뒤에 켠다.

#### 단계
| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | MatchServer, dummy_client `ready` (`readyCheckSec` > 0 필요) | 구현 (2026-12-24) |
| 2 | 언리얼 `UEKNetSubsystem` 연동, 콘솔 명령 | 구현, 게임 안 확인 전 |
| 3 | 언리얼 UI: 수락 창 | 예정 |

### 4-12. 레이드 클리어 기록과 주간 입장 제한 (2026-12-28)
클리어를 DB에 남긴다. 그 기록으로 전 서버 최초 클리어를 알려 주고, 이번 주에 깬 캐릭터가 레이드를 다시 시작하지 못하게 한다.

#### 결정
- **최초 클리어**는 전 서버에서 가장 먼저 깬 파티 하나다. 따로 표시하지 않고 `clear_id`가 가장 작은 기록으로 판단한다
  → DB 스레드 하나가 차례로 저장하므로 두 파티가 동시에 깨도 최초는 하나로 정해진다
- **같이 시작한 사람은 모두 클리어**다. 도중에 끊기거나, 죽어 있거나, 방을 나갔어도 포함한다. 명단은 시작할 때(`BeginStart`) `Room::starters`에 적어 둔다
  → 클리어 시점의 방 멤버로 정하면 나간 사람이 빠진다. 시작할 때 오프라인이던 자리는 레이드에 가지 않았으므로 들어가지 않는다
- **초기화는 매주 수요일 06:00 (한국 시간)**. 기록을 지우지 않고, 마지막 클리어 시각이 가장 최근 초기화 시각보다 뒤인지 비교한다 (`server/logic/WeeklyReset.h`)
  → 초기화 작업이 없으니 그 시각에 서버가 꺼져 있어도 놓치지 않는다. UTC로만 계산해 서버 PC의 시간대 설정과 상관없다
- 막는 곳은 **방장의 시작**과 **매칭 신청**이다. 방 생성과 입장은 막지 않는다. 접속 중인 멤버 중 한 명이라도 잠겨 있으면 시작하지 않고, 누구인지와 남은 시간을 방장에게 알려 준다
- 매칭은 모두 수락해 시작하기 직전에도 다시 본다
  → 레이드를 먼저 나와 매칭하는 사이에 남은 파티가 깨면 그 사람도 잠긴다
- 이미 시작한 레이드로 돌아가는 재입장은 막지 않는다
- 클리어 시각은 메모리(`clearedAt_`)에도 둔다
  → 이미 접속한 세션은 DB를 다시 읽지 않는다. DB 저장이 늦거나 실패해도 서버가 켜져 있는 동안은 잠긴다
- 저장에 실패하면 캐릭터 ID와 시각을 오류 로그에 남긴다. 자동으로 다시 저장하지는 않는다

#### DB (V005)
- `raid_clears(clear_id, raid_id, cleared_at)`: 파티 한 번의 클리어. `raid_id` 1 = 카멘
- `raid_clear_members(clear_id, character_id, slot, class_id, name)`: 같이 시작한 사람. 이름과 클래스는 그때 값이고, 캐릭터가 지워져도 남도록 `characters`에 FK를 걸지 않는다
- 저장은 두 테이블을 한 트랜잭션으로. 읽기는 `ListCharacters`가 캐릭터마다 마지막 클리어 시각을 함께 가져온다

#### 흐름
```mermaid
sequenceDiagram
    participant R as 레이드 데디
    participant S as MatchServer
    participant DB as MySQL
    participant C as 레이드 안의 클라
    R->>S: D2S_Result {Cleared}
    S->>S: starters 전원 잠금, 방 Waiting
    S->>C: S2C_RoomUpdate
    S->>DB: 클리어 저장, 최초 기록 조회
    DB-->>S: 최초인지, 최초 기록
    S->>C: S2C_RaidCleared {firstClear, record}
    Note over C,S: 같은 주에 다시 시작
    C->>S: C2S_StartRaid
    S->>C: S2C_StartRaidResult {RaidLocked, characterIds, resetInSec}
```

#### 패킷
| 패킷 | 본문 | 비고 |
|---|---|---|
| `S2C_RaidCleared` 58 | `{"matchId","firstClear","record":{"clearedAt","members":[{"characterId","name","classId"}]}}` | 그 레이드 안에 있는 사람에게 (방을 나갔어도). `firstClear`는 이번이 최초인지, `record`는 최초 클리어 기록. 저장에 실패하면 `record`가 없다. `clearedAt`은 유닉스 초 |
| `S2C_StartRaidResult` 51 | `{"result":24,"characterIds","resetInSec"}` | `RaidLocked 24`. 잠긴 멤버와 초기화까지 남은 초 |
| `S2C_MatchingFailed` 91 | `{"result":3,"resetInSec"}` | `RaidLocked 3` |

#### 설정
`config/local.json`의 `"raid":{"weeklyLock":false}`로 입장 제한만 끈다 (기본 `true`). 끄더라도 클리어는 기록된다. 반복 테스트할 때 쓴다.

#### 확인
dummy_client `clear`와, 서버를 다시 켠 뒤 `clearcheck` (같은 계정). 초기화 시각 계산은 `WeeklyReset.h`의 `static_assert`로 컴파일할 때 확인한다. 게임에서는 아직 확인하지 않았다.

## 5. 패킷 (shared/PacketDefs.h)

프레임: `[uint16 BodyLen][uint16 PacketId][Body]`. 본문은 우선 JSON, 이후 Protobuf로 교체 가능.

- D2S_Register=100, D2S_Status=101, D2S_Result=102, D2S_AllocateAck=103, D2S_ExpectAck=104, D2S_PlayerJoined=105, D2S_PlayerLeft=106, D2S_PlayerPos=107 (102는 미구현)
- S2D_RegisterAck=200, S2D_Allocate=201, S2D_Kick=202, S2D_Cancel=203, S2D_ExpectPlayer=204, S2D_RoomChanged=205 (202·204·104·105는 마을과 레이드 재입장(4-5) 둘 다. 레이드 데디의 105는 재입장 도착만)
- 클라 <-> 서버 패킷 ID는 이 저장소에서 정의한다. 묶음별로 10단위를 쓴다
  - 1~2: Echo (테스트)
  - 10~13: 인증 `C2S_Register`/`S2C_RegisterResult`, `C2S_Login`/`S2C_LoginResult`
  - 20~21: 캐릭터 `C2S_CharacterList`/`S2C_CharacterListResult` (2026-12-01). 요청 본문은 읽지 않고 세션의 accountId로 조회한다 (클라가 보낸 계정 값은 믿지 않는다)
  - 22~23: 캐릭터 선택 `C2S_SelectCharacter`/`S2C_SelectCharacterResult` (5-A)
  - 24~25: 마을 내 캐릭터 전환 `C2S_SwitchCharacter`/`S2C_SwitchCharacterResult` (4-2)
  - 30~33: 월드 목록·선택 (3-D)
  - 40~49: 방 목록(제목 검색은 4-9)·생성·입장·퇴장, 푸시 `S2C_RoomUpdate`/`S2C_RoomClosed` (5단계)
  - 50~57: 레이드 시작 (6단계, 4-1), 58: 레이드 클리어 알림 `S2C_RaidCleared` (4-12)
  - 60~64: 마을 입장 `S2C_TravelToTown`/`S2C_TownEnterFailed`/`C2S_TownEnterFailed`/`C2S_LeaveRaid`/`C2S_EnterTown` (4-2, 63은 미구현)
  - 70~73: 방 입장 요청 답하기·취소 (4-7). 신청과 결과는 44·45를 쓴다
  - 80~82: 채팅 (4-8)
  - 90~96: 자동 매칭 (4-10)

## 6. 구현 순서

2026-11-19 M1(12/7, 로그인 -> 방 -> 데디 진입) 기준으로 다시 정리했다.

1. 비동기 TCP 서버 뼈대 + 다중 접속 (에코 서버) - 완료
2. 패킷 프레이밍, 송신 큐, 로직 스레드, 네트워크/로직 분리 - 완료
3. 로그인: SessionManager, 로그인 전 차단/타임아웃, MySQL 계정 DB, DB 스레드, 회원가입/로그인
   - 3-C (2026-11-27 추가, M1 완료 기준 "가입 → 로그인 → 캐릭터 목록") 캐릭터 4개 자동 생성 + 캐릭터 목록
     - 가입하면 서버가 클래스 4종 캐릭터를 하나씩 만들고 이름은 랜덤으로 짓는다. 캐릭터 생성 화면은 없다
     - `characters(character_id, account_id FK, slot 0~3, class_id, name UNIQUE, level, created_at)`, `UNIQUE(account_id, slot)`
     - 계정 INSERT와 캐릭터 4개 INSERT는 한 트랜잭션 (캐릭터 없는 계정이 생기지 않게). 이름이 겹치면(1062) 새 이름으로 재시도
     - 로그인 후 `C2S_CharacterList` / `S2C_CharacterListResult`. class_id 숫자와 클래스 이름 매핑은 팀과 맞춘다 (서버는 숫자만 저장)
     - 2026-12-01: 서버 쪽 완료 (3-C-1 자동 생성, 3-C-2 목록 조회). 언리얼 `EKNetSubsystem` 연동은 남음
     - 계정 닉네임(`accounts.nickname`)은 2026-11-29에 제거 (V003). 이름은 캐릭터 이름만 쓴다
   - 3-D (2026-11-26 추가, 캐릭터 다음으로 순서 변경) 월드(서버) 선택: 로스트아크의 서버 목록처럼 여러 월드를 둘 수 있는 구조로 만들고, 지금은 월드 1개("루페온", 2026-12-01 이름 변경)만 연다
     - 프로세스는 하나. 세션이 `worldId`를 든다
     - 만나는 범위 (2026-12-01 정정, 로스트아크 방식): **파티방(5단계)은 전체 월드 공용**이라 월드로 거르지 않는다. 방 멤버 정보에 각자의 `worldId`를 실어 "어느 서버 캐릭터인지" 보여줄 수만 있게 한다. **마을(필드)에서 돌아다니며 만나는 것만 같은 월드끼리**다. 마을은 지금 범위 밖이라 M1 이후
     - 그래서 월드를 여러 프로세스로 쪼개지 않는다. 방은 모든 월드가 한 곳에서 봐야 하기 때문
     - 로그인 성공 → `C2S_WorldList` / `S2C_WorldList` → `C2S_SelectWorld` / `S2C_SelectWorldResult` → 상태 `LoggedIn` → `InWorld`. 방 패킷은 `InWorld`에서만 받는다
     - 월드 목록은 비밀값이 아니므로 커밋되는 설정이나 상수. 월드별 캐릭터(`characters.world_id`)는 M1 이후
     - 언리얼: 로그인 뒤 서버 선택 화면(항목 1개라도 목록 UI), `EKNetSubsystem`에 요청/결과 추가. 패킷 ID는 팀과 맞춘다
     - 2026-12-01: 서버 쪽 완료. `LoginState::InWorld`, `IsLoggedIn()`(LoggedIn·InWorld), 패킷 30~33, 월드 상수 `server/logic/World.h`. 언리얼 연동은 남음
4. 언리얼 로비 클라 래퍼 (접속, 프레이밍, 수신 스레드 -> 게임 스레드, Register/Login)
5. 방 생성/목록/입장/퇴장/시작, 인원 변경 브로드캐스트
6. 데디 서버 등록/상태 보고, 시작 시 할당 -> ClientTravel
   - 2026-12-04: 설계 확정 (4-1). 입장 티켓 검증과 방장 위임은 6단계 1차·3차로 당겨옴
7. (M1 이후) 결과 보고와 보상 저장(DB), 재접속(티켓 재발급)
8. (M1 이후) 더미 클라이언트 100개 동시 접속 부하 테스트
   - 월드별 캐릭터: 2026-12-29 완료 (V006, 4-3)
   - (M1 이후) 마을(같은 월드끼리 보이는 공간): 월드별로 나눌 대상은 방이 아니라 마을
9. (M1 이후, 선택) 빠른 참가/MMR 자동매칭
- 가장 막힐 지점: 동시성 버그, 연결 끊김 처리(큐/방/게임 중 어느 시점이든 상태가 안 꼬여야 함), 소스 빌드 엔진 세팅

## 7. 환경 결정

- 개발 초기에는 런처 엔진 + 에디터 Play As Client(에디터가 데디 서버를 띄움)로 테스트. 구조는 데디와 동일
- 데디 서버 실행 파일 패키징과 클라우드 배포가 필요해지면 소스 빌드 엔진으로 전환 (팀 전체가 같은 엔진 버전이어야 함)
- 네트워크 라이브러리는 Asio (Windows에서는 내부적으로 IOCP). 국내 면접 대비로 IOCP 에코 서버를 별도 학습용으로 만들어 볼 수 있음
- git은 로컬 `git init`으로 시작, 진행되면 private 저장소로 백업. worktree는 병렬 작업이 생길 때 도입
- DB는 MySQL. 로컬에 MySQL 서버를 설치해 개발한다. C++ 클라이언트 라이브러리는 vcpkg로 받는다 (후보: `libmysql` C API, `mysql-connector-cpp`. 3단계 시작 때 결정)
- 후순위(생략 가능): 서버 자동 증설, Redis

## 8. 포트폴리오에 남길 것

- 계정/로그인을 직접 만든 이유와 구조 (DB 스레드 분리, 비밀번호 해시, 중복 로그인 처리)
- 방/데디 할당을 서버 권한으로 처리한 이유 (클라가 아닌 서버가 판정)
- 아키텍처 다이어그램과 흐름
- 더미 클라이언트 부하 테스트 수치 (동시 접속, 매칭 소요 시간)
