#include "DediLauncher.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "windows.h"

#include <algorithm>
#include <filesystem>
#include <system_error>

namespace
{
	// UTF-8 std::string -> Windows API용 UTF-16 std::wstring 변환 (한글 경로 대응).
	std::wstring Utf8ToWide(const std::string& utf8)
	{
		if (utf8.empty())
		{
			return {};
		}

		const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
		if (len <= 0)
		{
			return {};
		}

		std::wstring wide(static_cast<size_t>(len), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);

		return wide;
	}
}

DediLauncher::DediLauncher(RaidLauncherConfig config, std::optional<std::string> dediKey)
	:config_(std::move(config)),dediKey_(std::move(dediKey))
{
	if (!Enabled())
	{
		return;
	}

	// MatchServer가 종료(또는 크래시)될 때 자식 데디 프로세스도 OS가 같이 종료하도록 Job Object를 만든다.
	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job)
	{
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limitInfo{};
		limitInfo.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limitInfo, sizeof(limitInfo)))
		{
			jobHandle_ = job;
		}
		else
		{
			spdlog::warn("[Launcher] SetInformationJobObject failed (err={})", GetLastError());
			CloseHandle(job);
		}
	}
	else
	{
		spdlog::warn("[Launcher] CreateJobObjectW failed (err={})", GetLastError());
	}

	// 자식 프로세스가 상속받을 환경 변수 EK_DEDI_KEY 설정 (명령줄에 키를 넘기지 않는다).
	const std::wstring wideKey = Utf8ToWide(*dediKey_);
	if (!SetEnvironmentVariableW(L"EK_DEDI_KEY", wideKey.c_str()))
	{
		spdlog::error("[Launcher] SetEnvironmentVariableW(EK_DEDI_KEY) failed (err={})", GetLastError());
	}
}

DediLauncher::~DediLauncher()
{
	for (auto& [port, proc] : processes_)
	{
		if (proc.processHandle)
		{
			TerminateProcess(static_cast<HANDLE>(proc.processHandle), 0);
			CloseHandle(static_cast<HANDLE>(proc.processHandle));
		}
	}
	processes_.clear();

	if (jobHandle_)
	{
		CloseHandle(static_cast<HANDLE>(jobHandle_));
		jobHandle_ = nullptr;
	}
}

size_t DediLauncher::LaunchCapacity() const
{
	if (!Enabled() || processes_.size() >= config_.maxInstances)
	{
		return 0;
	}

	std::error_code ec; // 예외 대신 false.
	if (!std::filesystem::is_regular_file(Utf8ToWide(config_.exePath), ec))
	{
		return 0;
	}

	size_t freePorts = 0;
	for (uint32_t port = config_.portMin; port <= config_.portMax; ++port)
	{
		if (!processes_.contains(static_cast<uint16_t>(port)))
		{
			++freePorts;
		}
	}
	return std::min(freePorts, config_.maxInstances - processes_.size());
}

