#include "DbConfig.h"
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

std::optional<std::string> LoadDediKey(const std::string& path)
{
	std::ifstream file(path);
	if (!file)
	{
		spdlog::error("[DediConfig] cannot open {}", path);
		return std::nullopt;
	}

	// parse_error의 what()에는 파일 일부(비밀 키·비밀번호 포함 가능)가 실리므로 예외 대신 false 파싱.
	const nlohmann::json dediJson = nlohmann::json::parse(file, nullptr, false);
	if (dediJson.is_discarded() || !dediJson.is_object())
	{
		spdlog::warn("[DediConfig] invalid json in {} (dedi register disabled)", path);
		return std::nullopt;
	}

	auto dediIt = dediJson.find("dedi");
	if (dediIt == dediJson.end() || !dediIt->is_object())
	{
		spdlog::warn("[DediConfig] no dedi.key in {} (dedi register disabled)", path);
		return std::nullopt;
	}

	auto keyIt = dediIt->find("key");
	if (keyIt == dediIt->end() || !keyIt->is_string())
	{
		spdlog::warn("[DediConfig] no dedi.key in {} (dedi register disabled)", path);
		return std::nullopt;
	}

	std::string key = keyIt->get<std::string>();
	if (key.empty())
	{
		spdlog::warn("[DediConfig] dedi.key is empty, dedi register disabled");
		return std::nullopt;
	}
	spdlog::info("[DediConfig] dedi key loaded ({} chars)", key.size()); // 값은 찍지 않는다
	return key;
}
