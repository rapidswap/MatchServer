#include "MySqlAccountStore.h"
#include "mysql/mysql.h"
#include "db/PasswordHasher.h"
#include "logic/World.h"
#include <array>
#include <string_view>

namespace
{
	constexpr unsigned int kErDupEntry = 1062; // ER_DUP_ENTRY: UNIQUE 위반.

	constexpr unsigned int kRequiredSchemaVersion = 6; // V006: characters.world_id.
	constexpr uint8_t kRaidIdKamen = 1;			// raid_clears.raid_id

	constexpr size_t kMaxPendingJobs = 256;		// DB 대기열 최대 요청 수.
	constexpr size_t kMaxPendingPositions = 1024;	// 위치 저장을 기다리는 최대 캐릭터 수.
	constexpr unsigned int kDbTimeoutSec = 5;	// 접속·읽기·쓰기 제한. 없으면 멈춘 DB가 DB 스레드를 끝없이 붙잡는다.

	// mysql_stmt_close를 자동으로, 중간 return이 많아서 RAII로 닫는다.
	struct StmtDeleter
	{
		void operator()(MYSQL_STMT* stmt) const { mysql_stmt_close(stmt); }
	};
	using StmtPtr = std::unique_ptr<MYSQL_STMT, StmtDeleter>;

	// 입력용 문자열 바인딩. s는 execute가 끝날 때까지 살아 있어야 한다.(포인터만 넘어감).
	void BindString(MYSQL_BIND& bind, const std::string& str)
	{
		bind.buffer_type = MYSQL_TYPE_STRING;
		bind.buffer = const_cast<char*>(str.data()); // C API라 const가 없지만 입력용은 수정하지 않는다.
		bind.buffer_length = static_cast<unsigned long>(str.size());

	}
	
	// 숫자 바인딩. 입력하면 value를 읽고, 출력이면 fetch 때 value를 쓴다.
	void BindUInt64(MYSQL_BIND& bind, uint64_t& value)
	{
		bind.buffer_type = MYSQL_TYPE_LONGLONG;
		bind.buffer = &value;
		bind.is_unsigned = true;
	}

	// 출력용 문자열 바인딩. fetch가 buf에 쓰고, 실제 길이를 length에 넣는다.
	void BindOutString(MYSQL_BIND& bind, char* buf, unsigned long bufSize, unsigned long& length)
	{
		bind.buffer_type = MYSQL_TYPE_STRING;
		bind.buffer = buf;
		bind.buffer_length = bufSize;
		bind.length = &length;
	}

	constexpr uint8_t kCharacterCount = 4;
	constexpr int kMaxNameAttempts = 5;

	// BIGINT(부호 있음) 바인딩 (유닉스 초)
	void BindInt64(MYSQL_BIND& bind, int64_t& value)
	{
		bind.buffer_type = MYSQL_TYPE_LONGLONG;
		bind.buffer = &value;
	}

	// TINYINT UNSIGNED 바인딩 (slot, class_id)
	void BindUInt8(MYSQL_BIND& bind, uint8_t& value)
	{
		bind.buffer_type = MYSQL_TYPE_TINY;
		bind.buffer = &value;
		bind.is_unsigned = true;
	}

	// SMALLINT UNSIGNED 바인딩 (level)
	void BindUInt16(MYSQL_BIND& bind, uint16_t& value)
	{
		bind.buffer_type = MYSQL_TYPE_SHORT;
		bind.buffer = &value;
		bind.is_unsigned = true;
	}

	// FLOAT 바인딩. 출력에서 NULL일 수 있으면 isNull을 넘긴다 (LEFT JOIN 결과).
	void BindFloat(MYSQL_BIND& bind, float& value, bool* isNull = nullptr)
	{
		bind.buffer_type = MYSQL_TYPE_FLOAT;
		bind.buffer = &value;
		bind.is_null=isNull;
	}

	// 소멸할 때 COMMIT이 안 됐으면 ROLLBACK 한다. 중간 return이 많아서 RAII로.
	class Transaction
	{
	public:
		explicit Transaction(MYSQL* conn) : conn_(conn)
		{
		}
		~Transaction()
		{
			if (active_)
			{
				mysql_rollback(conn_); // 실패해도 연결이 끊기면 서버가 알아서 롤백 한다.
			}
		}

		Transaction(const Transaction&) = delete;
		Transaction& operator=(const Transaction&) = delete;

		bool Begin()
		{
			active_ = (mysql_query(conn_, "START TRANSACTION") == 0);
			return active_;
		}

		bool Commit()
		{
			if (mysql_commit(conn_)) // 실패하면 true. active_를 그대로 두면 소멸자가 ROOLBACK
			{
				return false;
			}
			active_ = false;
			return true;
		}

	private:
		MYSQL* conn_;
		bool active_ = false;
	};
}


