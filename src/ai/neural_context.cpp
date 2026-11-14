#include "../stdafx.h"
#include "neural_context.h"
#include "neural_builder.h"
#include "strategic_planner.h"
#include "../town.h"
#include "../industry.h"
#include "../company_base.h"
#include "../map_func.h"
#include "../timer/timer_game_calendar.h"
#include "../settings_type.h"
#include <algorithm>
#include <limits>
#include <sstream>
#include <set>
#include <fstream>

CompanyPersonality GetCompanyPersonality(CompanyID company)
{
	uint8_t id = company.base();

	switch (GetAIPersonalityPreset()) {
		case AIPersonalityPreset::Passenger: return CompanyPersonality::PassengerExpress;
		case AIPersonalityPreset::Freight: return CompanyPersonality::HeavyFreight;
		case AIPersonalityPreset::Balanced: return CompanyPersonality::RegionalMixed;
		case AIPersonalityPreset::Aggressive: return CompanyPersonality::AggressiveRaider;
		case AIPersonalityPreset::Mixed:
		default:
			switch (id % 4) {
				case 0: return CompanyPersonality::PassengerExpress;
				case 1: return CompanyPersonality::HeavyFreight;
				case 2: return CompanyPersonality::RegionalMixed;
				default: return CompanyPersonality::AggressiveRaider;
			}
	}
}

static AIPersonalityPreset _current_preset = AIPersonalityPreset::Mixed;

void SetAIPersonalityPreset(AIPersonalityPreset preset)
{
	_current_preset = preset;
}

AIPersonalityPreset GetAIPersonalityPreset()
{
	return _current_preset;
}

