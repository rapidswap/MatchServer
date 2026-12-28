#include "DbConfig.h"
#include "logic/RoomManager.h"
#include <fstream>

std::optional<DbConfig> LoadDbConfig(const std::string& path)
{
	std::ifstream file(path);
	if (!file)
	{
		spdlog::error("[DbConfig] cannot open {}", path);
		return std::nullopt;
	}

	try
	{
		const nlohmann::json j = nlohmann::json::parse(file);
		const nlohmann::json& db = j.at("db");

		DbConfig cfg;
		cfg.host = db.at("host").get<std::string>();
		cfg.port = db.at("port").get<uint16_t>();
		cfg.user = db.at("user").get<std::string>();
		cfg.password = db.at("password").get<std::string>();
		cfg.database = db.at("database").get<std::string>();

		spdlog::info("[DbConfig] {}@{}:{}/{}", cfg.user, cfg.host, cfg.port, cfg.database);
		return cfg;
	}
	catch (const std::exception& e)
	{
		// parse_error / out_of_range(키 없음) / type_error(타입 틀림)
		spdlog::error("[DbConfig] invalid {}: {}", path, e.what());
		return std::nullopt;
	}
}

GameConfig LoadGameConfig(const std::string& path)
{
	GameConfig gameConfig;

	std::ifstream file(path);
	if (!file)
	{
		spdlog::error("[GameConfig] cannot open {}", path);
		return gameConfig;
	}

	// 파싱 예외 메시지에는 파일 일부 (비밀값)가 실리므로 예외 없이 파싱한다.
	const nlohmann::json json = nlohmann::json::parse(file, nullptr, false);
	if (json.is_discarded() || !json.is_object())
	{
		spdlog::error("[GameConfig] bad json {}", path);
		return gameConfig;
	}

	// dedi.key
	if (auto dedi = json.find("dedi"); dedi != json.end() && dedi->is_object())
	{
		if (auto key = dedi->find("key"); key != dedi->end() && key->is_string() && !key->get_ref<const std::string&>().empty())
		{
			gameConfig.dediKey = key->get<std::string>();
		}
	}

	if (gameConfig.dediKey)
	{
		spdlog::info("[GameConfig] dedi key loaded ({} chars)", gameConfig.dediKey->size()); // 값은 찍지 않음.
	}
	else
	{
		spdlog::warn("[GameConfig] no dedi.key, dedi register disabled");
	}

	// raid.minMembersToStart
	if (auto raid = json.find("raid"); raid != json.end() && !raid->is_object())
	{
		spdlog::warn("[GameConfig] raid must be an object, use defaults");
	}
	else if (raid != json.end())
	{
		if (auto min = raid->find("minMembersToStart"); min != raid->end())
		{
			if (min->is_number_unsigned() && min->get<uint64_t>() >= 1 && min->get<uint64_t>() <= kMaxRoomMembers)
			{
				gameConfig.minMembersToStart = static_cast<uint32_t>(min->get<uint64_t>());
			}
			else
			{
				spdlog::warn("[GameConfig] raid.minMembersToStart must be 1~{}, use {}", kMaxRoomMembers, gameConfig.minMembersToStart);
			}
		}

		if (auto lock = raid->find("weeklyLock"); lock != raid->end())
		{
			if (lock->is_boolean())
			{
				gameConfig.weeklyLock = lock->get<bool>();
			}
			else
			{
				spdlog::warn("[GameConfig] raid.weeklyLock must be true/false, use {}", gameConfig.weeklyLock);
			}
		}

		if (auto sec = raid->find("readyCheckSec"); sec != raid->end())
		{
			if (sec->is_number_unsigned() && sec->get<uint64_t>() <= 600)
			{
				gameConfig.readyCheckSec = static_cast<uint32_t>(sec->get<uint64_t>());
			}
			else
			{
				spdlog::warn("[GameConfig] raid.readyCheckSec must be 0~600, use {}", gameConfig.readyCheckSec);
			}
		}
	}

	spdlog::info("[GameConfig] minMembersToStart={} weeklyLock={} readyCheckSec={}", gameConfig.minMembersToStart, gameConfig.weeklyLock, gameConfig.readyCheckSec);

	// matching (선택. 로컬 테스트에서 시간을 줄일 때).
	if (auto matching = json.find("matching"); matching != json.end() && matching->is_object())
	{
		const auto readSec = [&](const char* key, uint32_t& out)
			{
				auto it = matching->find(key);
				if (it == matching->end())
				{
					return;
				}
				if (it->is_number_unsigned() && it->get<uint64_t>() >= 1 && it->get<uint64_t>() <= 600)
				{
					out = static_cast<uint32_t>(it->get<uint64_t>());
				}
				else
				{
					spdlog::warn("[GameConfig] matching.{} must be 1~600, use {}", key, out);
				}
			};
		readSec("quickAfterSec", gameConfig.matchQuickAfterSec);
		readSec("acceptSec", gameConfig.matchAcceptSec);
	}
	spdlog::info("[GameConfig] matching quickAfterSec={} acceptSec={}", gameConfig.matchQuickAfterSec, gameConfig.matchAcceptSec);

	// raidLauncher (선택. exePath가 있으면 레이드 시작 시 데디 자동 실행).
	if (auto launcher = json.find("raidLauncher"); launcher != json.end() && launcher->is_object())
	{
		auto& raidConfig = gameConfig.raidLauncher;
		if (auto it = launcher->find("exePath"); it != launcher->end() && it->is_string())
		{
			raidConfig.exePath = it->get<std::string>();
		}
		if (auto it = launcher->find("mapPath"); it != launcher->end() && it->is_string() && !it->get_ref<const std::string&>().empty())
		{
			raidConfig.mapPath = it->get<std::string>();
		}
		if (auto it = launcher->find("publicIp"); it != launcher->end() && it->is_string() && !it->get_ref<const std::string&>().empty())
		{
			raidConfig.publicIp = it->get<std::string>();
		}
		if (auto it = launcher->find("matchServerAddr"); it != launcher->end() && it->is_string() && !it->get_ref<const std::string&>().empty())
		{
			raidConfig.matchServerAddr = it->get<std::string>();
		}
		if (auto it = launcher->find("portMin"); it != launcher->end() && it->is_number_unsigned())
		{
			const uint64_t val = it->get<uint64_t>();
			if (val >= 1024 && val <= 65535) raidConfig.portMin = static_cast<uint16_t>(val);
		}
		if (auto it = launcher->find("portMax"); it != launcher->end() && it->is_number_unsigned())
		{
			const uint64_t val = it->get<uint64_t>();
			if (val >= 1024 && val <= 65535) raidConfig.portMax = static_cast<uint16_t>(val);
		}
		if (raidConfig.portMin > raidConfig.portMax)
		{
			spdlog::warn("[GameConfig] raidLauncher portMin({}) > portMax({}), swap", raidConfig.portMin, raidConfig.portMax);
			std::swap(raidConfig.portMin, raidConfig.portMax);
		}
		if (auto it = launcher->find("maxInstances"); it != launcher->end() && it->is_number_unsigned() && it->get<uint64_t>() >= 1)
		{
			raidConfig.maxInstances = static_cast<uint32_t>(it->get<uint64_t>());
		}
		if (auto it = launcher->find("bootTimeoutSec"); it != launcher->end() && it->is_number_unsigned() && it->get<uint64_t>() >= 5)
		{
			raidConfig.bootTimeoutSec = static_cast<uint32_t>(it->get<uint64_t>());
		}
	}

	if (gameConfig.raidLauncher.Enabled())
	{
		const auto& raidConfig = gameConfig.raidLauncher;
		spdlog::info("[GameConfig] raidLauncher enabled: exe={} ports={}-{} max={} bootTimeout={}s",
			raidConfig.exePath, raidConfig.portMin, raidConfig.portMax, raidConfig.maxInstances, raidConfig.bootTimeoutSec);
	}
	else
	{
		spdlog::info("[GameConfig] raidLauncher disabled (no exePath)");
	}

	return gameConfig;
}
