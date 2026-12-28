#pragma once

#include "db/DbConfig.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>                 

// Windows에서 레이드 데디 프로세스를 동적으로 실행,검사,종료 한다.
// 단일 로직 스레드에서만 호출한다 (락 없음).

class DediLauncher
{
public:
	DediLauncher(RaidLauncherConfig config, std::optional<std::string> dediKey);
	~DediLauncher();

	DediLauncher(const DediLauncher&) = delete;
	DediLauncher& operator=(const DediLauncher&) = delete;

	bool Enabled() const { return config_.Enabled() && dediKey_.has_value(); }
	uint32_t BootTimeoutSec() const { return config_.bootTimeoutSec; }

	// 지금 더 띄울 수 있는 레이드 데디 수 (실행 파일이 없으면 0). 실제로 띄우지는 않는다.
	size_t LaunchCapacity() const;

	// 빈 포트를 배정하고 레이드 데디 프로세스를 띄운다. 성공하면 이 실행의 launchId, 실패하면 0.
	uint64_t LaunchRaid();

	// 종료가 확인된 프로세스를 수거하고 포트를 반납한다. 수거한 launchId 목록을 돌려준다. (OnTick에서 1초마다 호출).
	std::vector<uint64_t> PollExited();

	// 프로세스 종료를 요청한다 (부팅 취소, 레이드 종료). 포트는 PollExited가 종료를 확인한 뒤에 반납한다.
	// 포트는 재사용되므로 launchId로 찾는다. 모르는 launchId(0 포함)면 아무것도 안 한다.
	void Stop(uint64_t launchId);

	// 이 실행기가 띄워 아직 살아 있는 프로세스인지 (종료 요청한 것은 제외).
	bool IsManaged(uint64_t launchId) const;

	// 이 launchId의 프로세스가 살아 있고(종료 요청한 것은 제외) 배정한 포트가 port인지.
	bool MatchesPort(uint64_t launchId, uint16_t port) const;

	// 이 포트를 쓰고 있는 프로세스의 launchId (종료 중 포함). 직접 띄운 것이 아니면 0 (수동 실행 데디).
	// 등록에 launchId를 싣지 않는 옛 데디 빌드용.
	uint64_t FindLaunchId(uint16_t port) const;

private:
	struct LaunchedProcess
	{
		uint64_t launchId = 0;
		void* processHandle = nullptr;		// HANDLE (windows.h를 헤더에 노출하고 싶지 않아서).
		uint32_t pid = 0;
		bool stopping = false;				// 종료를 요청했고 아직 확인 전.
	};

	uint16_t AllocatePort() const;

	RaidLauncherConfig config_;
	std::optional<std::string> dediKey_;
	void* jobHandle_ = nullptr;									// Windows Job Object (MatchServer 종료 시 자식 데디 자동 정리).
	std::unordered_map<uint16_t, LaunchedProcess> processes_;	// key: 배정된 게임 포트
	uint64_t nextLaunchId_ = 1;									// 실행마다 발급. 재사용하지 않는다.
};