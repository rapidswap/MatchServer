#pragma once

#include "RoomManager.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

constexpr size_t kMatchSize = kMaxRoomMembers;
constexpr uint8_t kRequiredClassId = 1; // 홀리나이트.

// 대기 중인 한 명.
struct MatchEntry
{
	uint64_t sessionId = 0;
	uint8_t classId = 0;
	std::chrono::steady_clock::time_point queuedAt; // 처음 신청한 시간. 매칭이 무산돼 돌아와도 바꾸지 않는다.
	bool quickNotified = false;						// 빠른 매칭으로 바뀌었다고 알렸는가.
};

// 자동 매칭 대기열. 네트워크와 방을 모르고, 시각도 밖에서 받는다 (2분을 기다리지 않고 테스트하기 위함).
class MatchQueue
{
public:
	using TimePoint = std::chrono::steady_clock::time_point;

	explicit MatchQueue(std::chrono::seconds quickAfter) : quickAfter_(quickAfter) {}

	// 오래 기다린 순서에 맞게 넣는다. 새 신청과 무산 후 복귀에 같이 쓴다. 이미 있으면 false.
	bool Add(const MatchEntry& entry);
	bool Remove(uint64_t sessionId); // 없으면 false.
	const MatchEntry* Find(uint64_t sessionId) const; // 없으면 nullptr. Add/Remove/PopMatch 후에는 무효.

	bool IsQuick(const MatchEntry& entry, TimePoint now) const { return now - entry.queuedAt >= quickAfter_; }

	// 4명을 고를 수 있으면 대기열에서 빼서 돌려준다. 오래 기다린 순서라 [0]이 방장이 된다.
	std::optional<std::vector<MatchEntry>> PopMatch(TimePoint now);

	// 방금 빠른 매칭으로 바뀐 사람들. 한 사람당 한 번만 나온다.
	std::vector<uint64_t> TakeNewlyQuick(TimePoint now);

	size_t Size() const { return entries_.size(); }

private:
	// 고른 사람의 entries_ 위치. 못 고르면 빈 배열.
	std::vector<size_t> PickCustom() const;
	std::vector<size_t> PickQuick(TimePoint now) const;

private:
	std::vector<MatchEntry> entries_; // 항상 queuedAt 순서.
	std::chrono::seconds quickAfter_;
};
