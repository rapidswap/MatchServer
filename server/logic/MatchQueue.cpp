#include "MatchQueue.h"

#include <algorithm>

bool MatchQueue::Add(const MatchEntry& entry)
{
	if (Find(entry.sessionId))
	{
		return false;
	}

	// 나보다 늦게 신청한 첫 사람 앞에 넣는다. 새 신청이면 맨 뒤, 복귀면 원래 순서로 간다.
	auto pos = std::upper_bound(entries_.begin(), entries_.end(), entry,
		[](const MatchEntry& a, const MatchEntry& b)
		{
			return a.queuedAt < b.queuedAt;
		});

	entries_.insert(pos, entry);

	return true;
}

bool MatchQueue::Remove(uint64_t sessionId)
{
	return std::erase_if(entries_, [sessionId](const MatchEntry& entry) { return entry.sessionId == sessionId; }) > 0;
}

const MatchEntry* MatchQueue::Find(uint64_t sessionId) const
{
	auto it = std::find_if(entries_.begin(), entries_.end(),
		[sessionId](const MatchEntry& entry) { return entry.sessionId == sessionId; });
	return it == entries_.end() ? nullptr : &*it;
}

std::optional<std::vector<MatchEntry>> MatchQueue::PopMatch(TimePoint now)
{
	std::vector<size_t> picked = PickCustom(); // 홀나가 있는 파티를 먼저 만든다.
	if (picked.empty())
	{
		picked = PickQuick(now);
	}
	if (picked.empty())
	{
		return std::nullopt;
	}

	std::vector<MatchEntry> match;
	for (size_t index : picked)
	{
		match.push_back(entries_[index]);
	}

	// 뒤에서부터 지운다. 앞에서부터 지우면 남은 위치가 한 칸씩 밀린다.
	for (auto it = picked.rbegin(); it != picked.rend(); ++it)
	{
		entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(*it));
	}
	return match;
}

std::vector<uint64_t> MatchQueue::TakeNewlyQuick(TimePoint now)
{
	std::vector<uint64_t> result;
	for (MatchEntry& entry : entries_)
	{
		if (!entry.quickNotified && IsQuick(entry, now))
		{
			entry.quickNotified = true;
			result.push_back(entry.sessionId);
		}
	}
	return result;
}

std::vector<size_t> MatchQueue::PickCustom() const
{
	std::vector<size_t> picked;
	size_t required = 0;	// 고른 홀나 수.
	size_t others = 0;		// 고른 다른 클래스 수.

	for (size_t i = 0; i < entries_.size() && picked.size() < kMatchSize; ++i)
	{
		if (entries_[i].classId == kRequiredClassId)
		{
			if (required == 1)
			{
				continue; // 정확히 1명. 남는 홀나는 다음 파티로.
			}
			++required;
		}
		else
		{
			if (others == kMatchSize - 1)
			{
				continue; // 홀나 자리 하나는 비워 둔다.
			}
			++others;
		}
		picked.push_back(i);
	}

	if (picked.size() < kMatchSize)
	{
		picked.clear();
	}
	return picked;
}

std::vector<size_t> MatchQueue::PickQuick(TimePoint now) const
{
	std::vector<size_t> picked;
	for (size_t i = 0; i < entries_.size() && picked.size() < kMatchSize; ++i)
	{
		if (!IsQuick(entries_[i], now))
		{
			break; // 오래 기다린 순서라 뒤에는 더 없다.
		}
		picked.push_back(i);
	}

	if (picked.size() < kMatchSize)
	{
		picked.clear();
	}
	return picked;
}
