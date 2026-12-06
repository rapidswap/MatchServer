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
	}

	spdlog::info("[GameConfig] minMembersToStart={}", gameConfig.minMembersToStart);

	return gameConfig;
}
