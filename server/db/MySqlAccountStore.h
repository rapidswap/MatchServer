#pragma once
#include <asio.hpp>
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <random>
#include <unordered_map>
#include "logic/IAccountStore.h"
#include "db/DbConfig.h"

struct MYSQL; // mysql.h 전체를 헤더에 끌고 오지 않으려고 전방 선언만.

// MySQL 계정 저장소. 쿼리와 해시는 전용 DB 스레드 하나에서만 돈다.
// 결과 콜백은 logicIo로 post해서 로직 스레드에서 호출한다. (IAccountStore).

class MySqlAccountStore :public IAccountStore
{
public:
	MySqlAccountStore(DbConfig config, asio::io_context& logicIo);
	~MySqlAccountStore() override;

	MySqlAccountStore(const MySqlAccountStore&) = delete;
	MySqlAccountStore& operator=(const MySqlAccountStore&) = delete;

	// DB에 접속하고 DB 스레드를 띄운다. false면 서버를 띄우면 안된다.
	// onThreadError: DB 스레드가 예외로 멈추면 그 스레드에서 한 번 호출한다 (서버 종료용).
	bool Start(std::function<void()> onThreadError);
	// 남은 작업을 다 처리하고 스레드 종료 -> 연겨 닫기. 여러 번 불려도 된다.
	void Stop();

	virtual void Register(std::string loginId, std::string password, RegisterCallback registerCallback) override;
	virtual void Login(std::string loginId, std::string password, LoginCallback loginCallback) override;

	virtual void ListCharacters(uint64_t accountId, uint16_t worldId, CharacterListCallback characterListCallback) override;

	virtual void SaveTownPosition(uint64_t characterId, TownPosition pos) override;

	virtual void SaveRaidClear(RaidClearRecord record, RaidClearCallback raidClearCallback) override;

private:
	// 요청을 DB 대기열에 넣을 자리를 잡는다. 가득 찼으면 false (호출한 쪽이 ServerError로 응답). 로직 스레드에서만 호출.
	bool TryReserveJob();
	bool Connect();

	// DB 스레드에서만 호출. 연결이 끊겼으면 다시 연결한다. 실패하면 false.
	bool EnsureConnected();

	// 스키마 마이그레이션 버전을 확인.
	bool CheckSchemaVersion();

	// 아래는 DB 스레드에서만 호출한다 (블로킹).
	AuthResult DoRegister(const std::string& loginId, const std::string& password);

	// 성공하면 outInfo를 채운다.
	AuthResult DoLogin(const std::string& loginId, const std::string& password, AccountInfo& outInfo);

	// 실패해도 로그인은 성공으로 둔다.(부가정보)
	void UpdateLastLogin(uint64_t accountId);

	AuthResult InsertAccount(const std::string& loginId, const std::string& hash, uint64_t& outAccountId);

	// 그 월드에 캐릭터 4개를 만든다. 트랜잭션 안에서 부른다.
	bool InsertCharacters(uint64_t accountId, uint16_t worldId);

	std::string MakeRandomName(bool withNumber);

	// 그 월드에 캐릭터가 없으면 만들고 다시 읽는다. worldId 0이면 모든 월드를 읽기만 한다.
	AuthResult DoListCharacters(uint64_t accountId, uint16_t worldId, std::vector<CharacterInfo>& out);

	// 성공하면 out을 월드, slot 순서로 채운다. 실패하면 out은 비어있다. worldId 0이면 모든 월드.
	AuthResult SelectCharacters(uint64_t accountId, uint16_t worldId, std::vector<CharacterInfo>& out);

	// 실패해도 에러 로그만 남긴다.
	void DoSaveTownPosition(uint64_t characterId, TownPosition pos);

	// 클리어와 멤버를 한 트랜잭션으로 저장한다. 0이면 실패.
	uint64_t InsertRaidClear(const RaidClearRecord& record);
	// 전 서버 최초 클리어. outClearId와 out을 채운다. 실패하면 false.
	bool LoadFirstRaidClear(uint64_t& outClearId, RaidClearRecord& out);

private:
	DbConfig config_;
	asio::io_context& logicIo_;
	asio::io_context dbIo_;
	asio::executor_work_guard<asio::io_context::executor_type> dbGuard_;
	std::atomic<size_t> pendingJobs_ = 0; // DB 스레드가 아직 시작하지 않은 요청 수 (위치 저장은 pendingPositions_로 따로 제한).

	std::mutex positionMutex_;
	std::unordered_map<uint64_t, TownPosition> pendingPositions_; // characterId -> 저장을 기다리는 최신 위치. positionMutex_로 보호.

	MYSQL* conn_ = nullptr; // DB 스레드 전용 (Start 전/ Stop 후에만 메인 스레드가 안정)

	std::mt19937 rng_{ std::random_device{}() }; // DB전용 스레드.

	std::jthread dbThread_; // 마지막 선언해야 파괴될 때 가장 먼저 join  한다.


};