MySqlAccountStore::MySqlAccountStore(DbConfig config, asio::io_context& logicIo)
	:config_(std::move(config)),logicIo_(logicIo),dbGuard_(asio::make_work_guard(dbIo_))
{
	
}

MySqlAccountStore::~MySqlAccountStore()
{
	Stop();
}

bool MySqlAccountStore::Start(std::function<void()> onThreadError)
{
	// 스레드를 띄우기 전에 메인 스레드에서 접속한다. 실패를 바로 알 수 있고,
	// 스레드가 생성되는 시점에서 conn_이 DB 스레드로 넘어간다 (그 뒤로 메인은 안 건드림).
	if (!Connect() || !CheckSchemaVersion())
	{
		return false;
	}

	dbThread_ = std::jthread([this, onThreadError = std::move(onThreadError)]
		{
			mysql_thread_init(); // 이 스레드에서 MySQL API를 쓰기 전에 한 번.
			spdlog::info("[DB] thread started");
			
			try
			{
				dbIo_.run();
			}
			catch (const std::exception& e)
			{
				spdlog::critical("[DB] thread error: {}", e.what());
				onThreadError();
			}
			mysql_thread_end(); // 스레드별 자원 정리.
		});
	return true;
}

void MySqlAccountStore::Stop()
{
	dbGuard_.reset(); // 큐에 남은 작업을 다 처리하면 run()이 리턴한다.
	if (dbThread_.joinable())
	{
		dbThread_.join();
	}
	if (conn_)
	{
		mysql_close(conn_);
		conn_ = nullptr;
	}
}

bool MySqlAccountStore::TryReserveJob()
{
	// 늘리는 쪽은 로직 스레드 하나뿐이라 검사와 증가 사이에 값이 커지지 않는다.
	if (pendingJobs_ >= kMaxPendingJobs)
	{
		spdlog::warn("[DB] job queue full ({}), request rejected", kMaxPendingJobs);
		return false;
	}
	++pendingJobs_;
	return true;
}

void MySqlAccountStore::Register(std::string loginId, std::string password, RegisterCallback registerCallback)
{
	if (!TryReserveJob())
	{
		asio::post(logicIo_, [registerCallback = std::move(registerCallback)] { registerCallback(AuthResult::ServerError); });
		return;
	}

	// 문자열은 move로 람다에 옮긴다. 이 함수가 리턴한 뒤에도 DB 스레드에서 써야 하므로 참조로 잡으면 안된다.

	asio::post(dbIo_, [this,loginId=std::move(loginId),password=std::move(password), registerCallback = std::move(registerCallback)]()mutable
		{
			--pendingJobs_;
			const AuthResult result = EnsureConnected() ? DoRegister(loginId, password) : AuthResult::ServerError;
			asio::post(logicIo_, [registerCallback = std::move(registerCallback),result]
				{
					registerCallback(result);
				});
		});
}

void MySqlAccountStore::Login(std::string loginId, std::string password, LoginCallback loginCallback)
{
	if (!TryReserveJob())
	{
		asio::post(logicIo_, [loginCallback = std::move(loginCallback)] { loginCallback(AuthResult::ServerError, {}); });
		return;
	}

	asio::post(dbIo_, [this,loginId=std::move(loginId),password=std::move(password), loginCallback = std::move(loginCallback)]()mutable
		{
			--pendingJobs_;
			AccountInfo info;
			const AuthResult result = EnsureConnected() ? DoLogin(loginId, password, info) : AuthResult::ServerError;
			asio::post(logicIo_, [loginCallback = std::move(loginCallback),result,info=std::move(info)]
				{
					loginCallback(result,std::move(info));
				});
		});
}

void MySqlAccountStore::ListCharacters(uint64_t accountId, uint16_t worldId, CharacterListCallback characterListCallback)
{
	if (!TryReserveJob())
	{
		asio::post(logicIo_, [characterListCallback = std::move(characterListCallback)] { characterListCallback(AuthResult::ServerError, {}); });
		return;
	}

	asio::post(dbIo_, [this, accountId, worldId, characterListCallback = std::move(characterListCallback)]() mutable
		{
			--pendingJobs_;
			std::vector<CharacterInfo> characters;
			const AuthResult result = EnsureConnected() ? DoListCharacters(accountId, worldId, characters) : AuthResult::ServerError;
			asio::post(logicIo_, [characterListCallback = std::move(characterListCallback), result, characters = std::move(characters)]() mutable
				{
					characterListCallback(result, std::move(characters));
				});
		});
}

