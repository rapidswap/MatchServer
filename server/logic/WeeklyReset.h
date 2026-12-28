#pragma once
#include <cstdint>

// 주간 초기화: 매주 수요일 06:00 (한국 시간 = 화요일 21:00 UTC). 시각은 모두 유닉스 초.
// 서버 PC의 시간대 설정에 영향받지 않도록 UTC로만 계산한다. 한국은 서머타임이 없어 간격이 항상 7일이다.
constexpr int64_t kWeekSec = 7 * 24 * 60 * 60;
constexpr int64_t kFirstResetAt = 5 * 24 * 60 * 60 + 21 * 60 * 60; // 1970-01-06(화) 21:00 UTC.

// now가 속한 주의 시작 (가장 최근 초기화 시각).
constexpr int64_t LastWeeklyReset(int64_t now)
{
	return now - (now - kFirstResetAt) % kWeekSec;
}

constexpr int64_t SecondsToNextReset(int64_t now)
{
	return LastWeeklyReset(now) + kWeekSec - now;
}

// 2026-12-23(수) 06:00 KST = 1797973200
static_assert(LastWeeklyReset(1797973200) == 1797973200);				// 정각은 새 주.
static_assert(LastWeeklyReset(1797973199) == 1797973200 - kWeekSec);	// 05:59:59는 지난주.
static_assert(LastWeeklyReset(1797973200 + kWeekSec - 1) == 1797973200);
static_assert(SecondsToNextReset(1797973200) == kWeekSec);
static_assert(SecondsToNextReset(1797973199) == 1);
