#include "DediLauncher.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "windows.h"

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

bool DediLauncher::CanLaunch() const
{
	if (!Enabled() || AllocatePort() == 0)
	{
		return false;
	}
	std::error_code ec; // 예외 대신 false.
	return std::filesystem::is_regular_file(Utf8ToWide(config_.exePath), ec);
}

uint16_t DediLauncher::LaunchRaid()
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

	// CreateProcessW의 lpCommandLine은 내부적으로 수정될 수 있으므로 수정 가능한 std::wstring 버퍼를 넘긴다.
	const std::string cmdUtf8 =
		"\"" + config_.exePath + "\" "
		+ config_.mapPath
		+ " -port=" + std::to_string(port)
		+ " -DediRole=raid"
		+ " -MatchServer=" + config_.matchServerAddr
		+ " -PublicIp=" + config_.publicIp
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

	if (jobHandle_)
	{
		if (!AssignProcessToJobObject(static_cast<HANDLE>(jobHandle_), pi.hProcess))
		{
			spdlog::warn("[Launcher] AssignProcessToJobObject failed for pid {} (err={})", pi.dwProcessId, GetLastError());
		}
	}

	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);	// 스레드 핸들은 더 이상 쓰지 않으므로 즉시 닫는다 (핸들 누수 방지).

	processes_.emplace(port, LaunchedProcess{ pi.hProcess,pi.dwProcessId });
	spdlog::info("[Launcher] launched raid dedi pid={} port={}", pi.dwProcessId, port);

	return port;
}

std::vector<uint16_t> DediLauncher::PollExited()
{
	std::vector<uint16_t> exitedPorts;

	for (auto it = processes_.begin();it != processes_.end();)
	{
		HANDLE handle = static_cast<HANDLE>(it->second.processHandle);
		// 타임 아웃 0ms: 블로킹 없이 이미 종료됐는지만 즉시 확인한다(로직 스레드를 막으면 안 된다).
		const DWORD wait = WaitForSingleObject(handle, 0);
		if (wait == WAIT_OBJECT_0)
		{
			DWORD exitCode = 0;
			GetExitCodeProcess(handle, &exitCode);
			spdlog::info("[Launcher] raid dedi pid={} port={} exited (code={})", it->second.pid, it->first, exitCode);
			CloseHandle(handle);
			exitedPorts.push_back(it->first);
			it = processes_.erase(it);
		}
		else
		{
			++it;
		}
	}
	return exitedPorts;
}

void DediLauncher::Stop(uint16_t port)
{
	auto it = processes_.find(port);
	if (it == processes_.end())
	{
		return;
	}

	HANDLE handle = static_cast<HANDLE>(it->second.processHandle);
	spdlog::info("[Launcher] stopping raid dedi pid={} port={}", it->second.pid, port);
	TerminateProcess(handle, 0);
	CloseHandle(handle);
	processes_.erase(it);
}

bool DediLauncher::IsManaged(uint16_t port) const
{
	return processes_.contains(port);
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
