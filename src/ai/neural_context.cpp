/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file neural_context.cpp World state serialization for Neural AI competitors. */

#include "../stdafx.h"
#include "neural_context.h"
#include "../town.h"
#include "../industry.h"
#include "../company_base.h"
#include "../map_func.h"
#include "../timer/timer_game_calendar.h"
#include <algorithm>
#include <sstream>

CompanyPersonality GetCompanyPersonality(CompanyID company)
{
	uint8_t id = company.base();
	switch (id % 4) {
		case 1: return CompanyPersonality::PassengerExpress;
		case 2: return CompanyPersonality::HeavyFreight;
		case 3: return CompanyPersonality::RegionalMixed;
		default: return CompanyPersonality::AggressiveRaider;
	}
}

static const char *PersonalityToString(CompanyPersonality p)
{
	switch (p) {
		case CompanyPersonality::PassengerExpress: return "PassengerExpress";
		case CompanyPersonality::HeavyFreight: return "HeavyFreight";
		case CompanyPersonality::RegionalMixed: return "RegionalMixed";
		case CompanyPersonality::AggressiveRaider: return "AggressiveRaider";
	}
	return "Balanced";
}

std::string SerializeWorldContextToJSON(CompanyID company, CompanyPersonality personality)
{
	if (!Company::IsValidID(company)) return "{}";
	Company *c = Company::Get(company);

	std::ostringstream ss;
	ss << "{\n";
	ss << "  \"company_id\": " << (int)company.base() << ",\n";
	ss << "  \"personality\": \"" << PersonalityToString(personality) << "\",\n";
	ss << "  \"cash_balance\": " << c->money.base() << ",\n";
	ss << "  \"current_loan\": " << c->current_loan.base() << ",\n";
	ss << "  \"max_loan\": " << _economy.max_loan.base() << ",\n";
	ss << "  \"game_year\": " << (int)TimerGameCalendar::year.base() << ",\n";
	ss << "  \"game_month\": " << (int)TimerGameCalendar::month << ",\n";

	// 1. Rivals (Human player and other bot companies)
	ss << "  \"rivals\": [\n";
	bool first_rival = true;
	for (const Company *rival : Company::Iterate()) {
		if (rival->index == company) continue;
		if (!first_rival) ss << ",\n";
		first_rival = false;
		ss << "    {\"id\": " << (int)rival->index.base()
		   << ", \"is_human\": " << (rival->is_ai ? "false" : "true")
		   << ", \"balance\": " << rival->money.base()
		   << ", \"quarter_profit\": " << rival->cur_economy.income.base() << "}";
	}
	ss << "\n  ],\n";

	// 2. High-priority Towns
	std::vector<Town *> sorted_towns;
	for (Town *t : Town::Iterate()) {
		if (t->cache.population >= 100) sorted_towns.push_back(t);
	}
	std::sort(sorted_towns.begin(), sorted_towns.end(), [](const Town *a, const Town *b) {
		return a->cache.population > b->cache.population;
	});

	size_t town_limit = std::min<size_t>(sorted_towns.size(), 8);
	ss << "  \"top_towns\": [\n";
	for (size_t i = 0; i < town_limit; ++i) {
		Town *t = sorted_towns[i];
		if (i > 0) ss << ",\n";
		ss << "    {\"id\": " << (int)t->index.base()
		   << ", \"name\": \"" << t->GetCachedName() << "\""
		   << ", \"population\": " << t->cache.population
		   << ", \"x\": " << (int)TileX(t->xy)
		   << ", \"y\": " << (int)TileY(t->xy)
		   << ", \"rival_presence\": " << (t->have_ratings.Any() ? "true" : "false") << "}";
	}
	ss << "\n  ],\n";

	// 3. Heavy industrial producers
	std::vector<Industry *> producers;
	for (Industry *ind : Industry::Iterate()) {
		if (!ind->produced.empty() && ind->produced[0].cargo != INVALID_CARGO && ind->produced[0].rate > 0) {
			producers.push_back(ind);
		}
	}
	std::sort(producers.begin(), producers.end(), [](const Industry *a, const Industry *b) {
		return a->produced[0].rate > b->produced[0].rate;
	});

	size_t ind_limit = std::min<size_t>(producers.size(), 8);
	ss << "  \"top_industries\": [\n";
	for (size_t i = 0; i < ind_limit; ++i) {
		Industry *ind = producers[i];
		if (i > 0) ss << ",\n";
		ss << "    {\"id\": " << (int)ind->index.base()
		   << ", \"cargo\": " << (int)ind->produced[0].cargo
		   << ", \"rate\": " << (int)ind->produced[0].rate
		   << ", \"x\": " << (int)TileX(ind->location.tile)
		   << ", \"y\": " << (int)TileY(ind->location.tile) << "}";
	}
	ss << "\n  ]\n";
	ss << "}\n";

	return ss.str();
}
