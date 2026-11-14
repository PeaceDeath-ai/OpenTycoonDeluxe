/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file ai_thought_log.h Singleton thought log for the AI decision history. */

#ifndef AI_THOUGHT_LOG_H
#define AI_THOUGHT_LOG_H

#include <string>
#include <vector>
#include <cstddef>

struct AIThoughtRecord {
	uint32_t tick = 0;
	uint32_t company_id = 0;
	std::string stage;      ///< Stage marker: PLAN, BULLDOZE, STATION, THROAT, MAINLINE, DEPOT, FLEET, DISPATCH, ERROR
	std::string action;     ///< High level action: BUILD_PASSENGER, BUILD_FREIGHT, HOLD
	uint32_t origin_id = 0;
	uint32_t dest_id = 0;
	int64_t budget = 0;
	std::string details;    ///< Technical specifics (tiles, costs, errors)
	std::string reasoning;  ///< Strategic motivation
};

class AIThoughtLog {
public:
	static AIThoughtLog &GetInstance();

	void Record(const AIThoughtRecord &rec);
	void LogStep(uint32_t company_id, const std::string &stage, const std::string &details);
	const std::vector<AIThoughtRecord> &GetLog() const { return this->log; }
	void Clear() { this->log.clear(); }

private:
	AIThoughtLog() = default;
	std::vector<AIThoughtRecord> log;
	static constexpr size_t MAX_LOG = 500;
};

#endif /* AI_THOUGHT_LOG_H */