void MySqlAccountStore::SaveTownPosition(uint64_t characterId, TownPosition pos)
{
	// 로그인 대기열(TryReserveJob)과 따로 제한한다: 로그인이 몰렸다고 위치를 버리면 안 된다.
	// 캐릭터마다 최신 위치 하나만 두고 작업도 하나만 넣으므로, 같은 캐릭터가 여러 번 저장해도 대기열이 늘지 않는다.
	{
		std::lock_guard lock(positionMutex_);
		if (auto it = pendingPositions_.find(characterId); it != pendingPositions_.end())
		{
			it->second = pos; // 이미 넣은 작업이 이 값을 저장한다.
			return;
		}
		if (pendingPositions_.size() >= kMaxPendingPositions)
		{
			spdlog::error("[DB] town position queue full ({}), save dropped characterId={}", kMaxPendingPositions, characterId);
			return;
		}
		pendingPositions_.emplace(characterId, pos);
	}

	asio::post(dbIo_, [this, characterId]
		{
			TownPosition latest;
			{
				// 꺼낸 뒤에 온 저장은 새 작업으로 들어온다. DB를 기다리는 동안 잠그지 않는다.
				std::lock_guard lock(positionMutex_);
				auto it = pendingPositions_.find(characterId);
				latest = it->second;
				pendingPositions_.erase(it);
			}

			if (!EnsureConnected())
			{
				spdlog::error("[DB] town position save skipped (no connection) characterId={}", characterId);
				return;
			}
			DoSaveTownPosition(characterId, latest);
		});
	// 돌려줄 결과가 없으므로 logicIo_로 다시 post하지 않는다.
}

AuthResult MySqlAccountStore::DoRegister(const std::string& loginId, const std::string& password)
{
	// 1) 해시는 트랜잭션 밖에서 한다.
    // 약 165ms 걸리는데, 그동안 트랜잭션을 열어 두면 행 잠금이 그만큼 길어진다.
	const std::optional<std::string> hash = HashPassword(password);
	if (!hash)
	{
		return AuthResult::ServerError;
	}

	// 2) 계정 + 첫 월드의 캐릭터 4개를 한 트랜잭션으로. 하나라도 실패하면 전부 취소.
	Transaction transaction(conn_);
	if (!transaction.Begin())
	{
		spdlog::error("[DB] register begin failed: {}", mysql_error(conn_));
		return AuthResult::ServerError;
	}

	uint64_t accountId = 0;
	const AuthResult accountResult = InsertAccount(loginId, *hash, accountId);
	if (accountResult != AuthResult::Ok)
	{
		return accountResult; // IdTaken / ServerError, transaction 소멸자가 ROLLBACK
	}

	if (!InsertCharacters(accountId, kWorlds.front().id)) // 다른 월드 캐릭터는 그 월드에 처음 들어갈 때 만든다 (DoListCharacters)
	{
		return AuthResult::ServerError; // 계정 INSERT까지 ROLLBACK, 캐릭터 없는 계정이 남지 않는다
	}

	if (!transaction.Commit())
	{
		spdlog::error("[DB] register commit failed: {}", mysql_error(conn_));
		return AuthResult::ServerError;
	}

	spdlog::info("[DB] registered accountId={} with {} characters", accountId, kCharacterCount);
	return AuthResult::Ok;
}

