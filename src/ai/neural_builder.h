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

/** Native construction coordinator executing high-level neural decisions. */
class NeuralBuilder {
public:
	static NeuralBuilder &GetInstance();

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
		uint32_t origin_id = 0;
		uint32_t dest_id = 0;
		int64_t initial_company_revenue = 0;
		uint32_t start_tick = 0;
	};

	std::vector<ActiveRouteTracker> active_routes;
};

#endif /* NEURAL_BUILDER_H */
