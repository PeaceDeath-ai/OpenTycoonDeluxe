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
#include "../map_type.h"
#include "../timer/timer_game_tick.h"
#include "../debug.h"
#include "../core/math_func.hpp"
#include "../water_map.h"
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

void StrategicPlanner::RecordFailedRoute(uint32_t origin, uint32_t dest, const std::string &reason)
{
	FailedRouteRecord rec;
	rec.origin_id = origin;
	rec.dest_id = dest;
	rec.reason = reason;
	rec.failed_tick = TimerGameTick::counter;

	for (auto it = this->recent_failures.begin(); it != this->recent_failures.end(); ++it) {
		if (it->origin_id == origin && it->dest_id == dest) {
			this->recent_failures.erase(it);
			break;
		}
	}
	this->recent_failures.push_back(std::move(rec));
	if (this->recent_failures.size() > 8) {
		this->recent_failures.erase(this->recent_failures.begin());
	}
}

std::vector<StrategicCorridor> StrategicPlanner::FindBestPassengerCorridors([[maybe_unused]] CompanyID company, size_t max_results)
{
	std::vector<StrategicCorridor> candidates;
	candidates.reserve(32);

	/* Distance window is tied to the COMPANY BUDGET, not to the map size.
	 * Scaling it by map size gave 140..360 tiles on 1024x1024, while the bank
	 * still held ~300k: every plan came back as a 1600-tile corridor and every
	 * single one was rejected by the budget guard (254 PLAN_OK / 254
	 * BUDGET_REJECT, zero stations built). Keep starter hops affordable; the
	 * map gets covered by building many of them, not by one heroic crossing. */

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
			/* Realistic Starter Corridor: limit distance between 35 and 90 tiles
			 * (scaled to map size) to ensure manageable track budgets and
			 * continuous clear terrain */
			/* Towns on a 1024x1024 map average ~160 tiles apart, so the old
			 * 35..90 band produced an EMPTY passenger list. Towns are sparse by
			 * nature; allow a longer hop but keep it below the freight ceiling. */
			if (dist < 40 || dist > 200) continue;

			// Gravity demand formula: (popA * popB) / dist^1.35
			float dist_factor = std::pow(static_cast<float>(dist), 1.35f);
			float score = (static_cast<float>(popA) * static_cast<float>(popB)) / std::max(dist_factor, 1.0f);

			// Penalty if competitors already heavily serve both towns
			if (tA->have_ratings.Any() && tB->have_ratings.Any()) {
				score *= 0.65f;
			}

			// Scan corridor for wide water/lake barriers: avoid water obstacles in early expansion
			int water_steps = 0;
			constexpr int RAY_STEPS = 16;
			for (int s = 1; s < RAY_STEPS; ++s) {
				int rx = (int)TileX(tA->xy) + (int)((int)(TileX(tB->xy) - TileX(tA->xy)) * s / RAY_STEPS);
				int ry = (int)TileY(tA->xy) + (int)((int)(TileY(tB->xy) - TileY(tA->xy)) * s / RAY_STEPS);
				TileIndex pt = TileXY(rx, ry);
				if (IsValidTile(pt) && IsWaterTile(pt)) water_steps++;
			}
			if (water_steps >= 2) {
				score *= 0.05f; // Heavily penalize corridors traversing wide water/lakes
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

	/* Freight reach is also budget-bound, not map-bound: a 400-tile hop on
	 * 1024x1024 costs more than the whole starting loan once A* detours around
	 * rivers and hills. */

	std::vector<Industry *> producers;
	std::vector<Industry *> consumers;

	for (Industry *ind : Industry::Iterate()) {
		for (const auto &prod : ind->produced) {
			if (prod.cargo != INVALID_CARGO) {
				producers.push_back(ind);
				break;
			}
		}
		for (const auto &acc : ind->accepted) {
			if (acc.cargo != INVALID_CARGO) {
				consumers.push_back(ind);
				break;
			}
		}
	}

	for (Industry *src : producers) {
		for (const auto &prod : src->produced) {
			if (prod.cargo == INVALID_CARGO) continue;
			CargoType c_type = prod.cargo;
			uint32_t rate = (prod.rate > 0) ? prod.rate : 16;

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
				/* Balanced Freight Distance: 35 to 200 tiles (scaled to map size)
				 * on clear terrain */
				if (dist < 35 || dist > 200) continue;

				// Scan freight line for water obstacles
				int water_steps = 0;
				constexpr int RAY_STEPS = 16;
				for (int s = 1; s < RAY_STEPS; ++s) {
					int rx = (int)TileX(src->location.tile) + (int)((int)(TileX(dst->location.tile) - TileX(src->location.tile)) * s / RAY_STEPS);
					int ry = (int)TileY(src->location.tile) + (int)((int)(TileY(dst->location.tile) - TileY(src->location.tile)) * s / RAY_STEPS);
					TileIndex pt = TileXY(rx, ry);
					if (IsValidTile(pt) && IsWaterTile(pt)) water_steps++;
				}
				float water_mult = (water_steps >= 2) ? 0.05f : 1.0f;

				// Balanced Freight yield formula: reward production volume and profitable distance
				float yield_score = (static_cast<float>(rate) * 10.0f * std::sqrt(static_cast<float>(dist))) * water_mult;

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
