#include <asio.hpp>
#include <atomic>
#include <functional>
#include <optional>
#include <thread>
#include <csignal>
#include "net/Listener.h"
#include "logic/GameServer.h"
#include "db/DbConfig.h"
#include "db/PasswordHasher.h"
#include "db/MySqlAccountStore.h"
#include <mysql/mysql.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
	// Windows 콘솔을 실수로 클릭했을 때 빠른 편집 모드(QuickEdit)로 서버 출력이 멈추는 현상을 막는다.
	void DisableConsoleQuickEdit()
	{
#ifdef _WIN32
		HANDLE hInput = GetStdHandle(STD_INPUT_HANDLE);
		if (hInput == INVALID_HANDLE_VALUE || hInput == nullptr)
		{
			return;
		}
		DWORD mode = 0;
		if (GetConsoleMode(hInput, &mode))
		{
			mode &= ~ENABLE_QUICK_EDIT_MODE;
			mode |= ENABLE_EXTENDED_FLAGS;
			SetConsoleMode(hInput, mode);
		}
#endif
	}
}

int main()
{
	DisableConsoleQuickEdit();
	spdlog::set_pattern("[%H:%M:%S.%e] [%^%l%$] [t%t] %v");

	// 스레드가 생기기 전에 한 번, mysql_init이 자도응로 해주긴 한지만 그건 스레드가 안전하지 않다.
	if (mysql_library_init(0, nullptr, nullptr) != 0)
	{
		spdlog::critical("[DB] mysql_library_init failed");
		return 1;
	}

	if (!InitPasswordHasher())
	{
		return 1;
	}

	// DB 없이는 가입/로그인을 못 하므로 설정이나 접속이 안 되면 서버를 띄우지 않는다.
	const std::optional<DbConfig> dbConfig = LoadDbConfig("config/local.json");
	if (!dbConfig)
	{
		return 1;
	}

	std::atomic<bool> workerFailed = false;

	try
	{
		asio::io_context io;
		asio::io_context logicIo;
		auto logicGuard = asio::make_work_guard(logicIo);

		// 포트는 맨 나중에 열지만(emplace), 아래 종료 처리가 참조하므로 먼저 선언한다.
		std::optional<Listener> listener;

		// 공용 종료 처리. 어느 스레드에서 불러도 되고 여러 번 불려도 된다.
		// io를 바로 멈추면 strand에 넣은 닫기 작업이 버려지므로, listener를 닫은 뒤에 멈춘다.
		const auto requestShutdown = [&io, &logicIo, &listener]
			{
				logicIo.stop();
				if (listener)
				{
					listener->Stop([&io] { io.stop(); });
				}
				else
				{
					io.stop();
				}
			};

		// 작업 스레드가 예외로 멈추면 접속만 받고 처리는 못 하는 서버가 될 수 있다. 모두 멈춰 main이 정리하고 끝나게 한다.
		const auto onWorkerError = [&workerFailed, &requestShutdown]
			{
				workerFailed = true;
				requestShutdown();
			};

		// logicIo를 참조하므로 logicIo 보다 뒤에서 선언->logicIo보다 먼저 파괴 된다.
		MySqlAccountStore accountStore(*dbConfig, logicIo);
		if (!accountStore.Start(onWorkerError))
		{
			return 1;
		}

		GameServer gameServer(accountStore,LoadGameConfig("config/local.json"));


		// 1초마다 로직 틱. 타이머를 logicIo에 걸었으므로 콜백(OnTick)은 로직 스레드에서 실행된다.
		// 스레드들보다 먼저 선언해야 스레드 join 뒤에 파괴된다 (선언 역순 파괴).
		asio::steady_timer tickTimer(logicIo);
		std::function<void()> scheduleTick = [&]
			{
				tickTimer.expires_after(std::chrono::seconds(1));
				tickTimer.async_wait([&](const std::error_code& ec)
					{
						if (ec)
						{
							return; // 취소됨 (종료 중)
						}
						gameServer.OnTick(std::chrono::steady_clock::now());
						scheduleTick();
					});
			};
		scheduleTick();

		listener.emplace(io, logicIo, gameServer, uint16_t{ 7777 });   // 포트가 이미 사용 중이면 여기서 예외

		listener->Start();

		asio::signal_set signals(io, SIGINT, SIGTERM);
		signals.async_wait([&](std::error_code, int)
			{
				spdlog::info("shutting down...");
				requestShutdown();
			});

		std::jthread logicThread([&logicIo, &onWorkerError]
			{
				try
				{
					logicIo.run();
				}
				catch (const std::exception& e)
				{
					spdlog::critical("logic thread error: {}", e.what());
					onWorkerError();
				}
			});

		const unsigned threadCount = 4;
		spdlog::info("starting {} IO Threads", threadCount); 

		std::vector<std::jthread> threads;

		for (size_t i = 0; i < threadCount;++i)
		{
			threads.emplace_back([&io, &onWorkerError] {
				// 예외 뒤에도 run()으로 돌아간다. 닫기 작업을 실행할 IO 스레드가 남아 있어야 종료가 끝난다 (io.stop()이 루프를 끝낸다).
				while (true)
				{
					try
					{
						io.run();
						return;
					}
					catch (const std::exception& e)
					{
						spdlog::critical("io thread error: {}", e.what());
						onWorkerError();
					}
				}
				});
		}
	}
	catch (const std::exception& e)
	{
		spdlog::critical("server error: {}", e.what());
		return 1;
	}
	mysql_library_end();
	return workerFailed ? 1 : 0;
}
