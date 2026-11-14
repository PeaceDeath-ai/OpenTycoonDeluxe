/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file experience_memory.cpp Replay Buffer & Negative Pattern implementation. */

#include "../stdafx.h"
#include "experience_memory.h"
#include "../timer/timer_game_tick.h"
#include "../debug.h"
#include <fstream>
#include <algorithm>

/* static */ ExperienceMemory &ExperienceMemory::GetInstance()
{
	static ExperienceMemory instance;
	return instance;
}

static uint64_t MakeCorridorKey(uint32_t a, uint32_t b)
{
	uint32_t lo = std::min(a, b);
	uint32_t hi = std::max(a, b);
	return (static_cast<uint64_t>(lo) << 32) | static_cast<uint64_t>(hi);
}

uint32_t ExperienceMemory::RecordDecision(CompanyID company, uint8_t action_type, uint32_t origin_id, uint32_t dest_id, int64_t budget)
{
	uint32_t tid = this->next_ticket_id++;
	ExperienceRecord rec;
	rec.id = tid;
	rec.company = company;
	rec.action_type = action_type;
	rec.origin_id = origin_id;
	rec.dest_id = dest_id;
	rec.invested_budget = budget;
	rec.start_tick = TimerGameTick::counter;
	rec.outcome = ExperienceOutcome::Pending;

	this->records.push_back(rec);

	// Append planned decision to online dataset
	std::ofstream out("ai_experience.jsonl", std::ios::app);
	if (out.is_open()) {
		out << "{\"event\":\"DECISION_LOGGED\",\"id\":" << tid
			<< ",\"company\":" << (int)company.base()
			<< ",\"type\":" << (int)action_type
			<< ",\"origin\":" << origin_id
			<< ",\"dest\":" << dest_id
			<< ",\"budget\":" << budget
			<< ",\"tick\":" << TimerGameTick::counter
			<< "}\n";
	}

	return tid;
}

void ExperienceMemory::FinalizeOutcome(uint32_t ticket_id, int64_t profit_delta, int16_t rating)
{
	for (auto &rec : this->records) {
		if (rec.id == ticket_id) {
			rec.recorded_profit = profit_delta;
			rec.average_rating = rating;

			uint64_t key = MakeCorridorKey(rec.origin_id, rec.dest_id);

			if (profit_delta < -50000 || rating < 25) {
				rec.outcome = ExperienceOutcome::CatastrophicFailure;
				// Add or amplify penalty in taboo memory: bot remembers not to do this again
				this->taboo_penalties[key] = std::min(this->taboo_penalties[key] + 0.45f, 0.95f);
				Debug(Facility::Script, Severity::Notice, "AI Taboo Memory: Corridor ({}-{}) penalized to {:.2f} (Loss: {})",
					rec.origin_id, rec.dest_id, this->taboo_penalties[key], profit_delta);
			} else if (profit_delta > 100000 && rating > 60) {
				rec.outcome = ExperienceOutcome::Profitable;
				// Positive reinforcement: reduce any lingering penalty
				auto it = this->taboo_penalties.find(key);
				if (it != this->taboo_penalties.end()) {
					it->second = std::max(it->second - 0.30f, 0.0f);
				}
			} else {
				rec.outcome = ExperienceOutcome::Marginal;
			}
			break;
		}
	}
}

float ExperienceMemory::GetNegativePenalty(uint32_t origin_id, uint32_t dest_id) const
{
	uint64_t key = MakeCorridorKey(origin_id, dest_id);
	auto it = this->taboo_penalties.find(key);
	if (it != this->taboo_penalties.end()) {
		return it->second;
	}
	return 0.0f;
}

size_t ExperienceMemory::GetFailureCount() const
{
	size_t failures = 0;
	for (const auto &rec : this->records) {
		if (rec.outcome == ExperienceOutcome::CatastrophicFailure) failures++;
	}
	return failures;
}

void ExperienceMemory::SaveDataset(const std::string &filepath) const
{
	std::ofstream out(filepath, std::ios::app);
	if (!out.is_open()) return;

	for (const auto &rec : this->records) {
		if (rec.outcome == ExperienceOutcome::Pending) continue;

		out << "{\"id\":" << rec.id
			<< ",\"company\":" << (int)rec.company.base()
			<< ",\"type\":" << (int)rec.action_type
			<< ",\"origin\":" << rec.origin_id
			<< ",\"dest\":" << rec.dest_id
			<< ",\"budget\":" << rec.invested_budget
			<< ",\"profit\":" << rec.recorded_profit
			<< ",\"rating\":" << rec.average_rating
			<< ",\"outcome\":\"" << (rec.outcome == ExperienceOutcome::Profitable ? "PROFIT" : (rec.outcome == ExperienceOutcome::CatastrophicFailure ? "FAILURE" : "MARGINAL"))
			<< "\"}\n";
	}
}

void ExperienceMemory::LoadDataset(const std::string &filepath)
{
	std::ifstream in(filepath);
	if (!in.is_open()) return;

	std::string line;
	while (std::getline(in, line)) {
		if (line.find("\"FAILURE\"") != std::string::npos) {
			// Extract origin and dest if possible
			size_t o_pos = line.find("\"origin\":");
			size_t d_pos = line.find("\"dest\":");
			if (o_pos != std::string::npos && d_pos != std::string::npos) {
				uint32_t orig = std::stoi(line.substr(o_pos + 9));
				uint32_t dst = std::stoi(line.substr(d_pos + 7));
				uint64_t key = MakeCorridorKey(orig, dst);
				this->taboo_penalties[key] = 0.85f;
			}
		}
	}
}
