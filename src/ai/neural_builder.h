/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file neural_builder.h Native C++ route construction and deployment engine for Neural AI. */

#ifndef NEURAL_BUILDER_H
#define NEURAL_BUILDER_H

#include "neural_bridge.h"
#include "../vehicle_type.h"
#include "../station_type.h"
#include "../rail_type.h"
#include <map>

/** Native construction coordinator executing high-level neural decisions. */
class NeuralBuilder {
public:
	static NeuralBuilder &GetInstance();

	/** @return Text of the most recent strategic order issued by the brain. */
	const std::string &GetLastDecisionText() const { return this->last_decision_text; }

	/** @return Number of routes dispatched to construction since start. */
	uint32_t GetBuiltRouteCount() const { return this->built_route_count; }

	/**
	 * @return The pair that is currently under construction, or
	 *         (UINT32_MAX, UINT32_MAX) when the builder is idle. The brain
	 *         must not pick a pair that is already being built.
	 */
	std::pair<uint32_t, uint32_t> GetPendingPair() const
	{
		if (!this->pending.active) return { UINT32_MAX, UINT32_MAX };
		return { this->pending.origin_id, this->pending.dest_id };
	}

	/** @return Number of finished passenger lines (for brain balance). */
	uint32_t GetBuiltPassengerRouteCount() const { return this->built_passenger_count; }

	/** @return Number of finished freight lines (for brain balance). */
	uint32_t GetBuiltFreightRouteCount() const { return this->built_freight_count; }

	/**
	 * @return True when this industry pair already has a materialized loop,
	 *         so the model is not offered it again.
	 */
	bool IsPairBuilt(uint32_t a, uint32_t b) const;

	/**
	 * @return True when the company already has a station close to the tile.
	 *         Such a pair can hang on the existing network (hub) instead of
	 *         starting a corridor through the wild - far more likely to be
	 *         buildable and it grows the network instead of duplicating it.
	 */
	bool HasHubStation(CompanyID company, TileIndex tile, uint radius = 40) const;

	/**
	 * Attempt to materialize and build a strategic route chosen by the neural model.
	 * @param decision Validated neural decision payload.
	 * @return True if construction commenced successfully, false otherwise.
	 */
	bool ExecuteDecision(const NeuralDecision &decision);

	/**
	 * Periodic audit of operational routes: calculates annual profit delta and
	 * feeds results back into ExperienceMemory (rewarding winners, punishing blunders).
	 * @param company Target AI company.
	 */
	void AuditOperationalRoutes(CompanyID company);

private:
	struct ActiveRouteTracker {
		uint32_t ticket_id = 0;
		CompanyID company = CompanyID::Invalid();
		VehicleID train_id = VehicleID::Invalid();
		StationID station_a = StationID::Invalid();
		StationID station_b = StationID::Invalid();
		uint32_t origin_id = 0;
		uint32_t dest_id = 0;
		int64_t initial_company_revenue = 0;
		uint32_t start_tick = 0;
		bool verified_first_arrival = false; ///< True ONLY when train physically arrives at Station B for the first time!
	};

	std::vector<ActiveRouteTracker> active_routes;

	/** Construction pipeline stages. One stage per tick, so the engine can settle. */
	enum class BuildStage : uint8_t {
		None = 0,
		Plan,
		BuildOutbound,
		BuildInbound,
		Depot,
		Signals,
		Fleet,
		Done,
	};

	/** In-progress route shared between stages. */
	struct PendingRoute {
		bool active = false;
		CompanyID company = CompanyID::Invalid();
		uint32_t origin_id = 0;
		uint32_t dest_id = 0;
		uint tracks = 2;
		uint platform_length = 3;
		RailType rail_type = RAILTYPE_RAIL;
		/** True for a town-to-town passenger route: wagons must carry passengers. */
		bool is_passenger = false;
		TileIndex site_a = INVALID_TILE;
		TileIndex site_b = INVALID_TILE;
		bool site_a_existing = false;
		bool site_b_existing = false;
		TileIndex throat_a = INVALID_TILE;
		TileIndex throat_b = INVALID_TILE;
		StationID station_a = StationID::Invalid();
		StationID station_b = StationID::Invalid();
		TileIndex depot = INVALID_TILE;
		/** The train bought for this route. A rollback has to sell it again:
		 * a train parked in a depot whose line was erased is what made a
		 * "line" appear and vanish without a trace. */
		VehicleID train_id = VehicleID::Invalid();
		std::string reasoning;

		/* Portal endpoints of the planned loop. Throat tiles already carry track,
		 * so corridor building starts exactly at the first portal tile. */
		TileIndex exit_a = INVALID_TILE;
		TileIndex entry_b = INVALID_TILE;
		TileIndex exit_b = INVALID_TILE;
		TileIndex entry_a = INVALID_TILE;

		/* Planned path (filled at Plan stage). */
		std::vector<TileIndex> outbound_path;
		std::vector<TileIndex> inbound_path;
		int path_index = 0;
		std::vector<TileIndex> *current_path = nullptr;
		/** Raw model-provided corridor plan (waypoints); empty = use A* fallback. */
		std::string model_plan;
		/** Platform rail axis of station A: true = X, false = Y. */
		bool platform_axis_x = true;
		/** Set when any corridor tile could not be built; stops depot/fleet on a broken loop. */
		bool build_failed = false;
		std::string build_fail_reason;
		/** Depot sits on the outbound (A->B) leg, so the train leaves it heading to B:
		 *  orders must start with B (unload), then A (load) — otherwise YAPF sees the
		 *  first target behind the locomotive and reverses right after leaving the depot. */
		bool depot_on_outbound = false;

		BuildStage stage = BuildStage::None;
		uint32_t next_step_tick = 0;
		uint32_t ticks_per_step = 60;  // 1 tile per second at 60fps
	};

	PendingRoute pending;
	bool AdvanceBuild();
	bool PlanStage();
	bool BuildOneTileStage();
	bool BuildDepotStage();
	bool BuildSignalsStage();
	bool BuildFleetStage();
	void FinishStage();
	/** Best-effort removal of track laid by the current pending attempt (ghost-segment prevention). */
	void RollbackPendingBuild();

	/** Pairs already materialized into a closed loop; prevents station spam. */
	std::set<std::pair<uint32_t, uint32_t>> built_pairs;
	/** Transient budget rejects: pair -> tick. Prevents re-planning unaffordable routes every cycle. */
	std::map<std::pair<uint32_t, uint32_t>, uint32_t> budget_reject_cooldown;

	std::string last_decision_text = "No strategic orders issued yet.";
	uint32_t built_route_count = 0;
	/** Finished lines per kind: the brain balances them so a company that
	 *  only runs freight still serves its towns. */
	uint32_t built_passenger_count = 0;
	uint32_t built_freight_count = 0;

	bool HasUnfinishedRoute(CompanyID company) const;

public:
	/** @return True while a route is being built (the brain must stay quiet). */
	bool IsBuilderBusy() const { return this->pending.active; }
};

#endif /* NEURAL_BUILDER_H */
