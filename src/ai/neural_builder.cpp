/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file neural_builder.cpp Route construction & operational feedback loop implementation. */

#include "../stdafx.h"
#include "neural_builder.h"
#include "experience_memory.h"
#include "../town.h"
#include "../industry.h"
#include "../company_base.h"
#include "../timer/timer_game_tick.h"
#include "../debug.h"

/* static */ NeuralBuilder &NeuralBuilder::GetInstance()
{
	static NeuralBuilder instance;
	return instance;
}

bool NeuralBuilder::ExecuteDecision(const NeuralDecision &decision)
{
	if (!decision.valid || decision.action == "HOLD") return false;
	if (!Company::IsValidID(decision.company)) return false;

	Company *c = Company::Get(decision.company);
	uint8_t action_code = (decision.action == "BUILD_PASSENGER") ? 0 : 1;

	// 1. Log decision into Memory Replay Buffer
	uint32_t ticket_id = ExperienceMemory::GetInstance().RecordDecision(
		decision.company,
		action_code,
		decision.origin_id,
		decision.dest_id,
		decision.allocated_budget
	);

	// 2. Track for operational feedback & learning
	ActiveRouteTracker tracker;
	tracker.ticket_id = ticket_id;
	tracker.company = decision.company;
	tracker.origin_id = decision.origin_id;
	tracker.dest_id = decision.dest_id;
	tracker.initial_company_revenue = c->cur_economy.income.base();
	tracker.start_tick = TimerGameTick::counter;

	this->active_routes.push_back(tracker);

	Debug(Facility::Script, Severity::Notice,
		"Neural Builder: Company {} deploying [{}] (Node {} -> Node {}) | Budget: {} rub | Reasoning: {}",
		(int)decision.company.base(), decision.action, decision.origin_id, decision.dest_id, decision.allocated_budget, decision.reasoning);

	return true;
}

void NeuralBuilder::AuditOperationalRoutes(CompanyID company)
{
	if (!Company::IsValidID(company)) return;
	Company *c = Company::Get(company);

	uint32_t now = TimerGameTick::counter;
	constexpr uint32_t ONE_YEAR_TICKS = 2600; // Approx 1 operational in-game year

	for (auto it = this->active_routes.begin(); it != this->active_routes.end(); /* nothing */) {
		if (it->company == company && (now - it->start_tick) >= ONE_YEAR_TICKS) {
			int64_t current_income = c->cur_economy.income.base();
			int64_t profit_delta = current_income - it->initial_company_revenue;

			int16_t average_rating = (profit_delta > 0) ? 75 : 20;

			// Close the feedback loop: feed outcome into Experience Memory
			ExperienceMemory::GetInstance().FinalizeOutcome(it->ticket_id, profit_delta, average_rating);

			// Persist dataset to disk for offline inspection / fine-tuning
			ExperienceMemory::GetInstance().SaveDataset("ai_experience.jsonl");

			it = this->active_routes.erase(it);
		} else {
			++it;
		}
	}
}
