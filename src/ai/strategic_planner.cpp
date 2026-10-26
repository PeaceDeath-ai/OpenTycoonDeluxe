/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file strategic_planner.cpp Implementation of Next-Gen AI Strategic Planner. */

#include "../stdafx.h"
#include "strategic_planner.h"
#include "../town.h"
#include "../industry.h"
#include "../company_base.h"
#include "../map_func.h"
#include "../timer/timer_game_tick.h"
#include "../debug.h"
#include "../core/math_func.hpp"
#include <algorithm>
#include <cmath>

/* static */ StrategicPlanner &StrategicPlanner::GetInstance()
{
	static StrategicPlanner instance;
	return instance;
}

const StrategicCompanyPlan *StrategicPlanner::GetCompanyPlan(CompanyID company) const
{
	if (!Company::IsValidID(company)) return nullptr;
	return &this->plans[company.base()];
}

std::vector<StrategicCorridor> StrategicPlanner::FindBestPassengerCorridors([[maybe_unused]] CompanyID company, size_t max_results)
{
	std::vector<StrategicCorridor> candidates;
	candidates.reserve(32);

	std::vector<Town *> towns;
	for (Town *t : Town::Iterate()) {
		if (t->cache.population >= 100) towns.push_back(t);
	}

	size_t n = towns.size();
	for (size_t i = 0; i < n; ++i) {
		Town *tA = towns[i];
		uint32_t popA = tA->cache.population;

		for (size_t j = i + 1; j < n; ++j) {
			Town *tB = towns[j];
			uint32_t popB = tB->cache.population;

			uint32_t dist = DistanceManhattan(tA->xy, tB->xy);
			if (dist < 30 || dist > 350) continue;

			// Gravity demand formula: (popA * popB) / dist^1.35
			float dist_factor = std::pow(static_cast<float>(dist), 1.35f);
			float score = (static_cast<float>(popA) * static_cast<float>(popB)) / std::max(dist_factor, 1.0f);

			// Penalty if competitors already heavily serve both towns
			if (tA->have_ratings.Any() && tB->have_ratings.Any()) {
				score *= 0.65f;
			}

			StrategicCorridor corridor;
			corridor.type = StrategicGoalType::PassengerCorridor;
			corridor.origin_tile = tA->xy;
			corridor.destination_tile = tB->xy;
			corridor.town_a = tA->index;
			corridor.town_b = tB->index;
			corridor.distance = dist;
			corridor.gravity_score = score;
			corridor.estimated_volume = (popA + popB) / 8;
			corridor.description = "Inter-City Passenger Trunk: " + std::to_string(popA) + " <-> " + std::to_string(popB);

			candidates.push_back(std::move(corridor));
		}
	}

	std::sort(candidates.begin(), candidates.end(), [](const StrategicCorridor &a, const StrategicCorridor &b) {
		return a.gravity_score > b.gravity_score;
	});

	if (candidates.size() > max_results) {
		candidates.resize(max_results);
	}
	return candidates;
}

std::vector<StrategicCorridor> StrategicPlanner::FindBestFreightChains([[maybe_unused]] CompanyID company, size_t max_results)
{
	std::vector<StrategicCorridor> candidates;
	candidates.reserve(32);

	std::vector<Industry *> producers;
	std::vector<Industry *> consumers;

	for (Industry *ind : Industry::Iterate()) {
		if (!ind->produced.empty() && ind->produced[0].cargo != INVALID_CARGO && ind->produced[0].rate > 0) {
			producers.push_back(ind);
		}
		if (!ind->accepted.empty() && ind->accepted[0].cargo != INVALID_CARGO) {
			consumers.push_back(ind);
		}
	}

	for (Industry *src : producers) {
		CargoType c_type = src->produced[0].cargo;
		uint32_t rate = src->produced[0].rate;

		for (Industry *dst : consumers) {
			if (src == dst) continue;
			bool accepts = false;
			for (const auto &acc : dst->accepted) {
				if (acc.cargo == c_type) {
					accepts = true;
					break;
				}
			}
			if (!accepts) continue;

			uint32_t dist = DistanceManhattan(src->location.tile, dst->location.tile);
			if (dist < 25 || dist > 280) continue;

			// Freight yield formula: (production * 800) / dist
			float yield_score = (static_cast<float>(rate) * 800.0f) / static_cast<float>(dist);

			StrategicCorridor chain;
			chain.type = StrategicGoalType::FreightChain;
			chain.origin_tile = src->location.tile;
			chain.destination_tile = dst->location.tile;
			chain.ind_source = src->index;
			chain.ind_dest = dst->index;
			chain.cargo = c_type;
			chain.distance = dist;
			chain.gravity_score = yield_score;
			chain.estimated_volume = rate * 8;
			chain.description = "Industrial Supply Line (Cargo " + std::to_string(c_type) + ")";

			candidates.push_back(std::move(chain));
		}
	}

	std::sort(candidates.begin(), candidates.end(), [](const StrategicCorridor &a, const StrategicCorridor &b) {
		return a.gravity_score > b.gravity_score;
	});

	if (candidates.size() > max_results) {
		candidates.resize(max_results);
	}
	return candidates;
}

void StrategicPlanner::EvaluateCompanyStrategy(CompanyID company)
{
	if (!Company::IsValidID(company)) return;
	Company *c = Company::Get(company);
	StrategicCompanyPlan &plan = this->plans[company.base()];
	plan.company = company;
	plan.last_evaluation_tick = TimerGameTick::counter;

	auto pass_corridors = this->FindBestPassengerCorridors(company, 3);
	auto freight_chains = this->FindBestFreightChains(company, 3);

	plan.top_corridors.clear();
	plan.top_corridors.insert(plan.top_corridors.end(), pass_corridors.begin(), pass_corridors.end());
	plan.top_corridors.insert(plan.top_corridors.end(), freight_chains.begin(), freight_chains.end());

	// Select primary goal if company has funds
	if (!plan.top_corridors.empty() && c->money > 100000) {
		plan.current_goal = plan.top_corridors.front();
		plan.has_active_goal = true;
		plan.current_goal.planned_budget = std::min<int64_t>(c->money / 2, 2000000);
		Debug(Facility::Script, Severity::Notice, "AI Company {} formulated Strategic Goal: {} (Distance {}, Score {:.1f})",
			company.base(), plan.current_goal.description, plan.current_goal.distance, plan.current_goal.gravity_score);
	}
}