std::string SerializeWorldContextToJSON(CompanyID company, CompanyPersonality personality)
{
	/* The personality is part of the signature for future use; the context
	 * itself is personality agnostic. */
	static_cast<void>(personality);
	std::ostringstream ss;
	ss << "{\n";

	// 1. Rivals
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
	/* 1.5 Self: the deciding company's finances. The brain must not pick pairs it can't fund.
	 * With infinite money enabled the budget is irrelevant: report a huge fund so the
	 * brain never answers HOLD "saving for affordable pair". */
	int64_t self_available = 0;
	{
		Company *self = Company::GetIfValid(company);
		if (self != nullptr) {
			const int64_t money = self->money.base();
			const int64_t loan = self->current_loan.base();
			const int64_t max_loan_eff = self->GetMaxLoan().base();
			const int64_t loan_headroom = std::max<int64_t>(0, max_loan_eff - loan);
			self_available = money + loan_headroom;
			if (_settings_game.difficulty.infinite_money) {
				self_available = std::numeric_limits<int64_t>::max() / 4;
			}
			ss << "  \"self\": {\"money\": " << money
			   << ", \"loan\": " << loan
			   << ", \"max_loan\": " << max_loan_eff
			   << ", \"available\": " << self_available
			   << ", \"infinite_money\": " << (_settings_game.difficulty.infinite_money ? "true" : "false")
			   << ", \"built_freight_lines\": " << NeuralBuilder::GetInstance().GetBuiltFreightRouteCount()
			   << ", \"built_passenger_lines\": " << NeuralBuilder::GetInstance().GetBuiltPassengerRouteCount()
			   << "},\n";
		}
	}

	// 2. ONLY industries that form valid freight pairs
	// C++ pre-filters ALL pairs so the model CANNOT make arithmetic mistakes.
	// The band is budget-bound, NOT map-bound. Scaling it by map size on
	// 1024x1024 left only 140..340 tile pairs in the list, so every model
	// choice was a 400-800 tile corridor the company could not afford.
	const uint min_cheb = 35;
	const uint max_cheb = 85;
	struct FreightPair { const Industry *src; const Industry *dst; uint dist; CargoType cargo; uint8_t rate; };
	std::vector<FreightPair> all_pairs;
	uint ctx_ind_total = 0, ctx_ind_prod = 0, ctx_match_cargo = 0, ctx_match_band = 0, ctx_match_built = 0;

	for (const Industry *ind : Industry::Iterate()) {
		ctx_ind_total++;
		CargoType prod_cargo = INVALID_CARGO;
		uint8_t prod_rate = 0;
		for (const auto &p : ind->produced) {
			if (p.cargo != INVALID_CARGO) { prod_cargo = p.cargo; prod_rate = p.rate > 0 ? p.rate : 16; break; }
		}
		if (prod_cargo == INVALID_CARGO) continue;
		ctx_ind_prod++;

		for (const Industry *other : Industry::Iterate()) {
			if (other == ind) continue;
			for (const auto &a : other->accepted) {
				if (a.cargo == prod_cargo) {
					ctx_match_cargo++;
					int dx = std::abs((int)TileX(ind->location.tile) - (int)TileX(other->location.tile));
					int dy = std::abs((int)TileY(ind->location.tile) - (int)TileY(other->location.tile));
					uint cheb = std::max(dx, dy);
					if (cheb >= min_cheb && cheb <= max_cheb) {
						ctx_match_band++;
						/* Skip loops that already exist: offering them again makes
						 * the model repeat a finished order while fresh pairs rot. */
						if (!NeuralBuilder::GetInstance().IsPairBuilt(ind->index.base(), other->index.base())) {
							all_pairs.push_back({ind, other, cheb, prod_cargo, prod_rate});
						} else {
							ctx_match_built++;
						}
					}
					break;
				}
			}
		}
	}
	{
		std::ofstream dbg("ai_debug_console.log", std::ios::app);
		if (dbg.is_open()) dbg << "[CTX] ind=" << ctx_ind_total << " prod=" << ctx_ind_prod
			<< " match_cargo=" << ctx_match_cargo << " in_band=" << ctx_match_band
			<< " blocked_built=" << ctx_match_built << " pairs=" << all_pairs.size() << "\n";
	}

	/* Cover every cargo type fairly so the model never sees a coal-only menu
	 * just because coal pairs sort first. Group by cargo, sort each group by
	 * production rate then distance, then round-robin pick across groups. */
	std::sort(all_pairs.begin(), all_pairs.end(), [](const FreightPair &a, const FreightPair &b) {
		if (a.cargo != b.cargo) return a.cargo < b.cargo;
		if (a.rate != b.rate) return a.rate > b.rate;
		return a.dist < b.dist;
	});
	std::vector<std::vector<FreightPair>> groups;
	for (size_t i = 0; i < all_pairs.size(); ) {
		CargoType c = all_pairs[i].cargo;
		std::vector<FreightPair> g;
		while (i < all_pairs.size() && all_pairs[i].cargo == c) g.push_back(all_pairs[i++]);
		groups.push_back(std::move(g));
	}
	std::vector<FreightPair> valid_pairs;
	/* The brain needs a wide choice: after a dozen blocked pairs a list of
	 * forty is already mostly unusable. Round-robin over the cargo groups
	 * keeps the list diverse (every cargo type is represented). */
	const size_t max_pairs = 80;
	std::vector<size_t> idx(groups.size(), 0);
	bool any = true;
	while (valid_pairs.size() < max_pairs && any) {
		any = false;
		for (size_t g = 0; g < groups.size() && valid_pairs.size() < max_pairs; g++) {
			if (idx[g] < groups[g].size()) {
				valid_pairs.push_back(groups[g][idx[g]++]);
				any = true;
			}
		}
	}

	// Collect unique industries from valid pairs
	std::set<const Industry*> valid_industries;
	for (const auto &vp : valid_pairs) {
		valid_industries.insert(vp.src);
		valid_industries.insert(vp.dst);
	}

	ss << "  \"industries\": [\n";
	bool first_ind = true;

	auto serialize_ind = [&](const Industry *ind) {
		int prod_cargo = -1, prod_rate = 0;
		for (const auto &p : ind->produced) {
			if (p.cargo != INVALID_CARGO) { prod_cargo = (int)p.cargo; prod_rate = (int)p.rate; break; }
		}
		int acc_cargo = -1;
		for (const auto &a : ind->accepted) {
			if (a.cargo != INVALID_CARGO) { acc_cargo = (int)a.cargo; break; }
		}

		const auto &recent_fails = StrategicPlanner::GetInstance().GetRecentFailures();
		bool is_blocked = false;
		if (prod_cargo != -1) {
			for (const auto &rf : recent_fails) {
				if (rf.origin_id == (uint32_t)ind->index.base()) {
					is_blocked = true;
					break;
				}
			}
		}

		if (!first_ind) ss << ",\n";
		first_ind = false;
		ss << "    {\"id\": " << (int)ind->index.base()
		   << ", \"type\": \"" << ind->GetCachedName() << "\""
		   << ", \"x\": " << (int)TileX(ind->location.tile)
		   << ", \"y\": " << (int)TileY(ind->location.tile)
		   << ", \"produces\": " << prod_cargo
		   << ", \"rate\": " << prod_rate
		   << ", \"accepts\": " << acc_cargo;
		if (is_blocked) {
			ss << ", \"BLOCKED\": true";
		}
		ss << "}";
	};

	for (const Industry *ind : valid_industries) serialize_ind(ind);

	ss << "\n  ],\n";

	// 2.5 Suggested valid pairs with precomputed Chebyshev distances
	ss << "  \"valid_pairs\": [\n";
	for (size_t i = 0; i < valid_pairs.size(); ++i) {
		if (i > 0) ss << ",\n";
		const auto &vp = valid_pairs[i];
		/* Realistic-but-cautious estimate aligned with builder (actual tiles*350+120k,
		 * ~2.7*dist tiles typical). Builder can attempt+rollback if short. */
		const int64_t est_cost = static_cast<int64_t>(vp.dist) * 950 + 130000;
		/* A pair that hangs on an existing station is much more likely to be
		 * buildable: the corridor is short and it grows the network instead
		 * of laying a second line through the same wild. */
		const bool hub = NeuralBuilder::GetInstance().HasHubStation(company, vp.src->location.tile) ||
		                 NeuralBuilder::GetInstance().HasHubStation(company, vp.dst->location.tile);
		ss << "    {\"origin_id\": " << (int)vp.src->index.base()
		   << ", \"dest_id\": " << (int)vp.dst->index.base()
		   << ", \"dist\": " << vp.dist
		   << ", \"est_cost\": " << est_cost
		   << ", \"affordable\": " << ((self_available <= 0 || est_cost <= self_available) ? "true" : "false")
		   << ", \"hub\": " << (hub ? "true" : "false")
		   << ", \"cargo\": " << (int)vp.cargo << "}";
	}
	ss << "\n  ],\n";

	/* 2.56 Cargo chains: a hub industry accepts one cargo and produces another.
	 * Feeding the hub enables its output leg. Surfacing both legs lets Gemini
	 * steer towards a single station at the hub instead of spawning duplicates. */
	{
		struct ChainHint { uint32_t src, hub, dst; CargoType in_cargo, out_cargo; uint d1, d2; };
		std::vector<ChainHint> chains;
		for (const Industry *hub : Industry::Iterate()) {
			CargoType out_cargo = INVALID_CARGO;
			for (const auto &p : hub->produced) { if (p.cargo != INVALID_CARGO) { out_cargo = p.cargo; break; } }
			if (out_cargo == INVALID_CARGO) continue;
			bool accepts_any = false;
			std::vector<CargoType> in_cargos;
			for (const auto &a : hub->accepted) { if (a.cargo != INVALID_CARGO) { in_cargos.push_back(a.cargo); accepts_any = true; } }
			if (!accepts_any) continue;

			for (CargoType in_cargo : in_cargos) {
				for (const Industry *src : Industry::Iterate()) {
					if (src == hub) continue;
					bool makes = false;
					for (const auto &p : src->produced) { if (p.cargo == in_cargo) { makes = true; break; } }
					if (!makes) continue;
					int dx = std::abs((int)TileX(src->location.tile) - (int)TileX(hub->location.tile));
					int dy = std::abs((int)TileY(src->location.tile) - (int)TileY(hub->location.tile));
					uint d1 = std::max(dx, dy);
					if (d1 < min_cheb || d1 > max_cheb) continue;

					for (const Industry *dst : Industry::Iterate()) {
						if (dst == hub || dst == src) continue;
						bool takes = false;
						for (const auto &a : dst->accepted) { if (a.cargo == out_cargo) { takes = true; break; } }
						if (!takes) continue;
						int dx2 = std::abs((int)TileX(hub->location.tile) - (int)TileX(dst->location.tile));
						int dy2 = std::abs((int)TileY(hub->location.tile) - (int)TileY(dst->location.tile));
						uint d2 = std::max(dx2, dy2);
						if (d2 < min_cheb || d2 > max_cheb) continue;
						chains.push_back({src->index.base(), hub->index.base(), dst->index.base(), in_cargo, out_cargo, d1, d2});
						if (chains.size() >= 24) break;
					}
					if (chains.size() >= 24) break;
				}
				if (chains.size() >= 24) break;
			}
			if (chains.size() >= 24) break;
		}
		{
			std::ofstream dbg("ai_debug_console.log", std::ios::app);
			if (dbg.is_open()) dbg << "[CTX] valid_pairs_out=" << valid_pairs.size() << " chains=" << chains.size() << "\n";
		}
		ss << "  \"cargo_chains\": [\n";
		for (size_t i = 0; i < chains.size(); ++i) {
			if (i > 0) ss << ",\n";
			const auto &ch = chains[i];
			ss << "    {\"src\": " << ch.src << ", \"hub\": " << ch.hub << ", \"dst\": " << ch.dst
			   << ", \"in_cargo\": " << (int)ch.in_cargo << ", \"out_cargo\": " << (int)ch.out_cargo
			   << ", \"dist_in\": " << ch.d1 << ", \"dist_out\": " << ch.d2 << "}";
		}
		ss << "\n  ],\n";
	}

	/* 2.55 Towns: the brain must see population centres to judge passenger demand. */
	{
		ss << "  \"towns\": [\n";
		bool first_town = true;
		uint towns_listed = 0;
		for (const Town *t : Town::Iterate()) {
			if (towns_listed >= 24) break;
			if (t->cache.population < 100) continue;
			if (!first_town) ss << ",\n";
			first_town = false;
			towns_listed++;
			ss << "    {\"id\": " << (int)t->index.base()
			   << ", \"name\": \"" << t->GetCachedName() << "\""
			   << ", \"x\": " << (int)TileX(t->xy)
			   << ", \"y\": " << (int)TileY(t->xy)
			   << ", \"population\": " << t->cache.population << "}";
		}
		ss << "\n  ],\n";
	}

	/* 2.6 Passenger corridors. Without this block the model only ever sees
	 * freight pairs and can never order BUILD_PASSENGER, so towns stay
	 * untouched no matter how good the cloud brain is. */
	{
		auto passenger = StrategicPlanner::GetInstance().FindBestPassengerCorridors(company, 4);
		ss << "  \"passenger_pairs\": [\n";
		bool first_pp = true;
		for (const auto &corr : passenger) {
			if (!first_pp) ss << ",\n";
			first_pp = false;
			const int64_t est_cost = static_cast<int64_t>(corr.distance) * 950 + 130000;
			const bool hub = NeuralBuilder::GetInstance().HasHubStation(company, Town::Get(corr.town_a)->xy) ||
			                 NeuralBuilder::GetInstance().HasHubStation(company, Town::Get(corr.town_b)->xy);
			ss << "    {\"origin_id\": " << (int)corr.town_a.base()
			   << ", \"dest_id\": " << (int)corr.town_b.base()
			   << ", \"dist\": " << corr.distance
			   << ", \"est_cost\": " << est_cost
			   << ", \"affordable\": " << ((self_available <= 0 || est_cost <= self_available) ? "true" : "false")
			   << ", \"hub\": " << (hub ? "true" : "false")
			   << ", \"cargo\": \"passengers\"}";
		}
		ss << "\n  ],\n";
	}

	// 3. Engineering Feedback from Builder
	const auto &recent_fails = StrategicPlanner::GetInstance().GetRecentFailures();
	ss << "  \"recent_construction_feedback\": [\n";
	for (size_t i = 0; i < recent_fails.size(); ++i) {
		if (i > 0) ss << ",\n";
		ss << "    {\"origin_id\": " << recent_fails[i].origin_id
		   << ", \"dest_id\": " << recent_fails[i].dest_id
		   << ", \"status\": \"BLOCKED\""
		   << ", \"reason\": \"" << recent_fails[i].reason << "\"}";
	}
	/* The route that is being built right now is not available either: the
	 * brain kept picking the same pair again and again while the pipeline
	 * was busy with it. */
	const auto pending_pair = NeuralBuilder::GetInstance().GetPendingPair();
	if (pending_pair.first != UINT32_MAX) {
		if (!recent_fails.empty()) ss << ",\n";
		ss << "    {\"origin_id\": " << pending_pair.first
		   << ", \"dest_id\": " << pending_pair.second
		   << ", \"status\": \"IN_PROGRESS\""
		   << ", \"reason\": \"route is already under construction\"}";
	}
	ss << "\n  ]\n";
	ss << "}\n";

	/* DIAGNOSTIC: dump every industry and every producer->consumer pair distance. */
	{
		std::ostringstream d;
		int total = 0;
		for (const Industry *ind : Industry::Iterate()) {
			total++;
			d << "IND id=" << (int)ind->index.base()
			  << " type=" << ind->type
			  << " name=" << ind->GetCachedName()
			  << " x=" << (int)TileX(ind->location.tile)
			  << " y=" << (int)TileY(ind->location.tile)
			  << " prod=";
			for (const auto &p : ind->produced) d << "[" << (int)p.cargo << ":" << (int)p.rate << "]";
			d << " acc=";
			for (const auto &a : ind->accepted) d << "[" << (int)a.cargo << "]";
			d << "\n";
		}
		d << "TOTAL_INDUSTRIES=" << total << "\n";
		d << "VALID_PAIRS=" << valid_pairs.size() << "\n";
		for (const auto &vp : valid_pairs) {
			d << "PAIR " << (int)vp.src->index.base() << " -> " << (int)vp.dst->index.base()
			  << " cargo=" << (int)vp.cargo << " cheb=" << vp.dist << "\n";
		}
		const std::string text = d.str();
		std::ofstream f1("neural_industry_dump.txt", std::ios::trunc);
		if (f1.is_open()) f1 << text;
		std::ofstream f2("build_ninja/neural_industry_dump.txt", std::ios::trunc);
		if (f2.is_open()) f2 << text;
	}

	return ss.str();
}