uint64_t DediLauncher::LaunchRaid()
{
	if (!Enabled())
	{
		return 0;
	}

	const uint16_t port = AllocatePort();
	if (port == 0)
	{
		spdlog::warn("[Launcher] no available port or maxInstances({}) reached (running={})", config_.maxInstances, processes_.size());
		return 0;
	}

	// 데디가 D2S_Register에 그대로 실어 보내 어느 실행인지 증명한다 (포트는 재사용되므로 포트만으로는 구분할 수 없다).
	const uint64_t launchId = nextLaunchId_++;

	// CreateProcessW의 lpCommandLine은 내부적으로 수정될 수 있으므로 수정 가능한 std::wstring 버퍼를 넘긴다.
	const std::string cmdUtf8 =
		"\"" + config_.exePath + "\" "
		+ config_.mapPath
		+ " -port=" + std::to_string(port)
		+ " -DediRole=raid"
		+ " -MatchServer=" + config_.matchServerAddr
		+ " -PublicIp=" + config_.publicIp
		+ " -LaunchId=" + std::to_string(launchId)
		+ " -log";

	std::wstring cmdLine = Utf8ToWide(cmdUtf8);
	if (cmdLine.empty())
	{
		spdlog::error("[Launcher] failed to convert command line to UTF-16");
		return 0;
	}

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_SHOWNORMAL;
	PROCESS_INFORMATION pi{};
	
	// CREATE_SUSPENDED로 띄운 뒤 Job Object에 묶고 ResumeThread한다.
	// DETACHED_PROCESS: 부모(MatchServer) 콘솔에서 분리해 언리얼 -log가 자체 로그 창을 띄우게 한다.
	const DWORD flags = CREATE_SUSPENDED | DETACHED_PROCESS;
	const BOOL ok = CreateProcessW(
		nullptr,
		cmdLine.data(),
		nullptr,
		nullptr,
		FALSE,
		flags,
		nullptr,	// nullptr = 부모 프로세스 환경(EK_DEDI_KEY) 상속
		nullptr,
		&si,
		&pi);


	if (!ok)
	{
		spdlog::error("[Launcher] CreateProcessW failed for port {} (err={}, exe={})", port, GetLastError(), config_.exePath);
		return 0;
	}

	// Job에 묶지 못하면 MatchServer가 죽을 때 고아로 남고, 깨우지 못하면 영원히 멈춰 있다. 둘 다 실행 실패로 본다.
	const char* failedStep = nullptr;
	if (jobHandle_ && !AssignProcessToJobObject(static_cast<HANDLE>(jobHandle_), pi.hProcess))
	{
		failedStep = "AssignProcessToJobObject";
	}
	else if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1))
	{
		failedStep = "ResumeThread";
	}

	if (failedStep)
	{
		spdlog::error("[Launcher] {} failed for pid {} port {} (err={}), terminate", failedStep, pi.dwProcessId, port, GetLastError());
		TerminateProcess(pi.hProcess, 1); // 아직 실행된 적이 없어 포트를 잡고 있지 않다.
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return 0;
	}
	CloseHandle(pi.hThread);	// 스레드 핸들은 더 이상 쓰지 않으므로 즉시 닫는다 (핸들 누수 방지).

	processes_.emplace(port, LaunchedProcess{ launchId, pi.hProcess, pi.dwProcessId });
	spdlog::info("[Launcher] launched raid dedi launchId={} pid={} port={}", launchId, pi.dwProcessId, port);

	return launchId;
}

std::vector<uint64_t> DediLauncher::PollExited()
{
	std::vector<uint64_t> exitedLaunchIds;

	for (auto it = processes_.begin();it != processes_.end();)
	{
		HANDLE handle = static_cast<HANDLE>(it->second.processHandle);
		// 타임 아웃 0ms: 블로킹 없이 이미 종료됐는지만 즉시 확인한다(로직 스레드를 막으면 안 된다).
		const DWORD wait = WaitForSingleObject(handle, 0);
		if (wait == WAIT_OBJECT_0)
		{
			DWORD exitCode = 0;
			GetExitCodeProcess(handle, &exitCode);
			spdlog::info("[Launcher] raid dedi launchId={} pid={} port={} exited (code={})", it->second.launchId, it->second.pid, it->first, exitCode);
			CloseHandle(handle);
			exitedLaunchIds.push_back(it->second.launchId);
			it = processes_.erase(it);
		}
		else
		{
			++it;
		}
	}
	return exitedLaunchIds;
}

void DediLauncher::Stop(uint64_t launchId)
{
	for (auto& [port, proc] : processes_)
	{
		if (proc.launchId != launchId || proc.stopping)
		{
			continue;
		}

		spdlog::info("[Launcher] stopping raid dedi launchId={} pid={} port={}", launchId, proc.pid, port);
		if (!TerminateProcess(static_cast<HANDLE>(proc.processHandle), 0))
		{
			// 이미 종료된 프로세스여도 실패한다. 어느 쪽이든 PollExited가 종료를 확인할 때까지 포트를 쥐고 있는다.
			spdlog::warn("[Launcher] TerminateProcess failed for pid {} (err={})", proc.pid, GetLastError());
		}
		proc.stopping = true;
		return;
	}
}

bool DediLauncher::IsManaged(uint64_t launchId) const
{
	return std::any_of(processes_.begin(), processes_.end(),
		[launchId](const auto& entry) { return entry.second.launchId == launchId && !entry.second.stopping; });
}

bool DediLauncher::MatchesPort(uint64_t launchId, uint16_t port) const
{
	auto it = processes_.find(port);
	return it != processes_.end() && it->second.launchId == launchId && !it->second.stopping;
}

uint64_t DediLauncher::FindLaunchId(uint16_t port) const
{
	auto it = processes_.find(port);
	return it == processes_.end() ? 0 : it->second.launchId;
}

uint16_t DediLauncher::AllocatePort() const
{
	if (processes_.size() >= config_.maxInstances)
	{
		return 0;
	}

	for (uint32_t port = config_.portMin; port <= config_.portMax; ++port)
	{
		const uint16_t candiate = static_cast<uint16_t>(port);
		if (!processes_.contains(candiate))
		{
			return candiate;
		}
	}

	return 0;
}
