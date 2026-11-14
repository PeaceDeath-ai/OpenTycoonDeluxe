/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file neural_context.h Context extraction and JSON serialization for multi-agent Neural AI competitors. */

#ifndef NEURAL_CONTEXT_H
#define NEURAL_CONTEXT_H

#include "../company_type.h"
#include "../town_type.h"
#include "../industry_type.h"
#include "../cargo_type.h"
#include <string>
#include <vector>

/** Personality style defining an AI company's primary market focus. */
enum class CompanyPersonality : uint8_t {
	PassengerExpress, ///< Focus on rapid inter-city passenger trunks
	HeavyFreight,     ///< Focus on high-volume heavy industry (Coal, Iron Ore, Oil)
	RegionalMixed,    ///< Balanced rural-to-urban agricultural & goods transport
	AggressiveRaider, ///< Opportunistic competitor targeting rival players' highest-margin cities
};

/** Behaviour preset selectable from the AI Challenge window. */
enum class AIPersonalityPreset : uint8_t {
	Mixed,      ///< Rotating mix of all four archetypes
	Passenger,  ///< Every competitor leans to passenger express
	Freight,    ///< Every competitor leans to heavy freight
	Balanced,   ///< Every competitor is regionally balanced
	Aggressive, ///< Every competitor is an aggressive raider
};

/** Compact city descriptor for neural model prompt. */
struct NeuralTownSummary {
	TownID id = TownID::Invalid();
	std::string name;
	uint32_t population = 0;
	uint32_t x = 0;
	uint32_t y = 0;
	bool has_competitor_presence = false;
};

/** Compact industrial supply line candidate for neural model prompt. */
struct NeuralIndustrySummary {
	IndustryID src_id = IndustryID::Invalid();
	IndustryID dst_id = IndustryID::Invalid();
	std::string src_name;
	std::string dst_name;
	CargoType cargo = INVALID_CARGO;
	uint32_t production_rate = 0;
	uint32_t distance = 0;
};

/** Summary of rival transport companies operating on the map. */
struct NeuralRivalSummary {
	CompanyID id = CompanyID::Invalid();
	std::string name;
	int64_t balance = 0;
	uint32_t num_trains = 0;
	bool is_human = false;
};

/**
 * Builds a structured, compact JSON representation of the current economic map
 * tailored for LLM reasoning and decision making.
 * @param company The AI company requesting strategic evaluation.
 * @param personality Company's assigned personality archetype.
 * @return JSON formatted prompt payload.
 */
std::string SerializeWorldContextToJSON(CompanyID company, [[maybe_unused]] CompanyPersonality personality);

/**
 * Maps a CompanyID to a distinct personality style so competing bots exhibit diverse behaviors.
 * @param company Target company slot.
 * @return Assigned personality archetype.
 */
CompanyPersonality GetCompanyPersonality(CompanyID company);

/** Set the behaviour preset applied to all competitors. */
void SetAIPersonalityPreset(AIPersonalityPreset preset);

/** @return The currently active behaviour preset. */
AIPersonalityPreset GetAIPersonalityPreset();

#endif /* NEURAL_CONTEXT_H */
