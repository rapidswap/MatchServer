#pragma once
#include <array>
#include <cstdint>
#include <string_view>

// 월드(서버) 목록. 비밀값이 아니라 커밋되는 상수다. 지금은 1개만 연다.
struct WorldDef
{
	uint16_t id;
	std::string_view name; // UTF-8 (/utf-8 컴파일 옵션)
};

inline constexpr std::array kWorlds = {
	WorldDef{1,"루페온"},
	WorldDef{2,"실리안"},
};

// 목록에 없으면 nullptr, 클라가 보낸 숫자를 그대로 받으므로 int64_t로 받는다.
inline const WorldDef* FindWorld(int64_t id)
{
	for (const WorldDef& world : kWorlds)
	{
		if (world.id == id)
		{
			return &world;
		}
	}
	return nullptr;
}