AuthResult MySqlAccountStore::DoLogin(const std::string& loginId, const std::string& password, AccountInfo& outInfo)
{
	StmtPtr stmt(mysql_stmt_init(conn_));
	if (!stmt)
	{
		spdlog::error("[DB] mysql_stmt_init failed: {}", mysql_error(conn_));
		return AuthResult::ServerError;
	}

	constexpr std::string_view sql = "SELECT account_id,password_hash FROM accounts WHERE login_id = ?";
	if (mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())) != 0)
	{
		spdlog::error("[DB] login prepare failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	// 입력: login_id
	MYSQL_BIND param[1] = {};
	BindString(param[0], loginId);
	if (mysql_stmt_bind_param(stmt.get(), param))
	{
		spdlog::error("[DB] login bind param failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	if (mysql_stmt_execute(stmt.get()) != 0)
	{
		spdlog::error("[DB] login execute failed ({}): {}", mysql_stmt_errno(stmt.get()), mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}


	// 출력: SELECT 컬럼 순서대로.
	uint64_t accountId = 0;
	char hashBuf[128 + 1] = {}; // password_hash VARCHAR(128) ascii.
	unsigned long hashLen = 0;

	MYSQL_BIND result[2] = {};
	BindUInt64(result[0], accountId);
	BindOutString(result[1], hashBuf, sizeof(hashBuf), hashLen);

	if (mysql_stmt_bind_result(stmt.get(), result)) // 실패하면 true
	{
		spdlog::error("[DB] login bind result failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	// 결과를 클라 메모리로 다 받아 둔다 -> 아래 UPDATE를 같은 연결로 보낼 수 있다.
	if (mysql_stmt_store_result(stmt.get()) != 0)
	{
		spdlog::error("[DB] login store result failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	const int fetch = mysql_stmt_fetch(stmt.get());
	if (fetch == MYSQL_NO_DATA)
	{
		VerifyDummyPassword(password);
		return AuthResult::WrongCredentials; // ID 없음 (비번 틀림과 구분 안 함)
	}

	if (fetch != 0)
	{
		// 1: 에러, MYSQL_DATA_TRUNCATED: 버퍼가 작음 (스키마와 버퍼 크기 불일치 = 버그)
		spdlog::error("[DB] login fetch failed ({}): {}", fetch, mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	if (!VerifyPassword(std::string(hashBuf, hashLen), password))
	{
		return AuthResult::WrongCredentials;
	}

	outInfo.accountId = accountId;

	UpdateLastLogin(accountId);
	spdlog::info("[DB] login ok accountId={}", accountId);
	return AuthResult::Ok;
}

void MySqlAccountStore::UpdateLastLogin(uint64_t accountId)
{
	StmtPtr stmt(mysql_stmt_init(conn_));
	if (!stmt)
	{
		spdlog::warn("[DB] last_login stmt_init failed: {}", mysql_error(conn_));
		return;
	}

	constexpr std::string_view sql = "UPDATE accounts SET last_login_at = NOW() WHERE account_id = ?";
	MYSQL_BIND param[1] = {};
	BindUInt64(param[0], accountId);

	if (mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())) != 0
		|| mysql_stmt_bind_param(stmt.get(), param)
		|| mysql_stmt_execute(stmt.get()) != 0)
	{
		spdlog::warn("[DB] last_login update failed: {}", mysql_stmt_error(stmt.get()));
	}
}

// 트랜잭션 안에서 호출된다. 해시는 밖에서 받아 온다.
AuthResult MySqlAccountStore::InsertAccount(const std::string& loginId, const std::string& hash, uint64_t& outAccountId)
{
	StmtPtr stmt(mysql_stmt_init(conn_));
	if (!stmt)
	{
		spdlog::error("[DB] mysql_stmt_init failed: {}", mysql_error(conn_));
		return AuthResult::ServerError;
	}

	constexpr std::string_view sql = "INSERT INTO accounts (login_id, password_hash) VALUES (?, ?)";
	if (mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())) != 0)
	{
		spdlog::error("[DB] register prepare failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	MYSQL_BIND params[2] = {};
	BindString(params[0], loginId);
	BindString(params[1], hash); // 바뀜 -> *hash -> hash (이제 optional이 아니다.)

	if (mysql_stmt_bind_param(stmt.get(), params))
	{
		spdlog::error("[DB] register bind error: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	if (mysql_stmt_execute(stmt.get()) != 0)
	{
		if (mysql_stmt_errno(stmt.get()) == kErDupEntry)
		{
			return AuthResult::IdTaken; // accounts의 UNIQUE는 이제 login_id 하나뿐
		}
		spdlog::error("[DB] register execute failed ({}): {}", mysql_stmt_errno(stmt.get()), mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	outAccountId = mysql_stmt_insert_id(stmt.get()); // ★ 바뀜: 로그 대신 ID를 돌려준다
	return AuthResult::Ok;
}

// 트랜잭션 안에서 호출된다. 하나라도 실패하면 false->호출한 쪽이 전체 ROLLBACK.
bool MySqlAccountStore::InsertCharacters(uint64_t accountId, uint16_t worldId)
{
	StmtPtr stmt(mysql_stmt_init(conn_));
	if (!stmt)
	{
		spdlog::error("[DB] mysql_stmt_init failed: {}", mysql_error(conn_));
		return false;
	}

	// prepare는 한 번만 하고, 값만 바꿔 여러 번 execute한다. (SQL 파싱은 한 번만 한다)
	constexpr std::string_view sql = "INSERT INTO characters (account_id, world_id, slot, class_id, name) VALUES (?, ?, ?, ?, ?)";

	if (mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())) != 0)
	{
		spdlog::error("[DB] character prepare failed: {}", mysql_stmt_error(stmt.get()));
		return false;
	}

	for (uint8_t slot = 0;slot < kCharacterCount;++slot)
	{
		uint8_t classId = slot + 1; // 슬롯 0~3 ->클래스 1~4 (BindUInt8 non-const 참조라 변수로)
		bool inserted = false;

		for (int attempt = 0;attempt < kMaxNameAttempts;++attempt)
		{
			// 숫자 없는 이름은 400가지뿐이라 계정이 늘면 거의 다 쓰인다. 한 번 겹치면 바로 숫자를 붙인다.
			const std::string name = MakeRandomName(attempt > 0);

			// NAME은 반복마다 새 string이라 주소가 바뀐다. -> 매번 다시 bind
			MYSQL_BIND params[5] = {};
			BindUInt64(params[0], accountId);
			BindUInt16(params[1], worldId);
			BindUInt8(params[2], slot);
			BindUInt8(params[3], classId);
			BindString(params[4], name);

			if (mysql_stmt_bind_param(stmt.get(), params)) // 실패하면 true
			{
				spdlog::error("[DB] character bind failed: {}", mysql_stmt_error(stmt.get()));
				return false;
			}

			if (mysql_stmt_execute(stmt.get()) == 0)
			{
				inserted = true;
				break;
			}

			// 이름 중복만 재시도. innoDB는 실패한 이 문장만 취소하고 트랜잭션은 유지한다.
			const unsigned int err = mysql_stmt_errno(stmt.get());
			const std::string_view msg = mysql_stmt_error(stmt.get());
			if (err != kErDupEntry || !msg.ends_with("'characters.name'"))
			{
				spdlog::error("[DB] character insert failed ({}): {}", err, msg);
				return false;
			}

			spdlog::info("[DB] character name taken, retry ({}/{})", attempt + 1, kMaxNameAttempts);
		}

		if (!inserted)
		{
			spdlog::error("[DB] no free character name for accountId={} slot={}", accountId, slot);
			return false;
		}

	}
	
	return true;
}

std::string MySqlAccountStore::MakeRandomName(bool withNumber)
{
	static constexpr std::array<std::string_view, 20> kAdjectives = {
	"용감한", "조용한", "날쌘", "차가운", "뜨거운", "푸른", "붉은", "은빛", "황금빛", "고요한",
	"사나운", "지혜로운", "떠도는", "잠든", "빛나는", "어두운", "거친", "단단한", "외로운", "빠른" };
	static constexpr std::array<std::string_view, 20> kNouns = {
		"늑대", "매", "곰", "여우", "사자", "호랑이", "까마귀", "독수리", "표범", "별",
		"달", "검", "방패", "바람", "불꽃", "서리", "그림자", "파도", "기사", "사냥꾼" };


	// [0, size-1] 균등 분포. rng_() % size를 쓰면 앞쪽 값이 아주 조금 더 자주 나온다(modulo bias)
	std::uniform_int_distribution<size_t> pickAdj(0, kAdjectives.size() - 1);
	std::uniform_int_distribution<size_t> PickNoun(0, kNouns.size() - 1);

	std::string name;
	name += kAdjectives[pickAdj(rng_)];
	name += kNouns[PickNoun(rng_)];

	if (withNumber)
	{
		std::uniform_int_distribution<int> pickNum(1000, 9999); // 항상 네 자리 (400 x 9000 = 360만 가지).
		name += std::to_string(pickNum(rng_));
	}

	
	return name;
}

AuthResult MySqlAccountStore::DoListCharacters(uint64_t accountId, uint16_t worldId, std::vector<CharacterInfo>& out)
{
	const AuthResult result = SelectCharacters(accountId, worldId, out);
	if (result != AuthResult::Ok || worldId == 0 || !out.empty())
	{
		return result;
	}

	// 이 월드에 처음 들어온 계정. DB 스레드는 하나라 같은 계정의 생성이 겹치지 않는다.
	Transaction transaction(conn_);
	if (!transaction.Begin())
	{
		spdlog::error("[DB] character create begin failed: {}", mysql_error(conn_));
		return AuthResult::ServerError;
	}
	if (!InsertCharacters(accountId, worldId))
	{
		return AuthResult::ServerError; // transaction 소멸자가 ROLLBACK
	}
	if (!transaction.Commit())
	{
		spdlog::error("[DB] character create commit failed: {}", mysql_error(conn_));
		return AuthResult::ServerError;
	}

	spdlog::info("[DB] created {} characters accountId={} world={}", kCharacterCount, accountId, worldId);
	return SelectCharacters(accountId, worldId, out);
}

AuthResult MySqlAccountStore::SelectCharacters(uint64_t accountId, uint16_t worldId, std::vector<CharacterInfo>& out)
{
	out.clear();

	StmtPtr stmt(mysql_stmt_init(conn_));
	if (!stmt)
	{
		spdlog::error("[DB] mysql_stmt_init failed: {}", mysql_error(conn_));
		return AuthResult::ServerError;
	}

	constexpr std::string_view sql = "SELECT c.character_id, c.slot, c.class_id, c.name, c.level, p.x, p.y, p.z, p.yaw, "
		"(SELECT COALESCE(UNIX_TIMESTAMP(MAX(r.cleared_at)), 0) FROM raid_clear_members m JOIN raid_clears r ON r.clear_id = m.clear_id "
		"WHERE m.character_id = c.character_id AND r.raid_id = 1), c.world_id FROM characters c LEFT JOIN character_positions p ON p.character_id = c.character_id AND p.zone_id = 1 WHERE c.account_id = ? AND (? = 0 OR c.world_id = ?) ORDER BY c.world_id, c.slot";
	if (mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())) != 0)
	{
		spdlog::error("[DB] character list prepare failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	// 입력: accountId, worldId (0이면 월드로 거르지 않는다).
	MYSQL_BIND param[3] = {};
	BindUInt64(param[0], accountId);
	BindUInt16(param[1], worldId);
	BindUInt16(param[2], worldId);
	if (mysql_stmt_bind_param(stmt.get(), param))
	{
		spdlog::error("[DB] character list bind param failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}


	if (mysql_stmt_execute(stmt.get()) != 0)
	{
		spdlog::error("[DB] character list execute failed ({}): {}", mysql_stmt_errno(stmt.get()), mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}


	// 출력: SELECT 컬럼 순서대로, fetch할 때마다 이 변수들이 다음 행 값을 덮어써진다.
	uint64_t characterId = 0;
	uint8_t slot = 0;
	uint8_t classId = 0;
	char nameBuf[32 * 4 + 1] = {}; // VARCHAR(32) utf8mb4: 글자당 최대 4바이트.
	unsigned long nameLen = 0;
	uint16_t level = 0;
	float posX = 0.0f;
	float posY = 0.0f;
	float posZ = 0.0f;
	float posYaw = 0.0f;
	bool posNull = false;			// LEFT JOIN에서 위치 행이 없으면 true.
	int64_t lastClearAt = 0;
	uint16_t rowWorldId = 0;

	MYSQL_BIND result[11] = {};
	BindUInt64(result[0], characterId);
	BindUInt8(result[1], slot);
	BindUInt8(result[2], classId);
	BindOutString(result[3], nameBuf, sizeof(nameBuf), nameLen);
	BindUInt16(result[4], level);
	BindFloat(result[5], posX, &posNull);   // ← 추가: x 하나로 행 유무 판단
	BindFloat(result[6], posY);
	BindFloat(result[7], posZ);
	BindFloat(result[8], posYaw);
	BindInt64(result[9], lastClearAt);
	BindUInt16(result[10], rowWorldId);

	if (mysql_stmt_bind_result(stmt.get(), result))
	{
		spdlog::error("[DB] character list bind result failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	if (mysql_stmt_store_result(stmt.get()) != 0)
	{
		spdlog::error("[DB] character list store result failed: {}", mysql_stmt_error(stmt.get()));
		return AuthResult::ServerError;
	}

	out.reserve(static_cast<size_t>(mysql_stmt_num_rows(stmt.get())));

	int fetch = 0;
	while ((fetch = mysql_stmt_fetch(stmt.get())) == 0)
	{
		CharacterInfo info;
		info.characterId = characterId;
		info.worldId = rowWorldId;
		info.slot = slot;
		info.classId = classId;
		info.name.assign(nameBuf, nameLen);
		info.level = level;
		info.lastClearAt = lastClearAt;

		if (!posNull)
		{
			info.townPos = TownPosition{ posX,posY,posZ,posYaw };
		}

		out.push_back(std::move(info));
	}

	if (fetch != MYSQL_NO_DATA)
	{
		// 1: 에러, MYSQL_DATA_TRUNCATED: 버퍼가 작음 (스키마와 버퍼 크기 불일치 = 버그)
		spdlog::error("[DB] character list fetch failed ({}): {}", fetch, mysql_stmt_error(stmt.get()));
		out.clear();
		return AuthResult::ServerError;
	}

	spdlog::info("[DB] character list accountId={} world={} count={}", accountId, worldId, out.size());
	return AuthResult::Ok;
}

void MySqlAccountStore::DoSaveTownPosition(uint64_t characterId, TownPosition pos)
{
	StmtPtr stmt(mysql_stmt_init(conn_));

	if (!stmt)
	{
		spdlog::error("[DB] town position stmt_init failed: {}", mysql_error(conn_));
		return;
	}

	// upsert: 첫 저장이라면 INSERT, (character_id, zone_id) 행이 있으면 UPDATE, 쿼리 하나라 원자적이다.
	// "AS n"은 새로 넣으려던 값의 별칭 (MySQL 8.0.19+, VALUES() 함수 대체).
	constexpr std::string_view sql =
		"INSERT INTO character_positions (character_id, zone_id, x, y, z, yaw) VALUES (?, 1, ?, ?, ?, ?) AS n "
		"ON DUPLICATE KEY UPDATE x= n.x, y = n.y, z = n.z, yaw = n.yaw";

	MYSQL_BIND param[5] = {};
	BindUInt64(param[0], characterId);
	BindFloat(param[1], pos.x);
	BindFloat(param[2], pos.y);
	BindFloat(param[3], pos.z);
	BindFloat(param[4], pos.yaw);

	if (mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())) != 0
		|| mysql_stmt_bind_param(stmt.get(), param)
		|| mysql_stmt_execute(stmt.get()) != 0)
	{
		// 없는 characterId면 FK 위반(1452). 이전 위치는 그대로 남는다.
		spdlog::error("[DB] town position save failed characterId={} ({}): {}",
			characterId, mysql_stmt_errno(stmt.get()), mysql_stmt_error(stmt.get()));
		return;
	}

	spdlog::info("[DB] town position saved characterId={} ({:.0f}, {:.0f}, {:.0f}) yaw={:.0f}",
		characterId, pos.x, pos.y, pos.z, pos.yaw);
}

void MySqlAccountStore::SaveRaidClear(RaidClearRecord record, RaidClearCallback raidClearCallback)
{
	// 다시 만들 수 없는 기록이고 수가 적으므로 대기열 제한(TryReserveJob)으로 버리지 않는다.
	asio::post(dbIo_, [this, record = std::move(record), raidClearCallback = std::move(raidClearCallback)]() mutable
		{
			RaidClearSaveResult result;
			const uint64_t clearId = EnsureConnected() ? InsertRaidClear(record) : 0;
			result.saved = clearId != 0;
			if (!result.saved)
			{
				// 손으로 복구할 수 있게 누가 언제 깼는지 남긴다.
				std::string ids;
				for (const RaidClearMember& member : record.members)
				{
					ids += std::to_string(member.characterId) + " ";
				}
				spdlog::error("[DB] raid clear NOT saved: clearedAt={} characters={}", record.clearedAt, ids);
			}

			// 이 연결 하나만 기록을 넣으므로 방금 넣은 행이 가장 작은 번호면 최초다.
			uint64_t firstClearId = 0;
			if (result.saved && LoadFirstRaidClear(firstClearId, result.firstClear))
			{
				result.isFirst = firstClearId == clearId;
			}
			asio::post(logicIo_, [raidClearCallback = std::move(raidClearCallback), result = std::move(result)]() mutable
				{
					raidClearCallback(std::move(result));
				});
		});
}

uint64_t MySqlAccountStore::InsertRaidClear(const RaidClearRecord& record)
{
	Transaction transaction(conn_);
	StmtPtr clearStmt(mysql_stmt_init(conn_));
	StmtPtr memberStmt(mysql_stmt_init(conn_));
	if (!clearStmt || !memberStmt || !transaction.Begin())
	{
		spdlog::error("[DB] raid clear begin failed: {}", mysql_error(conn_));
		return 0;
	}

	constexpr std::string_view clearSql = "INSERT INTO raid_clears (raid_id, cleared_at) VALUES (?, FROM_UNIXTIME(?))";
	uint8_t raidId = kRaidIdKamen;
	int64_t clearedAt = record.clearedAt;
	MYSQL_BIND clearParam[2] = {};
	BindUInt8(clearParam[0], raidId);
	BindInt64(clearParam[1], clearedAt);
	if (mysql_stmt_prepare(clearStmt.get(), clearSql.data(), static_cast<unsigned long>(clearSql.size())) != 0
		|| mysql_stmt_bind_param(clearStmt.get(), clearParam)
		|| mysql_stmt_execute(clearStmt.get()) != 0)
	{
		spdlog::error("[DB] raid clear insert failed ({}): {}", mysql_stmt_errno(clearStmt.get()), mysql_stmt_error(clearStmt.get()));
		return 0;
	}
	uint64_t clearId = mysql_stmt_insert_id(clearStmt.get());

	constexpr std::string_view memberSql = "INSERT INTO raid_clear_members (clear_id, character_id, slot, class_id, name) VALUES (?, ?, ?, ?, ?)";
	if (mysql_stmt_prepare(memberStmt.get(), memberSql.data(), static_cast<unsigned long>(memberSql.size())) != 0)
	{
		spdlog::error("[DB] raid clear member prepare failed: {}", mysql_stmt_error(memberStmt.get()));
		return 0;
	}
	for (size_t i = 0; i < record.members.size(); ++i)
	{
		const RaidClearMember& member = record.members[i];
		uint64_t characterId = member.characterId;
		uint8_t slot = static_cast<uint8_t>(i);
		uint8_t classId = member.classId;
		MYSQL_BIND param[5] = {};
		BindUInt64(param[0], clearId);
		BindUInt64(param[1], characterId);
		BindUInt8(param[2], slot);
		BindUInt8(param[3], classId);
		BindString(param[4], member.name);
		if (mysql_stmt_bind_param(memberStmt.get(), param) || mysql_stmt_execute(memberStmt.get()) != 0)
		{
			spdlog::error("[DB] raid clear member insert failed ({}): {}", mysql_stmt_errno(memberStmt.get()), mysql_stmt_error(memberStmt.get()));
			return 0;
		}
	}

	if (!transaction.Commit())
	{
		spdlog::error("[DB] raid clear commit failed: {}", mysql_error(conn_));
		return 0;
	}
	spdlog::info("[DB] raid clear saved clearId={} members={}", clearId, record.members.size());
	return clearId;
}

bool MySqlAccountStore::LoadFirstRaidClear(uint64_t& outClearId, RaidClearRecord& out)
{
	StmtPtr stmt(mysql_stmt_init(conn_));
	constexpr std::string_view sql =
		"SELECT r.clear_id, UNIX_TIMESTAMP(r.cleared_at), m.character_id, m.class_id, m.name FROM raid_clears r "
		"JOIN raid_clear_members m ON m.clear_id = r.clear_id "
		"WHERE r.clear_id = (SELECT MIN(clear_id) FROM raid_clears WHERE raid_id = ?) ORDER BY m.slot";

	uint8_t raidId = kRaidIdKamen;
	MYSQL_BIND param[1] = {};
	BindUInt8(param[0], raidId);

	RaidClearMember member;
	char nameBuf[32 * 4 + 1] = {};
	unsigned long nameLen = 0;
	MYSQL_BIND result[5] = {};
	BindUInt64(result[0], outClearId);
	BindInt64(result[1], out.clearedAt);
	BindUInt64(result[2], member.characterId);
	BindUInt8(result[3], member.classId);
	BindOutString(result[4], nameBuf, sizeof(nameBuf), nameLen);

	if (!stmt
		|| mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())) != 0
		|| mysql_stmt_bind_param(stmt.get(), param)
		|| mysql_stmt_execute(stmt.get()) != 0
		|| mysql_stmt_bind_result(stmt.get(), result)
		|| mysql_stmt_store_result(stmt.get()) != 0)
	{
		spdlog::error("[DB] first raid clear query failed: {}", stmt ? mysql_stmt_error(stmt.get()) : mysql_error(conn_));
		return false;
	}

	int fetch = 0;
	while ((fetch = mysql_stmt_fetch(stmt.get())) == 0)
	{
		member.name.assign(nameBuf, nameLen);
		out.members.push_back(member);
	}
	if (fetch != MYSQL_NO_DATA)
	{
		spdlog::error("[DB] first raid clear fetch failed ({}): {}", fetch, mysql_stmt_error(stmt.get()));
		out.members.clear();
		return false;
	}
	return !out.members.empty();
}

bool MySqlAccountStore::EnsureConnected()
{
	if (conn_ && mysql_ping(conn_) == 0)
	{
		return true; // 살아있음을 확인.
	}

	if (conn_)
	{
		// wait_timeout(기본 8시간) MySQL 재시작, 네트워크 끊김 등.
		spdlog::warn("[DB] connection lost({}), reconnecting", mysql_error(conn_));
		mysql_close(conn_); // Connect()가 mysql_init을 새로 하므로 먼저 닫아야 새지 않는다.
		conn_ = nullptr;
	}

	if (!Connect())
	{
		spdlog::warn("[DB] reconnect failed");
		return false;
	}

	spdlog::info("[DB] reconnected");
	return true;
}

bool MySqlAccountStore::Connect()
{

	conn_ = mysql_init(nullptr);
	if (!conn_)
	{
		spdlog::critical("[DB] mysql_init failed (out of memory)");
		return false;
	}

	mysql_options(conn_, MYSQL_SET_CHARSET_NAME, "utf8mb4");
	mysql_options(conn_, MYSQL_OPT_CONNECT_TIMEOUT, &kDbTimeoutSec);
	mysql_options(conn_, MYSQL_OPT_READ_TIMEOUT, &kDbTimeoutSec);
	mysql_options(conn_, MYSQL_OPT_WRITE_TIMEOUT, &kDbTimeoutSec);

	if (!mysql_real_connect(conn_, config_.host.c_str(), config_.user.c_str(), config_.password.c_str(), config_.database.c_str(), config_.port, nullptr, 0))
	{
		spdlog::critical("[DB] connect failed: {}", mysql_error(conn_));
		mysql_close(conn_);
		conn_ = nullptr;
		return false;
	}

	spdlog::info("[DB] connected (Server {}, charset {})", mysql_get_server_info(conn_), mysql_character_set_name(conn_));
	return true;
}

bool MySqlAccountStore::CheckSchemaVersion()
{
	// 값이 들어가지 않는 고정 SQL이라 prepared가 아니어도 된다.
	if (mysql_query(conn_, "SELECT COALESCE(MAX(version),0) FROM schema_migrations") != 0)
	{
		spdlog::critical("[DB] schema check failed: {} (run db/migrate.ps1)", mysql_error(conn_));
		return false;
	}

	MYSQL_RES* result = mysql_store_result(conn_);
	MYSQL_ROW row = result ? mysql_fetch_row(result) : nullptr;
	const unsigned int version = (row && row[0]) ? static_cast<unsigned int>(std::stoul(row[0])) : 0;
	mysql_free_result(result); // nullptr여도 안전

	if (version < kRequiredSchemaVersion)
	{
		spdlog::critical("[DB] schema version {} < required {} (run db/migrate.ps1)", version, kRequiredSchemaVersion);
		return false;
	}

	spdlog::info("[DB] schema version {}", version);
	return true;
}
