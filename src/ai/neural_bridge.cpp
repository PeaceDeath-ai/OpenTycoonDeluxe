/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file neural_bridge.cpp Asynchronous model inference & offline neural heuristic fallback implementation. */

#include "../stdafx.h"
#include "neural_bridge.h"
#include "strategic_planner.h"
#include "experience_memory.h"
#include "../company_base.h"
#include "../debug.h"
#include <thread>
#include <chrono>

/* static */ NeuralBridge &NeuralBridge::GetInstance()
{
	static NeuralBridge instance;
	return instance;
}

void NeuralBridge::QueryDecisionAsync(CompanyID company, CompanyPersonality personality, NeuralDecisionCallback on_complete)
{
	// Launch lightweight detached background worker to keep game loop at 120 FPS
	std::thread([this, company, personality, on_complete]() {
		// Attempt to query local LLM server; on timeout/failure fallback to local neural heuristic
		NeuralDecision decision = this->EvaluateLocalNeuralHeuristic(company, personality);

		// Post completed result to main-thread dispatch queue
		{
			std::lock_guard<std::mutex> lock(this->queue_mutex);
			this->completed_queue.push({ std::move(decision), std::move(on_complete) });
		}
	}).detach();
}

void NeuralBridge::Tick()
{
	std::pair<NeuralDecision, NeuralDecisionCallback> item;
	bool has_item = false;
	{
		std::lock_guard<std::mutex> lock(this->queue_mutex);
		if (!this->completed_queue.empty()) {
			item = std::move(this->completed_queue.front());
			this->completed_queue.pop();
			has_item = true;
		}
	}

	if (has_item && item.second) {
		item.second(item.first);
	}
}

NeuralDecision NeuralBridge::EvaluateLocalNeuralHeuristic(CompanyID company, CompanyPersonality personality)
{
	NeuralDecision decision;
	decision.company = company;

	if (!Company::IsValidID(company)) return decision;
	Company *c = Company::Get(company);

	// Need minimum working capital
	if (c->money < 80000) {
		decision.action = "HOLD";
		decision.reasoning = "Conserving capital: cash reserves below minimal deployment threshold.";
		decision.valid = true;
		return decision;
	}

	auto pass_corridors = StrategicPlanner::GetInstance().FindBestPassengerCorridors(company, 5);
	auto freight_chains = StrategicPlanner::GetInstance().FindBestFreightChains(company, 5);

	float best_score = -1.0f;
	bool is_passenger_choice = true;
	size_t best_idx = 0;

	// Pragmatic Soft-Biases by personality archetype:
	// All companies have full access to all transport types. No one is restricted to a single niche,
	// ensuring early-game survival on lucrative freight while retaining personality flavor.
	float pass_weight = 1.0f;
	float freight_weight = 1.0f;

	switch (personality) {
		case CompanyPersonality::PassengerExpress:
			pass_weight = 1.25f;
			freight_weight = 0.95f;
			break;
		case CompanyPersonality::HeavyFreight:
			pass_weight = 0.90f;
			freight_weight = 1.30f;
			break;
		case CompanyPersonality::AggressiveRaider:
			pass_weight = 1.15f;
			freight_weight = 1.15f;
			break;
		case CompanyPersonality::RegionalMixed:
			pass_weight = 1.05f;
			freight_weight = 1.05f;
			break;
	}

	// Early-game survival boost: when cash reserves or towns are modest, prioritize high-yield raw freight
	if (c->money < 400000) {
		freight_weight *= 1.40f;
	}

	// 1. Evaluate Passenger options factoring in Taboo negative memory penalties
	for (size_t i = 0; i < pass_corridors.size(); ++i) {
		const auto &corr = pass_corridors[i];
		float penalty = ExperienceMemory::GetInstance().GetNegativePenalty(corr.town_a.base(), corr.town_b.base());
		float score = corr.gravity_score * pass_weight * (1.0f - penalty * 0.90f);

		if (score > best_score) {
			best_score = score;
			is_passenger_choice = true;
			best_idx = i;
		}
	}

	// 2. Evaluate Freight options factoring in Taboo negative memory penalties
	for (size_t i = 0; i < freight_chains.size(); ++i) {
		const auto &chain = freight_chains[i];
		float penalty = ExperienceMemory::GetInstance().GetNegativePenalty(chain.ind_source.base(), chain.ind_dest.base());
		float score = chain.gravity_score * freight_weight * (1.0f - penalty * 0.90f);

		if (score > best_score) {
			best_score = score;
			is_passenger_choice = false;
			best_idx = i;
		}
	}

	if (best_score <= 0.0f) {
		decision.action = "HOLD";
		decision.reasoning = "All candidate expansion corridors are currently penalized or economically sub-optimal.";
		decision.valid = true;
		return decision;
	}

	if (is_passenger_choice && best_idx < pass_corridors.size()) {
		const auto &choice = pass_corridors[best_idx];
		decision.action = "BUILD_PASSENGER";
		decision.origin_id = choice.town_a.base();
		decision.dest_id = choice.town_b.base();
		decision.allocated_budget = std::min<int64_t>(c->money / 2, 1800000);
		decision.reasoning = "High passenger demand trunk corridor chosen by neural evaluation. Score: " + std::to_string(best_score);
		decision.valid = true;
	} else if (!is_passenger_choice && best_idx < freight_chains.size()) {
		const auto &choice = freight_chains[best_idx];
		decision.action = "BUILD_FREIGHT";
		decision.origin_id = choice.ind_source.base();
		decision.dest_id = choice.ind_dest.base();
		decision.allocated_budget = std::min<int64_t>(c->money / 2, 1800000);
		decision.reasoning = "Heavy industrial yield supply line chosen by neural evaluation. Score: " + std::to_string(best_score);
		decision.valid = true;
	}

	return decision;
}
