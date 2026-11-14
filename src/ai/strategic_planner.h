/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file strategic_planner.h High-level AI strategic corridor & freight chain planner. */

#ifndef STRATEGIC_PLANNER_H
#define STRATEGIC_PLANNER_H

#include "../company_type.h"
#include "../town_type.h"
#include "../industry_type.h"
#include "../cargo_type.h"
#include "../tile_type.h"
#include <vector>
#include <string>

/** Type of strategic transport goal. */
enum class StrategicGoalType : uint8_t {
	PassengerCorridor, ///< Connect two towns with high passenger flow
	FreightChain,      ///< Connect raw resource industry to processing factory
	MailExpress,       ///< Inter-city high speed postal service
};

/** High-level strategic transport corridor planned by AI. */
struct StrategicCorridor {
	StrategicGoalType type;
	TileIndex origin_tile;
	TileIndex destination_tile;
	TownID town_a = TownID::Invalid();
	TownID town_b = TownID::Invalid();
	IndustryID ind_source = IndustryID::Invalid();
	IndustryID ind_dest = IndustryID::Invalid();
	CargoType cargo = INVALID_CARGO;

	uint32_t distance = 0;
	float gravity_score = 0.0f;
	uint32_t estimated_volume = 0;
	int64_t planned_budget = 0;
	std::string description;
};

/** Comprehensive strategic plan for an AI competitor company. */
struct StrategicCompanyPlan {
	CompanyID company = CompanyID::Invalid();
	std::vector<StrategicCorridor> top_corridors;
	uint32_t last_evaluation_tick = 0;
	bool has_active_goal = false;
	StrategicCorridor current_goal{};
};

/** Record of a failed construction attempt to feed back into model context. */
struct FailedRouteRecord {
	uint32_t origin_id = 0;
	uint32_t dest_id = 0;
	std::string reason;
	uint32_t failed_tick = 0;
};

/** Main singleton/manager for Next-Gen AI Strategic Planning. */
class StrategicPlanner {
public:
	static StrategicPlanner &GetInstance();

	/** Record an engineering failure so the LLM Director immediately blacklists this pair. */
	void RecordFailedRoute(uint32_t origin, uint32_t dest, const std::string &reason);

	/** Check recent failure feedback to serialize into LLM prompt. */
	const std::vector<FailedRouteRecord> &GetRecentFailures() const { return this->recent_failures; }

	/**
	 * Run quarterly or periodic strategic evaluation for an AI competitor.
	 * @param company The AI company to formulate goals for.
	 */
	void EvaluateCompanyStrategy(CompanyID company);

	/**
	 * Find the most economically viable passenger corridors using gravity demand modeling.
	 * @param company Company searching for expansion.
	 * @param max_results Maximum number of corridors to return.
	 * @return List of ranked corridors.
	 */
	std::vector<StrategicCorridor> FindBestPassengerCorridors(CompanyID company, size_t max_results = 5);

	/**
	 * Find the highest-yield industrial cargo supply chains (e.g. Coal -> Power, Ore -> Steel).
	 * @param company Company searching for expansion.
	 * @param max_results Maximum number of chains to return.
	 * @return List of ranked cargo chains.
	 */
	std::vector<StrategicCorridor> FindBestFreightChains(CompanyID company, size_t max_results = 5);

	/**
	 * Get the current active plan for an AI company.
	 * @param company Target company.
	 * @return Pointer to active plan, or nullptr if none.
	 */
	const StrategicCompanyPlan *GetCompanyPlan(CompanyID company) const;

private:
	std::array<StrategicCompanyPlan, MAX_COMPANIES> plans{};
	std::vector<FailedRouteRecord> recent_failures;
};

#endif /* STRATEGIC_PLANNER_H */
