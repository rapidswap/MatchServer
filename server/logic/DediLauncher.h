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

	// 지금 레이드 데디를 하나 더 띄울 수 있는가 (실행 파일이 있고 빈 포트가 있음). 실제로 띄우지는 않는다.
	bool CanLaunch() const;

	// 빈 포트를 배정하고 레이드 데디 프로세스를 띄운다. 성공하면 배정된 포트, 실패하면 0.
	uint16_t LaunchRaid();

	// 이미 종료된 프로세스를 수거하고, 반환된 포트 목록을 돌려준다. (OnTick에서 1초마다 호출).
	std::vector<uint16_t> PollExited();

	// 실행 중인 프로세스를 종료하고 포트를 반납한다. (부팅 취소, 레이드 종료).
	void Stop(uint16_t port);

	// 이 실행기가 직접 띄워 관리 중인 포트인지 (수동 실행 데디와 구분).
	bool IsManaged(uint16_t port) const;

private:
	struct LaunchedProcess
	{
		void* processHandle = nullptr;		// HANDLE (windows.h를 헤더에 노출하고 싶지 않아서).
		uint32_t pid = 0;
	};

	uint16_t AllocatePort() const;

	RaidLauncherConfig config_;
	std::optional<std::string> dediKey_;
	void* jobHandle_ = nullptr;									// Windows Job Object (MatchServer 종료 시 자식 데디 자동 정리).
	std::unordered_map<uint16_t, LaunchedProcess> processes_;	// key: 배정된 게임 포트

};