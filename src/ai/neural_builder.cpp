#include "../stdafx.h"
#include "neural_builder.h"
#include "neural_bridge.h"
#include "strategic_planner.h"
#include "experience_memory.h"
#include "ai_thought_log.h"
#include "../rail_map.h"
#include "../station_map.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../station_base.h"
#include "../station_cmd.h"
#include "../industry.h"
#include "../town.h"
#include "../command_func.h"
#include "../rail_cmd.h"
#include "../rail.h"
#include "../slope_func.h"
#include "../terraform_cmd.h"
#include "../vehicle_cmd.h"
#include "../vehicle_base.h"
#include "../train.h"
#include "../order_cmd.h"
#include "../misc_cmd.h"
#include "../train_cmd.h"
#include "../signal_func.h"
#include "../map_func.h"
#include "../tile_map.h"
#include "../newgrf_house.h"
#include "table/strings.h"
#include "../landscape_cmd.h"
#include "../bridge_map.h"
#include "../bridge.h"
#include "../timer/timer_game_calendar.h"
#include "../settings_type.h"
#include "../tunnelbridge_cmd.h"
#include "../tunnelbridge_map.h"
#include "../direction_type.h"
#include "../track_func.h"
#include "../viewport_func.h"
#include "../engine_func.h"
#include "../articulated_vehicles.h"
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <cmath>

/*
 * ============================================================================
 * NATIVE C++ RAILWAY BUILDER — ADMIRAL-AI ARCHITECTURE
 * ============================================================================
 * Reference: OpenTTD AdmiralAI (railroutebuilder.nut, railpathfinder.nut)
 *
 * Core Invariants:
 * 1. Directional A*: nodes are (cur, prev). 90° turns PROHIBITED in neighbor gen.
 * 2. Station tiles strictly blocked in pathfinder (never cuts through platforms).
 * 3. Platform approach vector enforced: A* starts with [exit_tile, platform_end_tile].
 * 4. Throats built AFTER pathfinding: orientation derived from actual arrival tile.
 * 5. Track bits chosen by 3-tile context (prev, cur, next).
 * 6. Closed-loop invariant: train enters rear, passes through, exits front, loops back.
 * ============================================================================
 */

/* ----------------------------------------------------------------------------
 * 1. DIRECTIONAL A* PATHFINDER (AyStar / RailPF equivalent)
 * ---------------------------------------------------------------------------- */

struct DirPfNode {
	TileIndex tile = INVALID_TILE;
	TileIndex prev = INVALID_TILE;
	int last_turn_dir = 0; // 0 = straight, +1 = right turn, -1 = left turn
	int g_cost = 0;
	int f_cost = 0;

	bool operator>(const DirPfNode &other) const { return f_cost > other.f_cost; }
};

/* Diagnostics: where did the pathfinder get stuck on the last failure? */
static TileIndex g_pf_stuck = INVALID_TILE;
static int g_pf_bridge_fail = 0;  // depth of last refused bridge probe
static int g_pf_best_dist = INT_MAX;  ///< DistanceManhattan from the closest explored tile to the goal.
static uint32_t g_pf_explored = 0;    ///< Nodes popped by the last search.
static std::string g_pf_start_block;   ///< Why all neighbors were rejected when explored<=1.

/* Diagnostics: rejection breakdown of the last corridor search. The A* tries
 * thousands of neighbours; without a breakdown a failed plan is just a
 * number. */
static const char *g_pf_rej_names[] = {
	"invalid", "portal-axis", "180", "revx", "revy", "dblturn", "ignored",
	"station", "industry", "existing-rail", "existing-bridge", "water-turn",
	"bridge-after-turn", "water-hop", "civil", "slope", "bridge-cost", "off-axis"
};
static constexpr int g_pf_rej_count = (int)std::size(g_pf_rej_names);
static uint g_pf_rej_counts[32];

/** @return Rejection breakdown as "name=count" pairs, most frequent first. */
static std::string PfRejectionSummary()
{
	std::vector<std::pair<uint, std::string>> items;
	for (int k = 0; k < g_pf_rej_count; k++) {
		if (g_pf_rej_counts[k] == 0) continue;
		items.emplace_back(g_pf_rej_counts[k], g_pf_rej_names[k]);
	}
	std::sort(items.begin(), items.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
	std::string out;
	for (size_t k = 0; k < items.size() && k < 8; k++) {
		if (!out.empty()) out += ",";
		out += items[k].second + "=" + std::to_string(items[k].first);
	}
	if (out.empty()) out = "none";
	return out;
}

struct TileNodeKey {
	uint32_t tile;
	uint32_t prev;
	int last_turn;

	bool operator==(const TileNodeKey &o) const {
		return tile == o.tile && prev == o.prev && last_turn == o.last_turn;
	}
};

struct TileNodeHash {
	size_t operator()(const TileNodeKey &k) const {
		size_t h1 = std::hash<uint32_t>()(k.tile);
		size_t h2 = std::hash<uint32_t>()(k.prev);
		size_t h3 = std::hash<int>()(k.last_turn);
		return h1 ^ (h2 << 1) ^ (h3 << 2);
	}
};

/**
 * Native OpenTTD 3-tile curve solver.
 * Cloned verbatim from OpenTTD ScriptRail::SimulateDrag.
 * Handles every entrance/exit vector without guesswork.
 */
static Track TrackFrom3Tiles(TileIndex from, TileIndex tile, TileIndex to)
{
	if (TileY(from) == TileY(to)) return Track::X;
	if (TileX(from) == TileX(to)) return Track::Y;

	if (TileY(from) < TileY(tile)) {
		return (TileX(to) < TileX(tile)) ? Track::Upper : Track::Left;
	} else if (TileY(from) > TileY(tile)) {
		return (TileX(to) < TileX(tile)) ? Track::Right : Track::Lower;
	} else if (TileX(from) < TileX(tile)) {
		return (TileY(to) < TileY(tile)) ? Track::Upper : Track::Right;
	} else if (TileX(from) > TileX(tile)) {
		return (TileY(to) < TileY(tile)) ? Track::Left : Track::Lower;
	}
	return Track::X;
}

static bool FindBridgeTypeForLength(uint bridge_len, BridgeType &out_type);
static bool ReshapeSlopeForRail(TileIndex tile, Track piece);

/**
 * Verbatim port of OpenTTD ScriptRail::SimulateDrag: returns the track bit for
 * the tile between @p from and @p to and snaps @p to onto the tile next to
 * @p tile (the drag end must touch the start tile).
 *
 * TrackFrom3Tiles above is only valid for three collinear neighbours; a depot
 * throat always has a perpendicular neighbour, so it needs this exact solver.
 */
static Track SimulateDragTrack(TileIndex from, TileIndex tile, TileIndex &to)
{
	const int tx = (int)TileX(tile), ty = (int)TileY(tile);
	const int fx = (int)TileX(from), fy = (int)TileY(from);
	int ex = (int)TileX(to),   ey = (int)TileY(to);
	const int diag = std::abs(std::abs(ex - tx) - std::abs(ey - ty));

	auto snap = [&](bool vertical) {
		if (vertical) {
			ey -= std::clamp(ey - ty, -1, 1);
		} else {
			ex -= std::clamp(ex - tx, -1, 1);
		}
	};

	Track track = Track::Begin;
	if (fy == ey) {
		track = Track::X;
		snap(false);
	} else if (fx == ex) {
		track = Track::Y;
		snap(true);
	} else if (fy < ty) {
		track = (ex < tx) ? Track::Upper : Track::Left;
		if (diag != 0) snap(false); else snap(true);
	} else if (fy > ty) {
		track = (ex < tx) ? Track::Right : Track::Lower;
		if (diag != 0) snap(false); else snap(true);
	} else if (fx < tx) {
		track = (ey < ty) ? Track::Upper : Track::Right;
		if (diag == 0) snap(false); else snap(true);
	} else if (fx > tx) {
		track = (ey < ty) ? Track::Left : Track::Lower;
		if (diag == 0) snap(false); else snap(true);
	}

	to = TileXY(ex, ey);
	return track;
}

/**
 * Direction-aware A* pathfinder equivalent to AdmiralAI RailPF.
 * Enforces: approach vector, no 90° turns, station blocking, bridge hops.
 */
static bool FindDirectionalRailPath(
	TileIndex start_tile, TileIndex start_prev,
	TileIndex goal_tile, TileIndex goal_next,
	RailType rt,
	const std::unordered_set<uint32_t> &ignored_tiles,
	bool avoid_civil,
	std::vector<TileIndex> &out_path,
	int max_off_axis = 0)
{
	out_path.clear();
	g_pf_stuck = INVALID_TILE;
	g_pf_best_dist = INT_MAX;
	g_pf_explored = 0;
	for (int k = 0; k < g_pf_rej_count; k++) g_pf_rej_counts[k] = 0;
	if (!IsValidTile(start_tile) || !IsValidTile(goal_tile)) return false;

	std::priority_queue<DirPfNode, std::vector<DirPfNode>, std::greater<DirPfNode>> open_set;
	std::unordered_map<TileNodeKey, int, TileNodeHash> g_score;
	std::unordered_map<TileNodeKey, TileNodeKey, TileNodeHash> came_from;

	/* The corridor must LEAVE the portal along the platform axis: the portal
	 * tile already carries a straight rail on that axis, so a perpendicular exit
	 * would need a second straight rail on the same tile � a diamond crossing
	 * (CROSS_GUARD) that tears the ring apart.
	 * The goal side always enforced this through the arrival-vector check; the
	 * start side had no such rule and produced the crossing on the very first
	 * tile of every corridor that started with a turn. */
	int start_dir_dx = 0, start_dir_dy = 0;
	if (IsValidTile(start_prev)) {
		const int ddx = (int)TileX(start_tile) - (int)TileX(start_prev);
		const int ddy = (int)TileY(start_tile) - (int)TileY(start_prev);
		start_dir_dx = (ddx > 0) - (ddx < 0);
		start_dir_dy = (ddy > 0) - (ddy < 0);
	}

	/* Corridor search in a BAND around the direct line between the portals.
	 * The unrestricted search needs 600k nodes and seconds of CPU per attempt
	 * and still ran out of budget; a band of a few dozen tiles finds the same
	 * corridors in a fraction of the time, which is what makes building many
	 * lines per game possible at all. */
	const int goal_dx = (int)TileX(goal_tile) - (int)TileX(start_tile);
	const int goal_dy = (int)TileY(goal_tile) - (int)TileY(start_tile);
	const double goal_len = std::sqrt(static_cast<double>(goal_dx) * goal_dx + static_cast<double>(goal_dy) * goal_dy);
	auto off_axis = [&](TileIndex t) -> double {
		if (goal_len < 1.0) return 0.0;
		const double rx = static_cast<double>((int)TileX(t) - (int)TileX(start_tile));
		const double ry = static_cast<double>((int)TileY(t) - (int)TileY(start_tile));
		return std::abs(rx * goal_dy - ry * goal_dx) / goal_len;
	};

	// AdmiralAI cost model
	const int COST_TILE = 100;
	const int COST_TURN = 20;
	const int COST_SLOPE = 40;
	const int COST_BRIDGE_PER_TILE = 50;

	DirPfNode root;
	root.tile = start_tile;
	root.prev = start_prev;
	root.last_turn_dir = 0;
	root.g_cost = 0;
	root.f_cost = (int)DistanceManhattan(start_tile, goal_tile) * COST_TILE;

	open_set.push(root);
	g_score[{start_tile.base(), start_prev.base(), 0}] = 0;

	bool found = false;
	DirPfNode best_goal;
	/* Diagnostics: how many times the goal was reached with a wrong arrival vector. */
	static uint32_t g_pf_goal_mismatch = 0;
	g_pf_goal_mismatch = 0;
	/* Budget must scale with the corridor itself, not only with the map size:
	 * a 300-tile alpine detour needs far more expansions than a 300-tile flat
	 * run, and the map-scale factor alone ran out at 240000 nodes on 1024x1024.
	 * It also needs a CEILING: an unaffordable 800-tile corridor burned 1.57M
	 * nodes per attempt and found nothing, stalling the game loop. */
	const int map_scale = std::max<int>(1, (int)std::max<uint>(Map::SizeX(), Map::SizeY()) / 256);
	const int mdist = (int)DistanceManhattan(start_tile, goal_tile);
	/* The turn rules (no 180, no double curve) make the plain Manhattan
	 * heuristic optimistic, so the search needs a lot more nodes than a naive
	 * estimate: 240k nodes were not enough on a 1024x1024 map and the plan
	 * failed with "Outbound not found" although a corridor existed. The wider
	 * the band, the more nodes it needs. */
	const int band_factor = (max_off_axis > 0) ? (1 + max_off_axis / 40) : 4;
	int budget = std::min(std::max(60000 * map_scale, mdist * 1500) * band_factor, 900000);

	static const int dxs[4] = { 1, -1, 0, 0 };
	static const int dys[4] = { 0, 0, 1, -1 };

	while (!open_set.empty() && --budget > 0) {
		DirPfNode cur = open_set.top();
		open_set.pop();
		g_pf_explored++;
		const bool diag_start = (g_pf_explored == 1);

		const int cur_dist = (int)DistanceManhattan(cur.tile, goal_tile);
		if (cur_dist < g_pf_best_dist) {
			g_pf_best_dist = cur_dist;
			g_pf_stuck = cur.tile;
		}

		if (cur.tile == goal_tile) {
			/* The corridor must arrive at the goal portal ALONG the platform axis:
			 * the portal tile already carries a straight rail on that axis, and a
			 * perpendicular arrival would need a second straight on the same tile
			 * � a diamond crossing that tears the ring apart.
			 * A wrong arrival is NOT a valid fallback: it used to be accepted as
			 * "alt_goal" and produced exactly those broken rings. The node is
			 * discarded and the search continues looking for a proper arrival. */
			if (goal_next != INVALID_TILE && cur.prev != INVALID_TILE) {
				int arr_dx = (int)TileX(cur.tile) - (int)TileX(cur.prev);
				int arr_dy = (int)TileY(cur.tile) - (int)TileY(cur.prev);
				int req_dx = (int)TileX(goal_next) - (int)TileX(goal_tile);
				int req_dy = (int)TileY(goal_next) - (int)TileY(goal_tile);
				if (arr_dx != req_dx || arr_dy != req_dy) {
					g_pf_goal_mismatch++;
					continue;
				}
			}
			best_goal = cur;
			found = true;
			break;
		}

		TileNodeKey cur_key{cur.tile.base(), cur.prev.base(), cur.last_turn_dir};
		if (cur.g_cost > g_score[cur_key]) continue;

		int cx = (int)TileX(cur.tile);
		int cy = (int)TileY(cur.tile);
		int in_dx = (cur.prev != INVALID_TILE) ? (cx - (int)TileX(cur.prev)) : 0;
		int in_dy = (cur.prev != INVALID_TILE) ? (cy - (int)TileY(cur.prev)) : 0;

		for (int i = 0; i < 4; i++) {
			auto rej = [&](const char *reason) {
				for (int k = 0; k < g_pf_rej_count; k++) {
					if (reason == g_pf_rej_names[k]) { g_pf_rej_counts[k]++; break; }
				}
				if (!diag_start) return;
				if (!g_pf_start_block.empty()) g_pf_start_block += "|";
				g_pf_start_block += std::to_string(i);
				g_pf_start_block += ":";
				g_pf_start_block += reason;
			};
			int nx = cx + dxs[i];
			int ny = cy + dys[i];
			TileIndex next = TileXY(nx, ny);
			if (!IsValidTile(next)) { rej("invalid"); continue; }

			/* Band limit: stay near the direct line unless the search is
			 * explicitly unrestricted. */
			if (max_off_axis > 0 && off_axis(next) > (double)max_off_axis) { rej("off-axis"); continue; }

			/* Hard rule on the first step: continue straight along the portal
			 * axis. Without it the corridor could leave the platform sideways
			 * and lay a perpendicular straight on the portal tile � a diamond. */
			if (diag_start && (start_dir_dx != 0 || start_dir_dy != 0)) {
				if (dxs[i] != start_dir_dx || dys[i] != start_dir_dy) { rej("portal-axis"); continue; }
			}

			// AdmiralAI invariant: never turn 180° back
			if (cur.prev != INVALID_TILE && next == cur.prev) { rej("180"); continue; }

			// AdmiralAI invariant: PROHIBIT 90° TURNS
			// If we entered with (in_dx, in_dy), we cannot immediately make a sharp turn
			// that reverses the perpendicular component.
			if (in_dx != 0 && dxs[i] == -in_dx) { rej("revx"); continue; }
			if (in_dy != 0 && dys[i] == -in_dy) { rej("revy"); continue; }

			// HARD RAILWAY RULE: After a turn, you cannot turn in the opposite direction on the very next tile!
			// Must be either straight (0) or continue in the SAME turn direction.
			int this_turn = 0;
			if (in_dx != 0 || in_dy != 0) {
				if (in_dx != dxs[i] || in_dy != dys[i]) {
					// 2D cross product (in x out) gives turn sign: +1 = right, -1 = left
					int cross = in_dx * dys[i] - in_dy * dxs[i];
					this_turn = (cross > 0) ? 1 : ((cross < 0) ? -1 : 0);
					/* Two diagonal tiles in a row NEVER connect in OpenTTD.
					 * A curve tile must be followed by a straight tile. */
					if (cur.last_turn_dir != 0) { rej("dblturn"); continue; }
				}
			}

			// AdmiralAI invariant: ignore list (station surroundings protection)
			if (ignored_tiles.count(next.base()) != 0) { rej("ignored"); continue; }

			TileType tt = GetTileType(next);

			// AdmiralAI invariant: never cut through station tiles (except goal)
			if (tt == TileType::Station && next != goal_tile) { rej("station"); continue; }
			if (tt == TileType::Industry) { rej("industry"); continue; }

			/* Never run over rails that already exist. A corridor that crosses an
			 * older line would complete a diamond on that tile and tear both
			 * rings apart (CROSS_GUARD at build time). The only plain-rail tile
			 * we may enter is the goal: the portal endpoint we laid ourselves.
			 * The same holds for bridges: crossing one perpendicular is a
			 * crossing as well, and the deck cannot carry a second track. */
			if (next != goal_tile) {
				if (tt == TileType::TunnelBridge) { rej("existing-bridge"); continue; }
				if (tt == TileType::Railway && IsPlainRailTile(next)) { rej("existing-rail"); continue; }
			}

			/* Strict mode: go around towns and roads instead of bulldozing them.
			 * A second, permissive pass runs only when no clean corridor exists. */
			if (avoid_civil && (tt == TileType::House || tt == TileType::Road || tt == TileType::Object)) { rej("civil"); continue; }

			int step_cost = COST_TILE;
			TileIndex actual_next = next;

			// Water handling: bridge hop (2-12 tiles along cardinal axis).
			// Jagged shorelines often put a height mismatch on the nearest bank,
			// so probe further than the visible width and log every refusal.
			if (tt == TileType::Water) {
				if (in_dx != dxs[i] || in_dy != dys[i]) { rej("water-turn"); continue; } // bridge must be straight
				/* Bridge ramp must follow a straight rail tile: no turning onto a bridge. */
				if (cur.last_turn_dir != 0) { rej("bridge-after-turn"); continue; }
				TileIndex bridge_dest = INVALID_TILE;
				/* A span of more than 6 water tiles is a river or a strait, not
				 * a brook: the engine refuses it (the ramp has to be levelled,
				 * the length has to fit a bridge type) and the whole line dies
				 * on it. A corridor must find a way around instead. */
				for (int blen = 2; blen <= 7; blen++) {
					TileIndex probe = TileXY(cx + dxs[i] * blen, cy + dys[i] * blen);
					if (!IsValidTile(probe)) break;
					TileType ptt = GetTileType(probe);
					/* An existing bridge deck is NOT a bank: anchoring a new span
					 * on it produced "bridge over a bridge" and a dead corridor. */
					if (ptt != TileType::Water && ptt != TileType::Industry &&
							ptt != TileType::Station && ptt != TileType::TunnelBridge) {
						/* The span must not cross a bridge that is already there:
						 * the engine answers STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST
						 * and the whole line dies on it. Look ahead along the
						 * span and refuse it here. */
						bool span_has_bridge = false;
						for (int k = 1; k < blen; k++) {
							const TileIndex mid = TileXY(cx + dxs[i] * k, cy + dys[i] * k);
							if (!IsValidTile(mid)) continue;
							if (GetTileType(mid) == TileType::TunnelBridge || IsBridgeAbove(mid)) {
								span_has_bridge = true;
								break;
							}
						}
						if (span_has_bridge) continue;
						/* QueryCost only checks the global max length, so a bridge
						 * type that cannot span this gap still "passes" here. Pick a
						 * type that really fits first, then validate the terrain. */
						BridgeType btype = 0;
						if (!FindBridgeTypeForLength((uint)blen - 1, btype)) continue;
						auto r = Command<Commands::BuildBridge>::Do(
							CommandFlagsToDCFlags(GetCommandFlags<Commands::BuildBridge>()) | DoCommandFlag::QueryCost,
							probe, cur.tile, TransportType::Rail, btype, rt, INVALID_ROADTYPE);
						UpdateSignalsInBuffer();
						if (r.Succeeded()) {
							/* The far bank must be real land. If the tile
							 * behind it is water as well, the corridor needs a
							 * SECOND bridge right behind the first one, and
							 * the gap between the two decks stays open: the
							 * train drives into the water and stops there
							 * (two bridges with water in between, seen in
							 * the track dump). */
							const TileIndex behind = TileXY(cx + dxs[i] * (blen + 1), cy + dys[i] * (blen + 1));
							if (IsValidTile(behind) && GetTileType(behind) == TileType::Water) continue;
							bridge_dest = probe;
							step_cost = blen * (COST_TILE + COST_BRIDGE_PER_TILE);
							break;
						}
						g_pf_bridge_fail = blen; // remember deepest usable bank for diagnostics
					}
				}
				if (bridge_dest == INVALID_TILE) {
					g_pf_bridge_fail = 0; // hop failed from this tile entirely
					rej("water-hop");
					continue;
				}
				actual_next = bridge_dest;
			} else {
				// Turn penalty
				if (this_turn != 0) {
					/* Prefer two straight tiles out of the platform, but don't hard-fail the
					 * search when the only exit is blocked (causes nodes=1/2, block=turn@start).
					 * A huge penalty keeps straight exits dominant while allowing a last-resort
					 * turn that still obeys rail validity rules. */
					int dist_start = (int)DistanceManhattan(cur.tile, start_tile);
					int dist_goal  = (int)DistanceManhattan(cur.tile, goal_tile);
					if (dist_start < 2) {
						step_cost += 200000;
					} else if (dist_start < 4 || dist_goal < 3) {
						step_cost += 50000;
					} else {
						step_cost += COST_TURN;
					}
				}
				// Terrain penalty: real hills cost earthworks
				if (!IsTileFlat(next)) step_cost += COST_SLOPE;

				/* Demolition is not free. Without these penalties A* happily cuts
				 * straight through a town because houses and roads looked like grass. */
				switch (tt) {
					case TileType::House:        step_cost += 20000; break; // demolish a house: angry town
					/* Roads are a trap: authority rating blocks their demolition,
					 * and the inevitable BUILD_FAIL rips the loop open. Refuse
					 * road tiles even in the relaxed pass � EXCEPT within two
					 * tiles of either portal, where the station plot often sits
					 * on a street and refusing it killed the search at nodes=1. */
					case TileType::Road:
						if (DistanceManhattan(cur.tile, start_tile) < 2 ||
								DistanceManhattan(cur.tile, goal_tile) < 2) {
							step_cost += 2000;
							break;
						}
						rej("road");
						continue;
					case TileType::TunnelBridge: step_cost += 2000;  break;
					case TileType::Trees:        step_cost += 300;   break;
					case TileType::Object:       step_cost += 5000;  break;
					default: break;
				}
			}

			int tent_g = cur.g_cost + step_cost;
			TileNodeKey next_key{actual_next.base(), cur.tile.base(), this_turn};
			auto it = g_score.find(next_key);
			if (it == g_score.end() || tent_g < it->second) {
				g_score[next_key] = tent_g;
				came_from[next_key] = cur_key;

				DirPfNode neighbor;
				neighbor.tile = actual_next;
				neighbor.prev = cur.tile;
				neighbor.last_turn_dir = this_turn;
				neighbor.g_cost = tent_g;
				neighbor.f_cost = tent_g + (int)DistanceManhattan(actual_next, goal_tile) * COST_TILE;
				open_set.push(neighbor);
			}
		}
	}

	if (!found) return false;

	// Reconstruct path
	out_path.push_back(best_goal.tile);
	TileNodeKey walk_key{best_goal.tile.base(), best_goal.prev.base(), best_goal.last_turn_dir};

	while (walk_key.prev != INVALID_TILE && walk_key.prev != start_prev.base()) {
		out_path.push_back(TileIndex(walk_key.prev));
		auto it = came_from.find(walk_key);
		if (it == came_from.end()) break;
		walk_key = it->second;
	}
	if (out_path.back() != start_tile) out_path.push_back(start_tile);

	std::reverse(out_path.begin(), out_path.end());

	/* Remove self-intersections. The A* state is (tile, prev, last_turn), so it
	 * may legitimately visit the SAME tile twice through different directions.
	 * The corridor would then need two different pieces on that tile � a
	 * diamond crossing (CROSS_GUARD) that tears the ring apart.
	 * Cutting the cycle keeps the path connected and the topology simple.
	 * The START (portal) and the GOAL (portal) MUST survive: the loop body
	 * between the two visits of the same tile is dropped and the repeated
	 * tile itself is kept exactly once.
	 *
	 * The erase ranges are chosen so the path stays geometrically connected:
	 *   j == 0 (the start repeats): drop tiles 1..i, the survivor p(i+1)
	 *       still touches p0 because pi == p0.
	 *   j  > 0: drop tiles j..i-1, the survivor pi still touches p(j-1)
	 *       because pi == pj.
	 * Every pass removes at least one tile, so the loop always terminates.
	 */
	{
		bool cut = true;
		while (cut) {
			cut = false;
			std::unordered_map<uint32_t, size_t> seen;
			for (size_t i = 0; i < out_path.size(); i++) {
				auto it = seen.find(out_path[i].base());
				if (it == seen.end()) {
					seen[out_path[i].base()] = i;
					continue;
				}
				const size_t j = it->second;
				if (j == 0) {
					/* The start tile is repeated later: drop the loop and the
					 * repeated copy, keep the start. */
					if (i + 1 >= out_path.size()) break;
					out_path.erase(out_path.begin() + 1, out_path.begin() + i + 1);
				} else {
					/* Drop the first copy and the loop body, keep the last. */
					out_path.erase(out_path.begin() + j, out_path.begin() + i);
				}
				cut = true;
				break;
			}
		}
	}
	if (out_path.empty()) return false;
	return out_path.size() >= 2;
}

/* ----------------------------------------------------------------------------
 * 2. TERRAIN & FLATTENING HELPERS
 * ---------------------------------------------------------------------------- */

/** Tile offset along an axis; offsets may be negative (front/rear ends). */
static TileIndex PlatTile(TileIndex site, Axis ax, int offset)
{
	return (ax == Axis::X) ? TileAddXY(site, offset, 0) : TileAddXY(site, 0, offset);
}

/**
 * Clear the plot so the station command can build on it.
 *
 * The plot tiles must already share one level (the site finder guarantees
 * that), so no terraforming is needed here � the engine draws the
 * foundations itself.
 */
static bool ClearAndFlattenArea(TileIndex site, uint w, uint h)
{
	auto flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
	for (uint y = 0; y < h; y++) {
		for (uint x = 0; x < w; x++) {
			TileIndex t = site + TileDiffXY(x, y);
			if (!IsValidTile(t)) return false;
			TileType tt = GetTileType(t);
			if (tt == TileType::Industry || tt == TileType::Water) return false;
			if (tt == TileType::Clear) continue;
			/* Leftover RAIL must go: BuildRailStation fails silently on it and
			 * the corridor is orphaned. */
			if (tt == TileType::Railway) {
				UpdateSignalsInBuffer();
				if (!Command<Commands::LandscapeClear>::Do(flags, t).Succeeded()) return false;
				continue;
			}
			/* A city object (building, owned land) has to be demolished
			 * first and it usually refuses: the plot is simply unusable. */
			if (tt == TileType::Object) {
				UpdateSignalsInBuffer();
				if (!Command<Commands::LandscapeClear>::Do(flags, t).Succeeded()) return false;
				continue;
			}
			/* Houses and roads are cleared by the station command itself
			 * (CheckFlatLandRailStation) — but that command runs with the
			 * Auto flag, and the engine REFUSES to bulldoze a house with
			 * the Auto flag (ClearTile_Town: STR_ERROR_BUILDING_MUST_BE_
			 * DEMOLISHED). The same refusal came back as a failed station
			 * build 113 times in a row. A manual demolition (no Auto flag)
			 * does work, so do that here and report the truth. */
			UpdateSignalsInBuffer();
			const auto manual_flags = DoCommandFlags{DoCommandFlag::Execute};
			if (!Command<Commands::LandscapeClear>::Do(manual_flags, t).Succeeded()) {
				/* The house could not be removed: the plot is unusable. */
				return false;
			}		}
	}
	return true;
}

/* ----------------------------------------------------------------------------
 * 3. STATION SITE FINDER (AdmiralAI StationManager equivalent)
 * ---------------------------------------------------------------------------- */

struct StationSiteResult {
	TileIndex site = INVALID_TILE;
	Axis axis = Axis::X;
	uint tracks = 1;
	uint plat_len = 4;
	bool existing = false; ///< Station was already on the map and is reused as-is.
	bool success = false;
};

static bool PortalEndsBuildable(TileIndex site, Axis axis, uint tracks, uint len, int level, uint *houses_out);

/**
 * Level (height) a tile reaches when flattened to its highest corner.
 *
 * The engine builds a station on any non-steep plateau whose tiles share one
 * level (see CheckBuildableTile: allowed_z must be equal for every tile).
 * Requiring a perfectly flat plot instead was the reason almost every plot
 * was rejected: "notflat=1042" in the REJECT log.
 */
static int TileFlatLevel(TileIndex t)
{
	auto [s, z] = GetTileSlopeZ(t);
	return z + GetSlopeMaxZ(s);
}

/* Diagnostics: rejection breakdown of the last station site search. */
static uint g_station_rej_notflat = 0, g_station_rej_blocked = 0, g_station_rej_portal = 0,
			   g_station_rej_catchment = 0, g_station_rej_ok = 0;
static uint g_station_rej_ind = 0, g_station_rej_water = 0, g_station_rej_station = 0;
static uint g_station_rej_considered = 0;

/**
 * Compact ASCII dump of the track layout around a tile.
 *
 * The junction geometry of a depot is impossible to judge from numbers
 * alone ("to_next=3"). This prints what is actually on the map: the rail
 * pieces per tile, the depot, the station and the surrounding terrain.
 * @param centre Tile to centre the dump on.
 * @param radius Radius in tiles.
 */
static std::string DumpTrackArea(TileIndex centre, int radius)
{
	auto ch = [](TileIndex t) -> char {
		switch (GetTileType(t)) {
			case TileType::Clear: return '.';
			case TileType::Water: return '~';
			case TileType::Road: return '=';
			case TileType::House: return 'h';
			case TileType::Industry: return 'I';
			case TileType::Trees: return 't';
			case TileType::TunnelBridge: return 'B';
			case TileType::Station: return 'S';
			default: break;
		}
		if (IsRailDepotTile(t)) return 'D';
		if (!IsPlainRailTile(t)) return '?';
		const TrackBits bits = GetTrackBits(t);
		if (bits == TrackBits{Track::X}) return '-';
		if (bits == TrackBits{Track::Y}) return '|';
		if (bits == TrackBits{Track::Upper}) return '/';
		if (bits == TrackBits{Track::Lower}) return '\\';
		if (bits == TrackBits{Track::Left}) return '\\';
		if (bits == TrackBits{Track::Right}) return '/';
		if (bits == TrackBits{Track::X, Track::Y}) return '+';
		return '*'; /* junction */
	};
	std::string out;
	const int cx = (int)TileX(centre), cy = (int)TileY(centre);
	for (int dy = -radius; dy <= radius; dy++) {
		for (int dx = -radius; dx <= radius; dx++) {
			const int px = cx + dx, py = cy + dy;
			if (px < 0 || py < 0) { out += ' '; continue; }
			const TileIndex t = TileXY((uint)px, (uint)py);
			out += IsValidTile(t) ? ch(t) : ' ';
		}
		out += '\n';
	}
	return out;
}

/**
 * Cargo label of a vehicle, resolved to the active label. *
 * A passenger coach carries NO cargo capacity (passengers travel by a separate
 * mechanism), so its refit mask stays empty and CanCarryCargo() is false. The
 * label is the only reliable statement of what it transports.
 */
static CargoLabel VehicleCargoLabel(const Engine *e)
{
	struct visitor {
		CargoLabel operator()(const CargoLabel &label) const { return label; }
		CargoLabel operator()(const MixedCargoType &mixed) const
		{
			switch (mixed) {
				case MCT_LIVESTOCK_FRUIT: return CT_LIVESTOCK;
				case MCT_GRAIN_WHEAT_MAIZE: return CT_GRAIN;
				case MCT_VALUABLES_GOLD_DIAMONDS: return CT_VALUABLES;
				default: return CT_INVALID;
			}
		}
	};
	return std::visit(visitor{}, e->info.cargo_label);
}

/**
 * Compact ASCII map of the terrain around a tile.
 * Shows exactly what the station plot has to fight: water, houses, roads,
 * industry. Without it a rejected plot is just a number.
 */
static std::string TerrainNeighbourhood(TileIndex centre, int radius)
{
	auto ch = [](TileIndex t) -> char {
		switch (GetTileType(t)) {
			case TileType::Clear: return '.';
			case TileType::Water: return '~';
			case TileType::Road: return '=';
			case TileType::House: return 'h';
			case TileType::Industry: return 'I';
			case TileType::Station: return 'S';
			case TileType::Railway: return 'R';
			case TileType::Trees: return 't';
			case TileType::TunnelBridge: return 'B';
			default: return '?';
		}
	};
	std::string out;
	const int cx = (int)TileX(centre), cy = (int)TileY(centre);
	for (int dy = -radius; dy <= radius; dy++) {
		for (int dx = -radius; dx <= radius; dx++) {
			const int px = cx + dx, py = cy + dy;
			if (px < 0 || py < 0) { out += ' '; continue; }
			const TileIndex t = TileXY((uint)px, (uint)py);
			out += IsValidTile(t) ? ch(t) : ' ';
		}
		out += '\n';
	}
	return out;
}

/** @return True when the target tile falls inside the station catchment
 *  (CA_UNMODIFIED = 4 tiles around every platform tile). A station that cannot
 *  reach its own industry hauls nothing, however clean the loop is. */
static bool SiteCoversTile(TileIndex site, Axis ax, uint tracks, uint len, TileIndex target)
{
	const int tx = (int)TileX(target);
	const int ty = (int)TileY(target);
	for (uint a = 0; a < len; a++) {
		for (uint b = 0; b < tracks; b++) {
			const int x = (int)TileX(site) + ((ax == Axis::X) ? (int)a : (int)b);
			const int y = (int)TileY(site) + ((ax == Axis::X) ? (int)b : (int)a);
			if (std::abs(tx - x) <= (int)CA_UNMODIFIED && std::abs(ty - y) <= (int)CA_UNMODIFIED) return true;
		}
	}
	return false;
}

/** Industry-aware wrapper: an industry occupies a multi-tile area, so any of
 *  its tiles landing inside the catchment is enough to receive cargo. */
static bool SiteCoversIndustry(TileIndex site, Axis ax, uint tracks, uint len, TileIndex ind_tile)
{
	for (const Industry *ind : Industry::Iterate()) {
		if (ind->location.tile != ind_tile) continue;
		const TileArea &area = ind->location;
		for (uint y = 0; y < area.h; y++) {
			for (uint x = 0; x < area.w; x++) {
				if (SiteCoversTile(site, ax, tracks, len, TileXY(TileX(area.tile) + x, TileY(area.tile) + y))) return true;
			}
		}
		return false;
	}
	return SiteCoversTile(site, ax, tracks, len, ind_tile);
}

/** Hub score: how many industries fall inside this station's catchment.
 *  A station that serves several enterprises becomes a natural shared node,
 *  so we prefer it over a single-purpose plot (future chains, less sprawl). */
static uint CountIndustriesInCatchment(TileIndex site, Axis ax, uint tracks, uint len)
{
	uint count = 0;
	for (const Industry *ind : Industry::Iterate()) {
		const TileArea &area = ind->location;
		bool covered = false;
		for (uint y = 0; y < area.h && !covered; y++) {
			for (uint x = 0; x < area.w && !covered; x++) {
				if (SiteCoversTile(site, ax, tracks, len, TileXY(TileX(area.tile) + x, TileY(area.tile) + y))) covered = true;
			}
		}
		if (covered) count++;
	}
	return count;
}

static StationSiteResult FindStationSiteNearIndustry(TileIndex ind_tile, Axis preferred_axis, uint tracks, uint length)
{
	StationSiteResult best;
	/* A perfectly level plot is rare, so search far enough. */
	const int search_radius = 20;
	uint best_hub = 0;
	uint best_houses = UINT_MAX;
	int best_r = INT_MAX;

	/* Diagnostics: why did the search fail? Without this the REJECT log only
	 * says "a_ok=0" and the real blocker stays invisible. The counters cover
	 * every candidate plot of this one search. */
	static uint rej_notflat = 0, rej_blocked = 0, rej_portal = 0, rej_catchment = 0, rej_ok = 0;
	static uint rej_ind = 0, rej_water = 0, rej_station = 0, rej_considered = 0;
	rej_notflat = rej_blocked = rej_portal = rej_catchment = rej_ok = 0;
	rej_ind = rej_water = rej_station = rej_considered = 0;

	// Search in expanding rings around the industry, but pick the best hub plot.
	for (int r = 2; r <= search_radius; r++) {
		for (int dy = -r; dy <= r; dy++) {
			for (int dx = -r; dx <= r; dx++) {
				if (std::max(std::abs(dx), std::abs(dy)) != r) continue;

				TileIndex candidate = ind_tile + TileDiffXY(dx, dy);
				if (!IsValidTile(candidate)) continue;
				g_station_rej_considered++;
				// Try preferred axis first, then fallback
				Axis axes[2] = { preferred_axis, (preferred_axis == Axis::X) ? Axis::Y : Axis::X };
				for (Axis ax : axes) {
					uint w = (ax == Axis::X) ? length : tracks;
					uint h = (ax == Axis::X) ? tracks : length;

					// Verify the rectangle: every tile must be on the SAME level and
					// none of them may be a steep slope. The engine levels such a
					// plateau itself (CheckBuildableTile compares allowed_z), so
					// demanding a perfectly flat plot rejected almost everything.
					bool ok = true;
					bool flat_bad = false, blocked_bad = false;
					int level = -1;
					uint houses = 0;
					for (uint iy = 0; iy < h && ok; iy++) {
						for (uint ix = 0; ix < w && ok; ix++) {
							TileIndex t = candidate + TileDiffXY(ix, iy);
							if (!IsValidTile(t)) { ok = false; break; }
							TileType tt = GetTileType(t);
							/* Houses and roads are bulldozed by the station command
							 * itself (CheckFlatLandRailStation clears the plot), so
							 * they must not veto the plot � near a town they cover
							 * EVERY plot. They only cost rating points, which the
							 * scoring below accounts for. Industries and water are
							 * never demolished. */
							if (tt == TileType::Industry) { ok = false; blocked_bad = true; rej_ind++; break; }
							if (tt == TileType::Water) { ok = false; blocked_bad = true; rej_water++; break; }
							if (tt == TileType::Station) { ok = false; blocked_bad = true; rej_station++; break; }
							/* A city object (building, owned land) may not be
							 * bulldozed for a station: the engine answers
							 * STR_ERROR_BUILDING_MUST_BE_DEMOLISHED and the
							 * whole line dies on it. Do not even try such a
							 * plot. */
							if (tt == TileType::Object) { ok = false; blocked_bad = true; break; }
							/* A road on the plot answers
							 * STR_ERROR_MUST_REMOVE_ROAD_FIRST: the station
							 * command does not remove it. */
							if (tt == TileType::Road) { ok = false; blocked_bad = true; break; }
							/* A depot cannot be bulldozed either
							 * (STR_ERROR_BUILDING_MUST_BE_DEMOLISHED). */
							if (IsRailDepotTile(t)) { ok = false; blocked_bad = true; break; }
							/* The engine refuses a station on a steep slope
							 * (STR_ERROR_FLAT_LAND_REQUIRED), so the plot has
							 * to be perfectly level — a plateau of one level
							 * is not enough. */
							if (!IsTileFlat(t)) { ok = false; flat_bad = true; break; }
							/* The tile the station must serve (industry tile or
							 * town centre) must survive: bulldozing it destroys
							 * the industry or the town itself. */
							if (t == ind_tile) { ok = false; blocked_bad = true; break; }
							if (tt == TileType::House || tt == TileType::Road) houses++;
							if (IsSteepSlope(GetTileSlope(t))) { ok = false; flat_bad = true; break; }
							const int lvl = TileFlatLevel(t);
							if (level < 0) level = lvl; else if (level != lvl) { ok = false; flat_bad = true; break; }
						}
					}
					if (!ok) {
						if (flat_bad) rej_notflat++; else if (blocked_bad) rej_blocked++;
						continue;
					}

					/* Both platform ends need two buildable tiles for the portals.
					 * Without this the corridor is glued straight onto the platform.
					 * The portal tiles must share the platform level, otherwise the
					 * rail cannot leave the platform. */
					uint portal_houses = 0;
					if (!PortalEndsBuildable(candidate, ax, tracks, length, level, &portal_houses)) { rej_portal++; continue; }
					houses += portal_houses;

					/* The whole point of the station is to collect from this
					 * industry: reject plots that fall outside its catchment. */
					if (!SiteCoversIndustry(candidate, ax, tracks, length, ind_tile)) { rej_catchment++; continue; }
					rej_ok++;

					/* Prefer a plot that also covers other nearby enterprises:
					 * one shared station beats spawning duplicates for the next
					 * link in a production chain. Plots that bulldoze fewer
					 * houses win ties: the town rating is a real cost. */
					const uint hub = CountIndustriesInCatchment(candidate, ax, tracks, length);
					const bool better = !best.success || (hub > best_hub) ||
						(hub == best_hub && houses < best_houses) ||
						(hub == best_hub && houses == best_houses && r < best_r);
					if (better) {
						best.site = candidate;
						best.axis = ax;
						best.tracks = tracks;
						best.plat_len = length;
						best.success = true;
						best_hub = hub;
						best_houses = houses;
						best_r = r;
					}
				}
			}
		}
	}
	/* Publish the rejection breakdown for the caller's log line. */
	g_station_rej_notflat = rej_notflat;
	g_station_rej_blocked = rej_blocked;
	g_station_rej_portal = rej_portal;
	g_station_rej_catchment = rej_catchment;
	g_station_rej_ok = rej_ok;
	g_station_rej_ind = rej_ind;
	g_station_rej_water = rej_water;
	g_station_rej_station = rej_station;
	g_station_rej_considered = rej_considered;
	return best;
}

/** Both platform ends must have two buildable tiles for the portals, a
 *  signal-gap straight, and one more dry tile beyond, otherwise no corridor
 *  can approach along the axis.
 *  @param level Platform level; the portal tiles must sit on it, otherwise the
 *  rail cannot leave the platform. -1 disables the level check.
 *  @param houses_out Receives the number of houses/roads in the portal strip
 *  (they get bulldozed by the corridor builder). */
static bool PortalEndsBuildable(TileIndex site, Axis axis, uint tracks, uint len, int level, uint *houses_out)
{
	const int bx = (int)TileX(site);
	const int by = (int)TileY(site);
	uint houses = 0;
	for (uint t = 0; t < tracks; t++) {
		for (int k = 1; k <= 4; k++) {
			for (int side = -1; side <= 1; side += 2) {
				const int off = (side < 0) ? -k : (int)len - 1 + k;
				const int px = bx + ((axis == Axis::X) ? off : (int)t);
				const int py = by + ((axis == Axis::X) ? (int)t : off);
				if (px < 0 || py < 0) return false;
				const TileIndex pt = TileXY((uint)px, (uint)py);
				if (!IsValidTile(pt)) return false;
				if (IsSteepSlope(GetTileSlope(pt))) return false;
				/* The first two tiles off the platform (signal gap and the
				 * continuation tile) carry the platform's exit rail, so they
				 * must sit on the platform level. Further out the corridor
				 * takes over and may descend. */
				if (level >= 0 && k <= 2 && TileFlatLevel(pt) != level) return false;
				const TileType ptt = GetTileType(pt);
				/* Houses and roads in the approach strip are bulldozed by the
				 * corridor builder (it clears the tile before laying rail).
				 * Only water, industries and existing stations are fatal. */
				if (ptt == TileType::Industry || ptt == TileType::Water || ptt == TileType::Station) return false;
				if (ptt == TileType::House || ptt == TileType::Road) houses++;
			}
		}
	}
	if (houses_out != nullptr) *houses_out = houses;
	return true;
}

/** S-shaped crossover behind a station's front end, offset by one straight
 *  rail tile so signals can be placed between the platform and the junction.
 *  A train that ran through the arrival platform leaves on the other platform
 *  row, entering the next corridor leg. Arr/dep rows are the perp platform
 *  offsets (0 = row 0). */
static void BuildStationCrossovers(CompanyID company, TileIndex front_end, Axis axis, int dir, uint arr_row, uint dep_row, RailType rt, DoCommandFlags flags)
{
	/* The front platform tile on the arrival row (front_end is on row 0). */
	TileIndex front_arr = (axis == Axis::X) ? TileAddXY(front_end, 0, (int)arr_row) : TileAddXY(front_end, (int)arr_row, 0);

	bool perp_is_x = (axis == Axis::X);
	auto perp_shift = [&](TileIndex t, int delta) -> TileIndex {
		return perp_is_x ? TileAddXY(t, 0, delta) : TileAddXY(t, delta, 0);
	};

	const Track straight = (axis == Axis::X) ? Track::X : Track::Y;

	/* Signal gap: keep dir*1 on both rows as straight rail (no junction). */
	TileIndex gap_arr = PlatTile(front_arr, axis, dir);
	TileIndex gap_dep = perp_shift(gap_arr, (int)dep_row - (int)arr_row);
	UpdateSignalsInBuffer();
	Command<Commands::LandscapeClear>::Do(DoCommandFlags{DoCommandFlag::Execute}, gap_arr);
	Command<Commands::BuildRail>::Do(flags, gap_arr, rt, straight, true);
	UpdateSignalsInBuffer();
	Command<Commands::LandscapeClear>::Do(DoCommandFlags{DoCommandFlag::Execute}, gap_dep);
	Command<Commands::BuildRail>::Do(flags, gap_dep, rt, straight, true);
	UpdateSignalsInBuffer();

	/* P: two axis steps behind the platform (past the signal gap), arrival row.
	 * Q: same axis position, shifted perpendicularly onto the departure row.
	 * R: one more axis step further, on the departure row (straight portal). */
	TileIndex P = PlatTile(front_arr, axis, dir * 2);
	TileIndex Q = perp_shift(P, (int)dep_row - (int)arr_row);
	TileIndex R = PlatTile(Q, axis, dir);

	/* Turn 1: from the arrival row's straight into the cross tile.
	 * Determine the two sides of P that must be connected: p->front_arr and
	 * p->Q. From _exitdir_reaches_trackdirs: NE<->SE is Left, NE<->NW is
	 * Lower, SW<->SE is Upper, SW<->NW is Right. */
	const int in_dx = (int)TileX(front_arr) - (int)TileX(P); // NE(-1) or SW(+1)
	const int out_dy = (int)TileY(Q) - (int)TileY(P);       // NW(-1) or SE(+1)
	const int out_dx = (int)TileX(Q) - (int)TileX(P);
	const int in_dy = (int)TileY(front_arr) - (int)TileY(P);

	Track cross_bit;
	if (in_dx == -1) cross_bit = (out_dy == +1) ? Track::Left : Track::Lower;      // NE->SE or NE->NW
	else             cross_bit = (out_dy == +1) ? Track::Upper : Track::Right;     // SW->SE or SW->NW
	if (in_dx == 0) cross_bit = (out_dx == -1) ? Track::Upper : Track::Lower;      // NW->NE or NW->SW
	if (in_dy == 0) cross_bit = (out_dx == +1) ? Track::Right : Track::Left;       // SE->SW or SE->NE
	if (cross_bit == Track::X || cross_bit == Track::Y) {
		AIThoughtLog::GetInstance().LogStep(company.base(), "CROSS_FAIL",
			"bad geometry P=" + std::to_string(P.base()) + " Q=" + std::to_string(Q.base()) +
			" typeP=" + std::to_string((int)GetTileType(P)) + " typeQ=" + std::to_string((int)GetTileType(Q)));
		return;
	}
	/* Preserve the straight through-track on the active row so the 1-train loop
	 * is not severed, then add the crossover curve (a junction). */
	UpdateSignalsInBuffer();
	Command<Commands::LandscapeClear>::Do(DoCommandFlags{DoCommandFlag::Execute}, P);
	Command<Commands::BuildRail>::Do(flags, P, rt, straight, true);
	UpdateSignalsInBuffer();
	auto r1 = Command<Commands::BuildRail>::Do(flags, P, rt, cross_bit, true);
	UpdateSignalsInBuffer();
	if (!r1.Succeeded()) {
		AIThoughtLog::GetInstance().LogStep(company.base(), "CROSS_FAIL",
			"P build failed @" + std::to_string(P.base()) + " type=" + std::to_string((int)GetTileType(P)) +
			" owner=" + (IsTileType(P, TileType::House) || IsTileType(P, TileType::Industry) ? std::string("n/a") : std::to_string((int)GetTileOwner(P).base())));
	}

	/* Turn 2: merge back onto the straight portal track of the departure row.
	 * Sides of Q: entry from P is the perp side (NW/SE by perp sign), exit to R
	 * is the axis side (NE/SW by travel dir). */
	const int q_perp = (int)dep_row - (int)arr_row;
	const bool q_fwd = (dir > 0);
	Track merge_bit;
	if (q_perp == +1) merge_bit = q_fwd ? Track::Upper : Track::Left;   // SW<->SE / NE<->SE
	else              merge_bit = q_fwd ? Track::Right : Track::Lower;  // SW<->NW / NE<->NW

	if (merge_bit != Track::X && merge_bit != Track::Y) {
		UpdateSignalsInBuffer();
		Command<Commands::LandscapeClear>::Do(DoCommandFlags{DoCommandFlag::Execute}, Q);
		Command<Commands::BuildRail>::Do(flags, Q, rt, straight, true);
		UpdateSignalsInBuffer();
		auto r2 = Command<Commands::BuildRail>::Do(flags, Q, rt, merge_bit, true);
		UpdateSignalsInBuffer();
		if (!r2.Succeeded()) {
			AIThoughtLog::GetInstance().LogStep(company.base(), "CROSS_FAIL",
				"Q merge failed @" + std::to_string(Q.base()) + " type=" + std::to_string((int)GetTileType(Q)) +
				" owner=" + (IsTileType(Q, TileType::House) || IsTileType(Q, TileType::Industry) ? std::string("n/a") : std::to_string((int)GetTileOwner(Q).base())));
		}
	}
}

/**
 * Reuse an already built rail station near the industry instead of dropping a
 * second platform next to it. AdmiralAI does the same: it queries the station
 * manager for an existing station before building a new one.
 *
 * Among all candidates the BIGGEST station wins (more platforms, then longer
 * platform, then closest), so the player's double station beats an old 1x3 stub.
 */
static StationSiteResult FindExistingRailStation(CompanyID company, TileIndex ind_tile, int radius)
{
	StationSiteResult best;
	int best_tracks = -1;
	uint best_len = 0;
	uint best_dist = UINT_MAX;

	for (const Station *st : Station::Iterate()) {
		if (st->owner != company) continue;
		if (!st->facilities.Test(StationFacility::Train)) continue;

		const TileArea ta = st->GetTileArea(StationType::Rail);
		if (ta.w == 0 || ta.h == 0) continue;

		const TileIndex centre = TileXY(TileX(ta.tile) + ta.w / 2, TileY(ta.tile) + ta.h / 2);
		const uint dist = DistanceManhattan(ind_tile, centre);
		if (dist > (uint)radius) continue;

		StationSiteResult cand;
		cand.axis = (ta.w >= ta.h) ? Axis::X : Axis::Y;
		cand.plat_len = (cand.axis == Axis::X) ? ta.w : ta.h;
		cand.tracks = (cand.axis == Axis::X) ? ta.h : ta.w;
		cand.site = ta.tile;
		if (cand.plat_len < 3) continue;
		/* Single-track stations are what this builder creates now, so reuse
		 * them instead of dropping a duplicate platform beside them. */
		if (cand.tracks < 1) continue;

		/* Never reuse a station that cannot reach the industry it must serve. */
		if (!SiteCoversTile(cand.site, cand.axis, cand.tracks, cand.plat_len, ind_tile)) continue;

		cand.existing = true;
		cand.success = true;

		/* An existing station glued to an industry/town is a dead end for the loop. */
		if (!PortalEndsBuildable(cand.site, cand.axis, cand.tracks, cand.plat_len, -1, nullptr)) continue;

		const int cand_tracks = (int)cand.tracks;
		/* Prefer a station that already acts as a hub (covers more enterprises),
		 * so chains can share one node instead of spawning parallel platforms. */
		const uint cand_hub = CountIndustriesInCatchment(cand.site, cand.axis, cand.tracks, cand.plat_len);
		const uint best_hub = (best_tracks < 0) ? 0 : CountIndustriesInCatchment(best.site, best.axis, best.tracks, best.plat_len);
		const bool better = (cand_tracks > best_tracks) ||
			(cand_tracks == best_tracks && cand_hub > best_hub) ||
			(cand_tracks == best_tracks && cand_hub == best_hub && cand.plat_len > best_len) ||
			(cand_tracks == best_tracks && cand_hub == best_hub && cand.plat_len == best_len && dist < best_dist);
		if (better) {
			best = cand;
			best_tracks = cand_tracks;
			best_len = cand.plat_len;
			best_dist = dist;
		}
	}

	if (best_tracks < 0) return StationSiteResult{};
	return best;
}

/* ----------------------------------------------------------------------------
 * 4. ROUTE BUILDER ENGINE (AdmiralAI RailRouteBuilder equivalent)
 * ---------------------------------------------------------------------------- */

static bool NeuralBuilderPairBuiltQuery(uint32_t a, uint32_t b)
{
	return NeuralBuilder::GetInstance().IsPairBuilt(a, b);
}

NeuralBuilder &NeuralBuilder::GetInstance()
{
	static NeuralBuilder instance;
	static bool query_registered = false;
	if (!query_registered) {
		query_registered = true;
		NeuralBridge::GetInstance().SetBuiltPairQuery(NeuralBuilderPairBuiltQuery);
	}
	return instance;
}

bool NeuralBuilder::IsPairBuilt(uint32_t a, uint32_t b) const
{
	const uint32_t lo = std::min(a, b);
	const uint32_t hi = std::max(a, b);
	return this->built_pairs.count({lo, hi}) != 0;
}

bool NeuralBuilder::HasHubStation(CompanyID company, TileIndex tile, uint radius) const
{
	for (const Station *st : Station::Iterate()) {
		if (st->owner != company) continue;
		if (!st->facilities.Test(StationFacility::Train)) continue;
		if (DistanceManhattan(st->xy, tile) <= radius) return true;
	}
	return false;
}

/** Town ids and industry ids share the same numbering space, so passenger
 * pairs are tagged with the high bit to keep them out of the freight keys. */
static inline uint32_t PairKeyId(uint32_t id, bool passenger)
{
	return passenger ? (id | 0x80000000u) : id;
}

bool NeuralBuilder::ExecuteDecision(const NeuralDecision &decision)
{
	{
		std::string who = "unknown";
		/* remote/local source not carried in struct; infer from reasoning heuristics is unreliable,
		 * but we log full payload so analyst can see brain intent. */
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "DECISION",
			"action=" + decision.action +
			" origin=" + std::to_string(decision.origin_id) +
			" dest=" + std::to_string(decision.dest_id) +
			" budget=" + std::to_string((long long)decision.allocated_budget) +
			" valid=" + std::to_string(decision.valid ? 1 : 0) +
			" | reason=" + decision.reasoning);
	}
	AIThoughtLog::GetInstance().LogStep(decision.company.base(), "EXEC",
		decision.action + " (" + std::to_string(decision.origin_id) + "->" + std::to_string(decision.dest_id) + ")");

	if (!decision.valid || (decision.action != "BUILD_FREIGHT" && decision.action != "BUILD_PASSENGER")) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "EXEC_REJECT",
			"valid=" + std::to_string(decision.valid ? 1 : 0) + " action=" + decision.action);
		return false;
	}
	if (!Company::IsValidID(decision.company)) return false;

	// Anti-reentrancy guard
	if (this->pending.active) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "HOLD", "Pipeline busy, skipping tick.");
		return false;
	}

	// Anti-spam guard: one route per pair (passenger pairs tagged separately)
	for (const auto &rf : StrategicPlanner::GetInstance().GetRecentFailures()) {
		if (rf.origin_id == decision.origin_id && rf.dest_id == decision.dest_id) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "HOLD",
				"Pair blacklisted: " + rf.reason);
			return false;
		}
	}
	const bool is_pax = (decision.action == "BUILD_PASSENGER");
	uint32_t p_lo = std::min(PairKeyId(decision.origin_id, is_pax), PairKeyId(decision.dest_id, is_pax));
	uint32_t p_hi = std::max(PairKeyId(decision.origin_id, is_pax), PairKeyId(decision.dest_id, is_pax));
	if (this->built_pairs.count({p_lo, p_hi}) != 0) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "HOLD", "Pair already built.");
		return false;
	}
	{
		auto it = this->budget_reject_cooldown.find({p_lo, p_hi});
		if (it != this->budget_reject_cooldown.end()) {
			const uint32_t age = TimerGameTick::counter - it->second;
			if (age < 3000) {
				AIThoughtLog::GetInstance().LogStep(decision.company.base(), "HOLD",
					"Budget cooldown (" + std::to_string(3000 - age) + " ticks left).");
				return false;
			}
			this->budget_reject_cooldown.erase(it);
		}
	}

	TileIndex tile_a = INVALID_TILE;
	TileIndex tile_b = INVALID_TILE;

	if (decision.action == "BUILD_PASSENGER") {
		Town *town_a = Town::GetIfValid(decision.origin_id);
		Town *town_b = Town::GetIfValid(decision.dest_id);
		if (town_a == nullptr || town_b == nullptr) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "EXEC_REJECT",
				"town missing: a=" + std::to_string(town_a ? 1 : 0) + " b=" + std::to_string(town_b ? 1 : 0));
			return false;
		}
		tile_a = town_a->xy;
		tile_b = town_b->xy;
	} else {
		Industry *ind_a = Industry::GetIfValid(decision.origin_id);
		Industry *ind_b = Industry::GetIfValid(decision.dest_id);
		if (ind_a == nullptr || ind_b == nullptr) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "EXEC_REJECT",
				"industry missing: a=" + std::to_string(ind_a ? 1 : 0) + " b=" + std::to_string(ind_b ? 1 : 0));
			return false;
		}
		tile_a = ind_a->location.tile;
		tile_b = ind_b->location.tile;
	}

	Company *c = Company::Get(decision.company);
	AutoRestoreBackup cur_company(_current_company, decision.company);

	/* With infinite money the budget gates are meaningless: skip them entirely so
	 * the AI keeps expanding instead of holding for "an affordable pair". */
	const bool infinite_money = _settings_game.difficulty.infinite_money;

	// Select best available railtype for freight
	RailType target_rt = RailType::RAILTYPE_RAIL;
	for (const Engine *e : Engine::IterateType(VehicleType::Train)) {
		if (!IsEngineBuildable(e->index, VehicleType::Train, decision.company)) continue;
		const auto &rvi = e->VehInfo<RailVehicleInfo>();
		if (rvi.railveh_type == RailVehicleType::Wagon) continue;
		if (rvi.railtypes.Any()) {
			target_rt = rvi.railtypes.GetNthSetBit(0).value();
			break;
		}
	}

	/* Check the rolling stock BEFORE building anything. A line whose cargo has
	 * no wagon at all (e.g. a factory that only produces livestock in a set
	 * without a livestock van) used to be built completely and only then die
	 * with "No compatible wagon" � hours of track for nothing. */
	{
		CargoType want_cargo = INVALID_CARGO;
		if (decision.action == "BUILD_PASSENGER") {
			want_cargo = GetCargoTypeByLabel(CT_PASSENGERS);
		} else if (Industry *ind = Industry::GetIfValid(decision.origin_id)) {
			for (const auto &p : ind->produced) {
				if (p.cargo != INVALID_CARGO) { want_cargo = p.cargo; break; }
			}
		}
		bool has_loco = false, has_wagon = false;
		for (const Engine *e : Engine::IterateType(VehicleType::Train)) {
			if (!IsEngineBuildable(e->index, VehicleType::Train, decision.company)) continue;
			const auto &rvi = e->VehInfo<RailVehicleInfo>();
			if (!rvi.railtypes.Test(target_rt)) continue;
			if (rvi.railveh_type != RailVehicleType::Wagon) { has_loco = true; continue; }
			/* A passenger coach has NO cargo capacity (passengers travel by a
			 * separate mechanism), so CanCarryCargo() is false for it and its
			 * refit mask stays empty. The cargo label is what the vehicle
			 * really transports, so judge it by that. */
			const CargoType default_cargo = e->GetDefaultCargoType();
			const CargoType label_cargo = GetCargoTypeByLabel(VehicleCargoLabel(e));
			const bool carries_wanted = (want_cargo != INVALID_CARGO) &&
				(default_cargo == want_cargo || label_cargo == want_cargo ||
					GetUnionOfArticulatedRefitMasks(e->index, true).Test(want_cargo));
			if (want_cargo == INVALID_CARGO) {
				if (e->CanCarryCargo()) has_wagon = true;
			} else if (carries_wanted) {
				has_wagon = true;
			}
		}
		if (!has_loco || !has_wagon) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "EXEC_REJECT",
				"no rolling stock for cargo " + std::to_string((int)want_cargo) +
				" (loco=" + std::to_string(has_loco ? 1 : 0) +
				" wagon=" + std::to_string(has_wagon ? 1 : 0) + "); line not built");
			StrategicPlanner::GetInstance().RecordFailedRoute(decision.origin_id, decision.dest_id,
				"no rolling stock for this cargo");
			return false;
		}
	}

	/* Check the rolling stock BEFORE building anything. A line whose cargo has
	 * no wagon at all (e.g. a factory that only produces livestock in a set
	 * without a livestock van) used to be built completely and only then die
	 * with "No compatible wagon" � hours of track for nothing. */
	{
		CargoType want_cargo = INVALID_CARGO;
		if (decision.action == "BUILD_PASSENGER") {
			want_cargo = GetCargoTypeByLabel(CT_PASSENGERS);
		} else if (Industry *ind = Industry::GetIfValid(decision.origin_id)) {
			for (const auto &p : ind->produced) {
				if (p.cargo != INVALID_CARGO) { want_cargo = p.cargo; break; }
			}
		}
		bool has_loco = false, has_wagon = false;
		for (const Engine *e : Engine::IterateType(VehicleType::Train)) {
			if (!IsEngineBuildable(e->index, VehicleType::Train, decision.company)) continue;
			const auto &rvi = e->VehInfo<RailVehicleInfo>();
			if (!rvi.railtypes.Test(target_rt)) continue;
			if (rvi.railveh_type != RailVehicleType::Wagon) { has_loco = true; continue; }
			/* A passenger coach has NO cargo capacity (passengers travel by a
			 * separate mechanism), so CanCarryCargo() is false for it and its
			 * refit mask stays empty. The cargo label is what the vehicle
			 * really transports, so judge it by that. */
			const CargoType default_cargo = e->GetDefaultCargoType();
			const CargoType label_cargo = GetCargoTypeByLabel(VehicleCargoLabel(e));
			const bool carries_wanted = (want_cargo != INVALID_CARGO) &&
				(default_cargo == want_cargo || label_cargo == want_cargo ||
					GetUnionOfArticulatedRefitMasks(e->index, true).Test(want_cargo));
			if (want_cargo == INVALID_CARGO) {
				if (e->CanCarryCargo()) has_wagon = true;
			} else if (carries_wanted) {
				has_wagon = true;
			}
		}
		if (!has_loco || !has_wagon) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "EXEC_REJECT",
				"no rolling stock for cargo " + std::to_string((int)want_cargo) +
				" (loco=" + std::to_string(has_loco ? 1 : 0) +
				" wagon=" + std::to_string(has_wagon ? 1 : 0) + "); line not built");
			StrategicPlanner::GetInstance().RecordFailedRoute(decision.origin_id, decision.dest_id,
				"no rolling stock for this cargo");
			return false;
		}
	}

	// Budget check (minimum $80,000)
	if (!infinite_money && c->money < 80000) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "HOLD", "Insufficient funds.");
		return false;
	}

	// Determine corridor vector to align stations
	int dx_ab = (int)TileX(tile_b) - (int)TileX(tile_a);
	int dy_ab = (int)TileY(tile_b) - (int)TileY(tile_a);
	Axis pref_axis = (std::abs(dx_ab) >= std::abs(dy_ab)) ? Axis::X : Axis::Y;

	/* Two platforms by default: throughput (parallel load/unload, hub nodes)
	 * needs tracks, not just length. Crossovers are wired below so the second
	 * row is reachable. Fall back to 1 track when no 2-track plot fits. */
	/* Train length must follow the haul, not a fixed 3-tile stub: on a 200+
	 * tile run two wagons earn less than the maintenance they burn. */
	const uint route_dist = DistanceManhattan(tile_a, tile_b);
	uint want_len = std::clamp<uint>(decision.platform_length, 3, 5);
	if (route_dist > 150) want_len = 5;
	else if (route_dist > 90) want_len = std::max<uint>(want_len, 4);
	AIThoughtLog::GetInstance().LogStep(decision.company.base(), "CAPACITY",
		"dist=" + std::to_string(route_dist) + " platform_len=" + std::to_string(want_len));

	/* Early budget pre-check (lower-bound): skip only clearly unaffordable pairs.
	 * Real check uses actual A* tile counts later; if build runs out of cash, tile
	 * BUILD_FAIL triggers rollback (no torn loop), so this gate must not be too strict. */
	{
		Company *c = Company::Get(decision.company);
		const int64_t min_tiles = (int64_t)route_dist * 2;
		const int64_t min_est = min_tiles * 260 + 80000;
		if (!infinite_money && c->money.base() < min_est) {
			auto loan_flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
			Command<Commands::IncreaseLoan>::Do(loan_flags, LoanCommand::Max, 0);
		}
		if (!infinite_money && Company::Get(decision.company)->money.base() < min_est) {
			this->budget_reject_cooldown[{p_lo, p_hi}] = TimerGameTick::counter;
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "BUDGET_REJECT",
				"pre-check dist=" + std::to_string(route_dist) +
				" min_est=" + std::to_string((int)min_est) +
				" money=" + std::to_string((int)Company::Get(decision.company)->money.base()) +
				" | transient, cooldown set");
			return false;
		}
	}

	/* Plots that turned out to be unusable (a house that may not be
	 * demolished, a slope the station command refuses) are remembered so the
	 * next attempt looks for a different plot instead of failing the whole
	 * line again and again. */
	std::set<uint32_t> rejected_sites;
	auto find_site = [&](TileIndex tile, bool exclude_rejected) {
		auto try_build = [&](TileIndex t) {
			StationSiteResult r;
			for (uint tracks : {2u, 1u}) {
				for (uint len = want_len; len >= 3; len--) {
					r = FindStationSiteNearIndustry(t, pref_axis, tracks, len);
					if (!r.success) continue;
					if (exclude_rejected && rejected_sites.count(r.site.base()) != 0) continue;
					return r;
				}
			}
			return StationSiteResult{};
		};
		/* A NEW plot first: the network grows next to the hub it already
		 * serves. An existing station is only used when no new plot fits -
		 * approaching an existing one means running into its throat, and the
		 * train stops there. */
		StationSiteResult s = try_build(tile);
		if (s.success) return s;
		s = FindExistingRailStation(decision.company, tile, 16);
		if (s.success) return s;
		/* Wider fallback: reuse a nearby hub/station in larger radius. */
		s = FindExistingRailStation(decision.company, tile, 40);
		if (s.success) return s;
		return StationSiteResult{};
	};
	StationSiteResult site_a = find_site(tile_a, false);
	StationSiteResult site_b = find_site(tile_b, false);

	if (!site_a.success || !site_b.success) {
		/* The breakdown comes from the LAST search (site_b). Run the failing side
		 * again so the numbers describe the side that actually failed. */
		const bool a_failed = !site_a.success;
		if (a_failed) {
			find_site(tile_a, false);
		}
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "REJECT",
			"No station site found. a_ok=" + std::to_string(site_a.success ? 1 : 0) +
			" b_ok=" + std::to_string(site_b.success ? 1 : 0) +
			" tile_a=" + std::to_string(tile_a.base()) +
			" tile_b=" + std::to_string(tile_b.base()) +
			" dist=" + std::to_string(route_dist) +
			" len=" + std::to_string(want_len) +
			" pax=" + std::to_string(is_pax ? 1 : 0) +
			" | rejected: notflat=" + std::to_string(g_station_rej_notflat) +
			" blocked=" + std::to_string(g_station_rej_blocked) +
			" portal=" + std::to_string(g_station_rej_portal) +
			" catchment=" + std::to_string(g_station_rej_catchment) +
			" ok=" + std::to_string(g_station_rej_ok) +
			" | ind=" + std::to_string(g_station_rej_ind) +
			" water=" + std::to_string(g_station_rej_water) +
			" station=" + std::to_string(g_station_rej_station) +
			" considered=" + std::to_string(g_station_rej_considered) +
			" | around_a:\n" + TerrainNeighbourhood(tile_a, 6));
		StrategicPlanner::GetInstance().RecordFailedRoute(decision.origin_id, decision.dest_id,
			"no free station plot near origin/destination");
		return false;
	}

	/* Both industries must not collapse onto the same existing station. */
	if (site_a.existing && site_b.existing && site_a.site == site_b.site) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "REJECT", "Both industries resolved to the same station.");
		StrategicPlanner::GetInstance().RecordFailedRoute(decision.origin_id, decision.dest_id,
			"origin and destination map to the same station");
		return false;
	}

	uint a_len = site_a.plat_len;
	uint b_len = site_b.plat_len;

	/* Stations are created only after the corridor is proven to exist (PLAN_OK
	 * branch below). Building them first burned three stations worth of cash on
	 * corridors A* then refused, leaving the company under 80000 and idle. */

	// Determine approach/exit vectors based on geometry between stations
	// Station A: platform occupies site_a.site to site_a.site + (a_len-1) along axis
	int dir_a = (site_a.axis == Axis::X)
		? ((TileX(site_b.site) >= TileX(site_a.site)) ? 1 : -1)
		: ((TileY(site_b.site) >= TileY(site_a.site)) ? 1 : -1);

	int dir_b = (site_b.axis == Axis::X)
		? ((TileX(site_a.site) >= TileX(site_b.site)) ? 1 : -1)
		: ((TileY(site_a.site) >= TileY(site_b.site)) ? 1 : -1);

	// Invariant: Front end = faces target (dir), Rear end = faces away (-dir)
	// Both stations are completely symmetric:
	// front = platform end in target direction (dir)
	// rear  = platform end in opposite direction (-dir)
	auto plat_tile = [](TileIndex site, Axis ax, int offset) -> TileIndex {
		return PlatTile(site, ax, offset);
	};

	TileIndex a_front = (dir_a > 0) ? plat_tile(site_a.site, site_a.axis, a_len - 1) : site_a.site;
	TileIndex a_rear  = (dir_a > 0) ? site_a.site : plat_tile(site_a.site, site_a.axis, a_len - 1);

	TileIndex b_front = (dir_b > 0) ? plat_tile(site_b.site, site_b.axis, b_len - 1) : site_b.site;
	TileIndex b_rear  = (dir_b > 0) ? site_b.site : plat_tile(site_b.site, site_b.axis, b_len - 1);

	/* 2-track stations (throughput/hub-ready): both platforms built and joined
	 * by front-end crossovers so row 1 is reachable. The active 1-train loop
	 * stays on row 0 (proven topology) � row 1 is capacity for a second consist
	 * / parallel load-unload, wired in without risking the current ring. */
	const uint row_out = 0;
	const uint row_in  = 0;

	auto portal_tile = [](TileIndex p_end, Axis ax, int along, uint row) -> TileIndex {
		TileIndex t = PlatTile(p_end, ax, along);
		return (ax == Axis::X) ? TileAddXY(t, 0, (int)row) : TileAddXY(t, (int)row, 0);
	};
	/* Signal gap at dir*1 (straight, room for signals), cont at dir*2, portal at dir*3. */
	TileIndex a_exit_gap     = portal_tile(a_front, site_a.axis,  dir_a,     row_out);
	TileIndex a_exit_cont    = portal_tile(a_front, site_a.axis,  dir_a * 2, row_out);
	TileIndex a_exit_portal  = portal_tile(a_front, site_a.axis,  dir_a * 3, row_out);
	TileIndex b_entry_gap    = portal_tile(b_rear,  site_b.axis, -dir_b,     row_out);
	TileIndex b_entry_cont   = portal_tile(b_rear,  site_b.axis, -dir_b * 2, row_out);
	TileIndex b_entry_portal = portal_tile(b_rear,  site_b.axis, -dir_b * 3, row_out);

	TileIndex b_exit_gap     = portal_tile(b_front, site_b.axis,  dir_b,     row_in);
	TileIndex b_exit_cont    = portal_tile(b_front, site_b.axis,  dir_b * 2, row_in);
	TileIndex b_exit_portal  = portal_tile(b_front, site_b.axis,  dir_b * 3, row_in);
	TileIndex a_entry_gap    = portal_tile(a_rear,  site_a.axis, -dir_a,     row_in);
	TileIndex a_entry_cont   = portal_tile(a_rear,  site_a.axis, -dir_a * 2, row_in);
	TileIndex a_entry_portal = portal_tile(a_rear,  site_a.axis, -dir_a * 3, row_in);

	// Lay the immediate portal tracks along the platform axis
	auto flags_rail = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
	Track track_a = (site_a.axis == Axis::X) ? Track::X : Track::Y;
	Track track_b = (site_b.axis == Axis::X) ? Track::X : Track::Y;

	auto prep_portals = [&](std::initializer_list<TileIndex> tiles, Track tr, CompanyID co) {
		for (TileIndex t : tiles) {
			if (!IsTileFlat(t) && !ReshapeSlopeForRail(t, tr)) {
				AIThoughtLog::GetInstance().LogStep(co.base(), "SLOPE_FAIL",
					"portal @" + std::to_string(t.base()) + " slope=" + std::to_string((int)GetTileSlope(t)));
			}
		}
	};
	prep_portals({a_exit_gap, a_exit_cont, a_exit_portal, a_entry_gap, a_entry_cont, a_entry_portal}, track_a, decision.company);
	prep_portals({b_exit_gap, b_exit_cont, b_exit_portal, b_entry_gap, b_entry_cont, b_entry_portal}, track_b, decision.company);

	for (TileIndex t : {a_exit_gap, a_exit_cont, a_exit_portal, a_entry_gap, a_entry_cont, a_entry_portal}) {
		UpdateSignalsInBuffer();
		Command<Commands::BuildRail>::Do(flags_rail, t, target_rt, track_a, true);
		UpdateSignalsInBuffer();
	}
	for (TileIndex t : {b_exit_gap, b_exit_cont, b_exit_portal, b_entry_gap, b_entry_cont, b_entry_portal}) {
		UpdateSignalsInBuffer();
		Command<Commands::BuildRail>::Do(flags_rail, t, target_rt, track_b, true);
		UpdateSignalsInBuffer();
	}
	UpdateSignalsInBuffer();

	auto cleanup_portals = [&]() {
		auto clear_rail = [&](TileIndex t) {
			if (!IsValidTile(t)) return;
			if (GetTileType(t) == TileType::Railway && IsPlainRailTile(t)) {
				UpdateSignalsInBuffer();
				Command<Commands::LandscapeClear>::Do(flags_rail, t);
			}
		};
		for (TileIndex t : {a_exit_gap, a_exit_cont, a_exit_portal, a_entry_gap, a_entry_cont, a_entry_portal,
		                    b_exit_gap, b_exit_cont, b_exit_portal, b_entry_gap, b_entry_cont, b_entry_portal}) {
			clear_rail(t);
		}
		UpdateSignalsInBuffer();
	};

	// Ignored tiles: block station surrounds so pathfinder doesn't cross over
	std::unordered_set<uint32_t> ignored;
	for (uint i = 0; i < a_len; i++) {
		for (uint t = 0; t < site_a.tracks; t++) {
			ignored.insert(PlatTile(PlatTile(site_a.site, site_a.axis, i),
				(site_a.axis == Axis::X) ? Axis::Y : Axis::X, t).base());
		}
	}
	for (uint i = 0; i < b_len; i++) {
		for (uint t = 0; t < site_b.tracks; t++) {
			ignored.insert(PlatTile(PlatTile(site_b.site, site_b.axis, i),
				(site_b.axis == Axis::X) ? Axis::Y : Axis::X, t).base());
		}
	}

	/* The throat connector tiles (gap/cont) already carry the platform-axis rail.
	 * A corridor that wanders over them would lay a perpendicular straight on top
	 * of that rail — a diamond crossing that tears the ring. They are not path
	 * endpoints (only the four *portal* tiles are), so block them explicitly.
	 * All rows are blocked: the 2-track throat lays a merge curve on the side
	 * rows, which is just as incompatible with a crossing corridor.
	 * EXCEPTION: none. The throat of an EXISTING hub station carries the rail
	 * of the line that built it; a new corridor running over it lays a second
	 * piece on that rail and the train stops dead in the throat (the twelve
	 * "line_end_no_track" reversals). The network grows by building a NEW
	 * station next to the hub, never by crossing it. */
	if (!site_a.existing) {
		for (TileIndex end : {a_front, a_rear}) {
			for (uint r = 0; r < site_a.tracks; r++) {
				ignored.insert(portal_tile(end, site_a.axis, 1, r).base());
				ignored.insert(portal_tile(end, site_a.axis, 2, r).base());
				ignored.insert(portal_tile(end, site_a.axis, -1, r).base());
				ignored.insert(portal_tile(end, site_a.axis, -2, r).base());
			}
		}
	}
	if (!site_b.existing) {
		for (TileIndex end : {b_front, b_rear}) {
			for (uint r = 0; r < site_b.tracks; r++) {
				ignored.insert(portal_tile(end, site_b.axis, 1, r).base());
				ignored.insert(portal_tile(end, site_b.axis, 2, r).base());
				ignored.insert(portal_tile(end, site_b.axis, -1, r).base());
				ignored.insert(portal_tile(end, site_b.axis, -2, r).base());
			}
		}
	}

	// Path 1: Outbound corridor (A exit row_out -> B entry row_out)
	/* Search in a band around the direct line first: it is orders of magnitude
	 * cheaper than a full map search. Widen the band and finally drop the
	 * limit only if that fails. */
	std::vector<TileIndex> outbound;
	bool out_ok = FindDirectionalRailPath(
		a_exit_portal, a_exit_cont,
		b_entry_portal, b_entry_cont,
		target_rt, ignored, true, outbound, 40);
	if (!out_ok) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_WIDEN",
			"Outbound not found in a 40 tile band; widening to 120.");
		out_ok = FindDirectionalRailPath(
			a_exit_portal, a_exit_cont,
			b_entry_portal, b_entry_cont,
			target_rt, ignored, true, outbound, 120);
	}
	if (!out_ok) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_RELAX",
			"Clean outbound corridor not found; allowing town/road demolition.");
		out_ok = FindDirectionalRailPath(
			a_exit_portal, a_exit_cont,
			b_entry_portal, b_entry_cont,
			target_rt, ignored, false, outbound, 0);
	}

	if (!out_ok) {
		auto td = [](TileIndex t) {
			if (t == INVALID_TILE) return std::string("INVALID");
			return std::to_string(t.base()) + "(" + std::to_string((int)TileX(t)) + "," + std::to_string((int)TileY(t)) + ")";
		};
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_FAIL",
			"Outbound not found. start=" + td(a_exit_portal) +
			" prev=" + td(a_exit_cont) +
			" goal=" + td(b_entry_portal) +
			" goal_next=" + td(b_entry_cont) +
			" stuck=" + td(g_pf_stuck) +
			" dist=" + std::to_string(g_pf_best_dist) +
			" nodes=" + std::to_string(g_pf_explored) +
			" rej=" + PfRejectionSummary() +
			" bridge_fail=" + std::to_string(g_pf_bridge_fail) +
			" starttype=" + std::to_string((int)GetTileType(a_exit_portal)) +
			" startslope=" + std::to_string((int)GetTileSlope(a_exit_portal)) +
			" avoid_civil=1" +
			(g_pf_start_block.empty() ? "" : " block=" + g_pf_start_block));
		/* Nothing was built yet: no stations, no corridor rails. Money stays in the
		 * bank. Remove pre-laid portal rails to avoid orphan artifacts. */
		cleanup_portals();
		StrategicPlanner::GetInstance().RecordFailedRoute(decision.origin_id, decision.dest_id,
			"no rail corridor through terrain (A* exhausted)");
		return false;
	}

	// Add outbound path tiles to ignore list so inbound path doesn't collide
	for (TileIndex t : outbound) ignored.insert(t.base());

	// Path 2: Inbound return corridor (B exit -> A entry)
	std::vector<TileIndex> inbound;
	bool in_ok = FindDirectionalRailPath(
		b_exit_portal, b_exit_cont,
		a_entry_portal, a_entry_cont,
		target_rt, ignored, true, inbound, 40);
	if (!in_ok) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_WIDEN",
			"Inbound not found in a 40 tile band; widening to 120.");
		in_ok = FindDirectionalRailPath(
			b_exit_portal, b_exit_cont,
			a_entry_portal, a_entry_cont,
			target_rt, ignored, true, inbound, 120);
	}
	if (!in_ok) {
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_RELAX",
			"Clean inbound corridor not found; allowing town/road demolition.");
		in_ok = FindDirectionalRailPath(
			b_exit_portal, b_exit_cont,
			a_entry_portal, a_entry_cont,
			target_rt, ignored, false, inbound, 0);
	}

	if (!in_ok) {
		auto td = [](TileIndex t) {
			if (t == INVALID_TILE) return std::string("INVALID");
			return std::to_string(t.base()) + "(" + std::to_string((int)TileX(t)) + "," + std::to_string((int)TileY(t)) + ")";
		};
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_FAIL",
			"Inbound path not found. start=" + td(b_exit_portal) +
			" prev=" + td(b_exit_cont) +
			" goal=" + td(a_entry_portal) +
			" goal_next=" + td(a_entry_cont) +
			" stuck=" + td(g_pf_stuck) +
			" dist=" + std::to_string(g_pf_best_dist) +
			" nodes=" + std::to_string(g_pf_explored) +
			" rej=" + PfRejectionSummary() +
			" starttype=" + std::to_string((int)GetTileType(b_exit_portal)) +
			" startslope=" + std::to_string((int)GetTileSlope(b_exit_portal)) +
			" avoid_civil=1" +
			(g_pf_start_block.empty() ? "" : " block=" + g_pf_start_block));
		cleanup_portals();
		StrategicPlanner::GetInstance().RecordFailedRoute(decision.origin_id, decision.dest_id,
			"inbound corridor not found");
		return false;
	}

	/* The two halves of the ring must never share a tile. A shared tile means
	 * one side runs across the other: either a diamond crossing at build
	 * time or a ring that is short-circuited. The portals are the only
	 * tiles the two sides may share. */
	{
		std::unordered_set<uint32_t> out_set;
		for (TileIndex t : outbound) out_set.insert(t.base());
		std::string shared;
		int shared_count = 0;
		for (TileIndex t : inbound) {
			if (out_set.count(t.base()) == 0) continue;
			/* Portals of the two stations are shared by design. */
			if (t == a_exit_portal || t == a_entry_portal ||
					t == b_entry_portal || t == b_exit_portal) continue;
			shared_count++;
			if (shared.size() < 200) {
				shared += std::to_string(t.base()) + "(" + std::to_string((int)TileX(t)) + "," + std::to_string((int)TileY(t)) + ") ";
			}
		}
		if (shared_count > 0) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_CROSS",
				"outbound and inbound share " + std::to_string(shared_count) +
				" tiles | " + shared);
		}
	}

	/* ====================== PREFLIGHT ======================
	 * Полный расчёт маршрута ДО первой команды постройки.
	 *
	 * Первая линия занимает карту: рельсы, станции, мосты, депо. Маршрут,
	 * который нельзя довести до конца, должен отклоняться ЗДЕСЬ — не
	 * после того, как половина коридора уже уложена и в сети остался
	 * мусор. Проверяем всё, что может помешать построению:
	 *   1) каждый тайл коридора свободен (чужие рельсы/станции/мосты);
	 *   2) каждый прыжок через воду реально перекрывается мостом;
	 *   3) денег хватает на фактическое число тайлов + станции + депо;
	 *   4) площадки станций не заняты постройками. */
	{
		std::string why;
		uint blockers = 0;
		uint bridge_problems = 0;

		auto own_portal = [&](TileIndex t) {
			return t == a_exit_portal || t == a_entry_portal ||
			       t == b_entry_portal || t == b_exit_portal ||
			       t == a_exit_cont  || t == a_entry_cont  ||
			       t == b_entry_cont  || t == b_exit_cont;
		};
		/* The throat of an EXISTING hub station carries the rail of the line
		 * that built it: a corridor may not run over it, so the hub is not a
		 * usable endpoint for a new line. */
		auto hub_throat = [&](TileIndex t) {
			auto near = [&](TileIndex end, Axis axis, uint tracks) {
				for (uint r = 0; r < tracks; r++) {
					for (int k = -2; k <= 2; k++) {
						if (k == 0) continue;
						if (portal_tile(end, axis, k, r) == t) return true;
					}
				}
				return false;
			};
			if (site_a.existing && (near(a_front, site_a.axis, site_a.tracks) || near(a_rear, site_a.axis, site_a.tracks))) return true;
			if (site_b.existing && (near(b_front, site_b.axis, site_b.tracks) || near(b_rear, site_b.axis, site_b.tracks))) return true;
			return false;
		};
		auto occupied_by_other = [&](TileIndex t) -> bool {
			const TileType tt = GetTileType(t);
			if (tt == TileType::Station) return true;
			if (tt == TileType::TunnelBridge) return true;
			if (IsRailDepotTile(t)) return true;
			if (tt == TileType::Railway && IsPlainRailTile(t)) return true;
			return false;
		};
		/* A house we cannot demolish blocks the corridor for good:
		 * STR_ERROR_BUILDING_MUST_BE_DEMOLISHED. Protected houses (and houses
		 * of a town we are not allowed to spoil) can never be removed.
		 * NOTE: never ask for the owner of a house tile - GetTileOwner()
		 * asserts on TileType::House, a house belongs to its town. */
		auto house_blocks = [&](TileIndex t) -> bool {
			if (GetTileType(t) != TileType::House) return false;
			return !CanDeleteHouse(t);
		};

		for (const std::vector<TileIndex> *vec : { &outbound, &inbound }) {
			for (TileIndex t : *vec) {
				if (own_portal(t)) continue;
				if (house_blocks(t)) {
					blockers++;
					if (why.empty()) {
						why = "house @" + std::to_string(t.base()) + " cannot be demolished";
					}
					continue;
				}
				if (!occupied_by_other(t)) continue;
				blockers++;
				if (why.empty()) {
					why = "corridor tile @" + std::to_string(t.base()) + "(" +
					      std::to_string((int)TileX(t)) + "," + std::to_string((int)TileY(t)) + ") is occupied";
				}
			}
		}

		/* Every water jump must be bridgeable: the engine refuses a span that
		 * crosses an existing bridge or whose ramp cannot stand on the shore.
		 * Ask the engine with a query run instead of finding out half a
		 * corridor later. */
		auto check_bridges = [&](const std::vector<TileIndex> &path) {
			for (size_t k = 0; k + 1 < path.size(); k++) {
				const TileIndex cur = path[k], nxt = path[k + 1];
				const int dist = (int)DistanceManhattan(cur, nxt);
				if (dist <= 1) continue;
				const uint span = (uint)dist - 1;
				const int stepx = ((int)TileX(nxt) > (int)TileX(cur)) - ((int)TileX(nxt) < (int)TileX(cur));
				const int stepy = ((int)TileY(nxt) > (int)TileY(cur)) - ((int)TileY(nxt) < (int)TileY(cur));
				bool all_water = true;
				for (uint m = 1; m <= span; m++) {
					const TileIndex mid = TileXY((int)TileX(cur) + stepx * (int)m, (int)TileY(cur) + stepy * (int)m);
					if (!IsValidTile(mid) || GetTileType(mid) != TileType::Water) { all_water = false; break; }
				}
				if (!all_water) {
					bridge_problems++;
					if (why.empty()) why = "gap at @" + std::to_string(cur.base()) + " is not water";
					continue;
				}
				/* A second bridge right behind the first one (without land
				 * in between) leaves a hole between the two decks. */
				{
					const TileIndex behind = TileXY((int)TileX(nxt) + stepx, (int)TileY(nxt) + stepy);
					if (IsValidTile(behind) && GetTileType(behind) == TileType::Water) {
						bridge_problems++;
						if (why.empty()) why = "bridge behind bridge at @" + std::to_string(cur.base());
						continue;
					}
				}
				BridgeType btype = 0;
				if (!FindBridgeTypeForLength(span, btype)) {
					bridge_problems++;
					if (why.empty()) why = "no bridge type for span " + std::to_string(span);
					continue;
				}
				/* The ramps have to be plain ground: a station platform or
				 * another bridge deck on a ramp makes the span impossible
				 * (STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST / ...ROAD_TRACK). */
				bool ramp_bad = false;
				for (TileIndex ramp : {cur, nxt}) {
					const TileType rtt = GetTileType(ramp);
					if (rtt == TileType::Station || rtt == TileType::TunnelBridge) {
						ramp_bad = true;
						bridge_problems++;
						if (why.empty()) {
							why = "bridge ramp @" + std::to_string(ramp.base()) +
							      " is a " + std::to_string((int)rtt);
						}
					}
				}
				if (ramp_bad) continue;
				auto probe = Command<Commands::BuildBridge>::Do(
					CommandFlagsToDCFlags(GetCommandFlags<Commands::BuildBridge>()) | DoCommandFlag::QueryCost,
					nxt, cur, TransportType::Rail, btype, target_rt, INVALID_ROADTYPE);
				if (!probe.Succeeded()) {
					bridge_problems++;
					if (why.empty()) {
						why = "bridge rejected at @" + std::to_string(cur.base()) +
						      " strid=" + std::to_string(probe.GetErrorMessage().base());
					}
				}
			}
		};
		check_bridges(outbound);
		check_bridges(inbound);

		/* Station plots: they must be free of rails, stations, water and city
		 * objects. The station command refuses them otherwise, and it does
		 * so AFTER the corridor was planned — the classic "first route fine,
		 * all the next ones broken" case. */
		auto plot_blocked = [&](const StationSiteResult &s) -> bool {
			if (!s.success || s.existing) return false;
			const uint w = (s.axis == Axis::X) ? s.plat_len : s.tracks;
			const uint h = (s.axis == Axis::X) ? s.tracks : s.plat_len;
			for (uint y = 0; y < h; y++) {
				for (uint x = 0; x < w; x++) {
					const TileIndex t = s.site + TileDiffXY(x, y);
					if (!IsValidTile(t)) return true;
					const TileType tt = GetTileType(t);
					if (tt == TileType::Railway || tt == TileType::Station || tt == TileType::Water ||
							tt == TileType::Industry || tt == TileType::Object || IsRailDepotTile(t)) return true;
				}
			}
			return false;
		};
		if (plot_blocked(site_a)) {
			blockers++;
			if (why.empty()) why = "station plot A @" + std::to_string(site_a.site.base()) + " is occupied";
		}
		if (plot_blocked(site_b)) {
			blockers++;
			if (why.empty()) why = "station plot B @" + std::to_string(site_b.site.base()) + " is occupied";
		}

		/* Budget on the real tile count, not on a guess. */
		const uint real_tiles = (uint)(outbound.size() + inbound.size());
		if (!infinite_money) {
			const int64_t est_real = (int64_t)real_tiles * 350 + 120000 + 900000;
			const int64_t money = Company::Get(decision.company)->money.base();
			if (money < est_real) {
				blockers++;
				if (why.empty()) why = "budget " + std::to_string(est_real) + " > money " + std::to_string(money);
			}
		}

		if (blockers == 0 && bridge_problems == 0) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PREFLIGHT_OK",
				"tiles=" + std::to_string(real_tiles) +
				" out=" + std::to_string(outbound.size()) +
				" in=" + std::to_string(inbound.size()) +
				" bridges=buildable budget_ok=1");
		} else {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PREFLIGHT_FAIL",
				"blockers=" + std::to_string(blockers) +
				" bridge_problems=" + std::to_string(bridge_problems) +
				" tiles=" + std::to_string(real_tiles) + " | " + why);
			/* Nothing was built yet except the portal rails: remove them and
			 * blacklist the pair, so the brain does not try it again. */
			cleanup_portals();
			StrategicPlanner::GetInstance().RecordFailedRoute(decision.origin_id, decision.dest_id,
				"preflight failed: " + why);
			this->budget_reject_cooldown[{p_lo, p_hi}] = TimerGameTick::counter;
			return false;
		}
	}

	{
		auto td = [](TileIndex t) {
			if (t == INVALID_TILE) return std::string("INVALID");
			return std::to_string(t.base()) + "(" + std::to_string((int)TileX(t)) + "," + std::to_string((int)TileY(t)) + ")";
		};
		auto sample = [&](const std::vector<TileIndex> &p) {
			std::string s;
			size_t n = p.size();
			size_t show = std::min<size_t>(n, 6);
			for (size_t k = 0; k < show; k++) { s += td(p[k]); if (k + 1 < show) s += "->"; }
			if (n > show) { s += " ... ->"; s += td(p.back()); }
			return s;
		};
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "PLAN_OK",
			"Outbound=" + std::to_string(outbound.size()) + " tiles [" + sample(outbound) + "]" +
			" Inbound=" + std::to_string(inbound.size()) + " tiles [" + sample(inbound) + "]" +
			" A_exit=" + td(a_exit_portal) + " B_entry=" + td(b_entry_portal) +
			" B_exit=" + td(b_exit_portal) + " A_entry=" + td(a_entry_portal) +
			" track_a=" + std::to_string((int)track_a) + " track_b=" + std::to_string((int)track_b));
	}

	/* Corridor cost is driven by the real tile count, not by Manhattan distance:
	 * on this map a 183-tile hop turned into 1470 rail tiles. Laying half of it
	 * and then hitting STR_ERROR_NOT_ENOUGH_CASH (strid 0xFC1) produced 429
	 * failures in a row and a torn loop. Secure the money BEFORE the first rail. */
	{
		const int64_t total_tiles = (int64_t)outbound.size() + (int64_t)inbound.size();
		/* Only rails + two stations are checked here. Depot and train are bought
		 * later and already pull the maximum loan themselves (BuildFleetStage),
		 * so demanding their cost upfront rejected affordable 400-tile lines:
		 * 407 tiles were priced at 504k while the bank held 298k, although the
		 * real earthworks cost ~70-100k. */
		/* Cost estimate for rails + stations. Kept realistic (not overly pessimistic):
		 * if we run short mid-build, BUILD_FAIL/command failure triggers rollback, so
		 * blocking viable routes is worse than attempting with cleanup on failure. */
		const int64_t est_cost = total_tiles * 350 + 120000;
		const int64_t floor_cost = total_tiles * 260 + 85000;
		if (!infinite_money && c->money.base() < est_cost) {
			auto loan_flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
			Command<Commands::IncreaseLoan>::Do(loan_flags, LoanCommand::Max, 0);
			c = Company::Get(decision.company);
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "LOAN",
				"money after loan=" + std::to_string((int)c->money.base()) +
				" est=" + std::to_string((int)est_cost) +
				" floor=" + std::to_string((int)floor_cost));
		}
		if (!infinite_money && c->money.base() < floor_cost) {
			/* Only reject when clearly below the survival floor; otherwise try to build
			 * and rely on rollback if funds run out mid-construction. */
			const bool _is_pax_br = (decision.action == "BUILD_PASSENGER");
			uint32_t _p_lo = std::min(PairKeyId(decision.origin_id, _is_pax_br), PairKeyId(decision.dest_id, _is_pax_br));
			uint32_t _p_hi = std::max(PairKeyId(decision.origin_id, _is_pax_br), PairKeyId(decision.dest_id, _is_pax_br));
			this->budget_reject_cooldown[{_p_lo, _p_hi}] = TimerGameTick::counter;
			cleanup_portals();
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "BUDGET_REJECT",
				"tiles=" + std::to_string((int)total_tiles) +
				" est=" + std::to_string((int)est_cost) +
				" floor=" + std::to_string((int)floor_cost) +
				" money=" + std::to_string((int)c->money.base()) +
				" | below floor, cooldown set, portals cleaned");
			return false;
		}
	}

	/* Corridor proven — now it is safe to spend money on the stations. */
	auto flags_st = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
	auto build_station = [&](StationSiteResult &s, uint len) -> bool {
		if (s.existing) return true;
		CommandCost last_error = CMD_ERROR;
		StringID last_strid = INVALID_STRING_ID;
		auto try_build = [&](uint tracks) {
			bool ok = ClearAndFlattenArea(s.site,
				(s.axis == Axis::X) ? len : tracks,
				(s.axis == Axis::X) ? tracks : len);
			if (!ok) return false;
			auto res = Command<Commands::BuildRailStation>::Do(
				flags_st, s.site, target_rt, s.axis, tracks, len,
				STAT_CLASS_DFLT, 0, StationID::Invalid(), true);
			UpdateSignalsInBuffer();
			last_strid = res.GetErrorMessage();
			return res.Succeeded();
		};
		if (s.tracks >= 2 && !try_build(s.tracks)) {
			AIThoughtLog::GetInstance().LogStep(decision.company.base(), "STATION_FALLBACK",
				"2-track build failed @" + std::to_string(s.site.base()) +
				"(" + std::to_string((int)TileX(s.site)) + "," + std::to_string((int)TileY(s.site)) + ")" +
				" strid=" + std::to_string(last_strid.base()) +
				", falling back to 1 track");
			s.tracks = 1;
		}
		if (s.tracks < 2) {
			if (!try_build(1)) {
				AIThoughtLog::GetInstance().LogStep(decision.company.base(), "STATION_FAIL",
					"@" + std::to_string(s.site.base()) +
					"(" + std::to_string((int)TileX(s.site)) + "," + std::to_string((int)TileY(s.site)) + ")" +
					" axis=" + std::to_string((int)s.axis) +
					" len=" + std::to_string(len) +
					" strid=" + std::to_string(last_strid.base()) +
					" | map:\n" + DumpTrackArea(s.site, 6));
			}
			return try_build(1);
		}
		return true;
	};
	/* Build the stations. A plot may turn out to be unusable (a house that
	 * may not be demolished, a slope the station command refuses) — then look
	 * for another plot instead of failing the whole line. */
	bool station_a_ok = false, station_b_ok = false;
	for (int attempt = 0; attempt < 3; attempt++) {
		if (attempt > 0) {
			site_a = find_site(tile_a, true);
			site_b = find_site(tile_b, true);
			if (!site_a.success || !site_b.success) break;
			a_len = site_a.plat_len;
			b_len = site_b.plat_len;
		}
		station_a_ok = build_station(site_a, a_len);
		station_b_ok = build_station(site_b, b_len);
		if (station_a_ok && station_b_ok) break;
		if (!station_a_ok) rejected_sites.insert(site_a.site.base());
		if (!station_b_ok) rejected_sites.insert(site_b.site.base());
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "STATION_RETRY",
			"attempt " + std::to_string(attempt + 1) +
			" a_ok=" + std::to_string(station_a_ok ? 1 : 0) +
			" b_ok=" + std::to_string(station_b_ok ? 1 : 0) +
			" rejected=" + std::to_string(rejected_sites.size()));
	}

	if (!station_a_ok || !station_b_ok) {
		/* Best-effort cleanup: remove any station tiles that may have been
		 * partially placed and the pre-laid portal rails (avoid orphans). */
		auto clear_area = [&](const StationSiteResult &s, uint len) {
			if (!s.success || s.existing || !IsValidTile(s.site)) return;
			const uint w = (s.axis == Axis::X) ? len : std::max<uint>(1, s.tracks);
			const uint h = (s.axis == Axis::X) ? std::max<uint>(1, s.tracks) : len;
			for (uint y = 0; y < h; y++) {
				for (uint x = 0; x < w; x++) {
					TileIndex t = TileAddXY(s.site, x, y);
					if (!IsValidTile(t)) continue;
					const TileType tt = GetTileType(t);
					if (tt == TileType::Station || tt == TileType::Railway) {
						UpdateSignalsInBuffer();
						Command<Commands::LandscapeClear>::Do(flags_st, t);
					}
				}
			}
			UpdateSignalsInBuffer();
		};
		clear_area(site_a, a_len);
		clear_area(site_b, b_len);
		cleanup_portals();
		this->budget_reject_cooldown[{p_lo, p_hi}] = TimerGameTick::counter;
		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "REJECT",
			"BuildRailStation failed; stations/portals cleaned, cooldown set.");
		return false;
	}

	/* Station throats (all 4 ends): 1 straight per track at dir*1 for signals,
	 * then merge 2+ tracks into 1 main corridor track.
	 * Main/extreme track (row 0, the corridor row) continues straight;
	 * other tracks get "straight + turn" and merge into main (ladder). */
	auto build_merge_throat = [&](const StationSiteResult &s, TileIndex end, int dir, Track tr, const char *label) {
		if (s.existing || s.tracks < 1) return;
		const uint main_row = 0; // corridor runs on row 0
		const Track straight = tr;

		auto prep = [&](TileIndex t) {
			if (!IsTileFlat(t)) ReshapeSlopeForRail(t, straight);
		};
		auto lay = [&](TileIndex t, Track piece) {
			UpdateSignalsInBuffer();
			Command<Commands::BuildRail>::Do(flags_rail, t, target_rt, piece, true);
			UpdateSignalsInBuffer();
		};

		TileIndex main_gap  = portal_tile(end, s.axis, dir,     main_row);
		TileIndex main_cont = portal_tile(end, s.axis, dir * 2, main_row);
		TileIndex main_port = portal_tile(end, s.axis, dir * 3, main_row);

		/* Ensure signal gap + straight continuation on main row. */
		prep(main_gap); lay(main_gap, straight);
		prep(main_cont); lay(main_cont, straight);
		prep(main_port); lay(main_port, straight);

		if (s.tracks < 2) return;

		/* For each non-main row (stepwise toward main): signal gap straight,
		 * then straight+turn merging into main. */
		for (uint r = 1; r < s.tracks; r++) {
			TileIndex side_gap   = portal_tile(end, s.axis, dir,     r);
			TileIndex side_merge = portal_tile(end, s.axis, dir * 2, r);

			/* dir*1: straight signal block on this track. */
			prep(side_gap); lay(side_gap, straight);

			/* dir*2 on side track: "������ + �������" merging into main.
			 * Straight connects back to side_gap; curve bends toward main corridor. */
			prep(side_merge); lay(side_merge, straight);
			{
				TileIndex to_port = main_port;
				const Track merge_curve = SimulateDragTrack(side_gap, side_merge, to_port);
				if (merge_curve != Track::Invalid && merge_curve != straight) {
					lay(side_merge, merge_curve);
				}
			}

			/* dir*2 on main: add receiving curve (keeps its straight). */
			{
				TileIndex to_port = main_port;
				const Track recv_curve = SimulateDragTrack(side_merge, main_cont, to_port);
				if (recv_curve != Track::Invalid && recv_curve != straight) {
					lay(main_cont, recv_curve);
				}
			}
		}

		AIThoughtLog::GetInstance().LogStep(decision.company.base(), "THROAT",
			std::string(label) + " tracks=" + std::to_string(s.tracks) +
			" merge->row" + std::to_string(main_row) + " gap@dir*1 @" + std::to_string(end.base()));
	};

	build_merge_throat(site_a, a_front,  dir_a,  track_a, "A exit front");
	build_merge_throat(site_b, b_rear,  -dir_b,  track_b, "B entry rear");
	build_merge_throat(site_b, b_front,  dir_b,  track_b, "B exit front");
	build_merge_throat(site_a, a_rear,  -dir_a,  track_a, "A entry rear");
	UpdateSignalsInBuffer();

	AIThoughtLog::GetInstance().LogStep(decision.company.base(), "STATION",
		"A@" + std::to_string(site_a.site.base()) + (site_a.existing ? " (existing)" : " (new)") +
		" B@" + std::to_string(site_b.site.base()) + (site_b.existing ? " (existing)" : " (new)") +
		" tracks=" + std::to_string(site_a.tracks) + "/" + std::to_string(site_b.tracks) +
		" len=" + std::to_string(a_len) + "/" + std::to_string(b_len) +
		(site_a.tracks >= 2 && site_b.tracks >= 2 ? " throat=front" : " throat=none"));

	// Hand over to staged pipeline for sequential 1-tile/step build
	this->pending.active = true;
	this->pending.company = decision.company;
	/* Debug focus: park the camera on the loading station so a big map does
	 * not hide the freshly built route from the operator. */
	ScrollMainWindowToTile(site_a.site, true);
	this->pending.origin_id = decision.origin_id;
	this->pending.dest_id = decision.dest_id;
	this->pending.tracks = site_a.tracks;
	/* The train must fit BOTH platforms: a consist sized for A will hang its
	 * tail over the points when B is shorter. */
	this->pending.platform_length = std::min(a_len, b_len);
	this->pending.rail_type = target_rt;
	this->pending.is_passenger = (decision.action == "BUILD_PASSENGER");
	this->pending.site_a = site_a.site;
	this->pending.site_b = site_b.site;
	this->pending.site_a_existing = site_a.existing;
	this->pending.site_b_existing = site_b.existing;
	this->pending.throat_a = a_exit_portal;
	this->pending.throat_b = b_exit_portal;
	this->pending.exit_a = a_exit_portal;
	this->pending.entry_b = b_entry_portal;
	this->pending.exit_b = b_exit_portal;
	this->pending.entry_a = a_entry_portal;
	this->pending.outbound_path = outbound;
	this->pending.inbound_path = inbound;
	this->pending.path_index = 0;
	this->pending.build_failed = false;
	this->pending.build_fail_reason.clear();
	this->pending.stage = BuildStage::BuildOutbound;
	this->pending.ticks_per_step = 4; // ~3x faster build pacing (~15 tiles/sec at 1x game speed)
	this->pending.next_step_tick = TimerGameTick::counter + 60;

	return true;
}

/** Track bits actually available on a tile (plain rail, station platform or none). */
static TrackBits TileRailBits(TileIndex t)
{
	if (IsPlainRailTile(t)) return GetTrackBits(t);
	if (IsRailStationTile(t)) return TrackBits{GetRailStationTrack(t)};
	return {};
}

/**
 * True when this tile has a rail piece that leaves through the given diagonal
 * direction. This is the only honest adjacency test: DiagdirReachesTracks()
 * answers what a vehicle ENTERING from that side may still reach (90° turns
 * included), so it reports false seams on perfectly good curves.
 * TrackExitdirToTrackdir() is the canonical "track + exit direction" lookup.
 */
static bool TileExitsTowards(TrackBits bits, DiagDirection d)
{
	for (const Track t : {Track::X, Track::Y, Track::Upper, Track::Lower, Track::Left, Track::Right}) {
		if (bits.Test(t) && TrackExitdirToTrackdir(t, d) != Trackdir::Invalid) return true;
	}
	return false;
}

/** True only when two neighbouring tiles really share a rail connection. */
static bool TilesRailLinked(TileIndex a, TileIndex b)
{
	if (!IsValidTile(a) || !IsValidTile(b)) return false;
	const int dx = (int)TileX(b) - (int)TileX(a);
	const int dy = (int)TileY(b) - (int)TileY(a);
	if (std::abs(dx) + std::abs(dy) != 1) return false;

	/* Bridges and tunnels are traversed along their own axis; trust their ends. */
	if (GetTileType(a) == TileType::TunnelBridge || GetTileType(b) == TileType::TunnelBridge) return true;

	const TrackBits a_bits = TileRailBits(a);
	const TrackBits b_bits = TileRailBits(b);
	if (!a_bits.Any() || !b_bits.Any()) return false;

	/* OpenTTD DiagDirection offsets: NE=(-1,0), SE=(0,+1), SW=(+1,0), NW=(0,-1). */
	const DiagDirection d = (dx > 0) ? DiagDirection::SW : (dx < 0) ? DiagDirection::NE : (dy > 0) ? DiagDirection::SE : DiagDirection::NW;
	/* Both sides must actually leave towards each other. */
	return TileExitsTowards(a_bits, d) && TileExitsTowards(b_bits, ReverseDiagDir(d));
}

static uint32_t g_conn_reach = 0;
static TileIndex g_conn_last = INVALID_TILE;
static TileIndex g_block_from = INVALID_TILE;
static TileIndex g_block_to = INVALID_TILE;
static bool g_block_is_depot = false;

static bool IsRailConnected(TileIndex from, TileIndex to)
{
	if (!IsValidTile(from) || !IsValidTile(to)) return false;
	if (from == to) return true;

	std::queue<TileIndex> q;
	std::unordered_set<uint32_t> visited;

	q.push(from);
	visited.insert(from.base());
	g_conn_reach = 0;
	g_conn_last = from;
	g_block_from = INVALID_TILE;
	g_block_to = INVALID_TILE;
	g_block_is_depot = false;

	static const int dxs[4] = { 1, -1, 0, 0 };
	static const int dys[4] = { 0, 0, 1, -1 };

	while (!q.empty()) {
		TileIndex cur = q.front();
		q.pop();

		if (cur == to) return true;

		/* A bridge or tunnel is one continuous rail piece: hop straight to the
		 * far end instead of walking the water tiles through the middle. */
		if (GetTileType(cur) == TileType::TunnelBridge) {
			const TileIndex far = GetOtherTunnelBridgeEnd(cur);
			if (IsValidTile(far) && visited.insert(far.base()).second) {
				q.push(far);
				g_conn_reach++;
				g_conn_last = far;
			}
		}

		int cx = (int)TileX(cur);
		int cy = (int)TileY(cur);

		for (int i = 0; i < 4; i++) {
			TileIndex next = TileXY(cx + dxs[i], cy + dys[i]);
			if (!IsValidTile(next)) continue;
			if (visited.count(next.base()) != 0) continue;
			/* Adjacent tiles are not enough: the track bits must really meet. */
			if (!TilesRailLinked(cur, next)) {
				/* Remember the first rail-to-rail seam that does not connect:
				 * that seam is the physical dead end the train reverses at. */
				if (g_block_from == INVALID_TILE && (TileRailBits(cur).Any() || TileRailBits(next).Any())) {
					g_block_from = cur;
					g_block_to = next;
					g_block_is_depot = IsRailDepotTile(cur) || IsRailDepotTile(next);
				}
				continue;
			}

			visited.insert(next.base());
			q.push(next);
			g_conn_reach++;
			g_conn_last = next;
		}
	}

	if (g_block_from != INVALID_TILE) {
		AIThoughtLog::GetInstance().LogStep(_current_company.base(), "CONN_BREAK",
			"from=" + std::to_string(g_block_from.base()) +
			" (" + std::to_string((int)TileX(g_block_from)) + "," + std::to_string((int)TileY(g_block_from)) + ")" +
			" bits=" + std::to_string((int)TileRailBits(g_block_from).base()) +
			" -> to=" + std::to_string(g_block_to.base()) +
			" (" + std::to_string((int)TileX(g_block_to)) + "," + std::to_string((int)TileY(g_block_to)) + ")" +
			" bits=" + std::to_string((int)TileRailBits(g_block_to).base()) +
			" depot=" + std::to_string(g_block_is_depot ? 1 : 0) +
			" last=" + std::to_string(g_conn_last.base()));
	}
	return false;
}

/* ----------------------------------------------------------------------------
 * 5. STAGED CONSTRUCTION PIPELINE
 * ---------------------------------------------------------------------------- */

bool NeuralBuilder::AdvanceBuild()
{
	if (!this->pending.active) return false;
	if (TimerGameTick::counter < this->pending.next_step_tick) return false;

	switch (this->pending.stage) {
		case BuildStage::BuildOutbound:
		case BuildStage::BuildInbound:
			return this->BuildOneTileStage();
		case BuildStage::Depot:
			return this->BuildDepotStage();
		case BuildStage::Signals:
			/* Signals are intentionally disabled for now: the train should just
			 * run the loop, direction is set by the depot exit and the orders. */
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SIGNALS_SKIP",
				"Signals disabled: running the raw loop, direction comes from the depot exit.");
			this->pending.stage = BuildStage::Fleet;
			this->pending.next_step_tick = TimerGameTick::counter + 60;
			return true;
		case BuildStage::Fleet:
			return this->BuildFleetStage();
		default:
			return false;
	}
}

/**
 * Rails fit a sloped tile only when GetRailFoundation() finds a legal
 * foundation for that exact track bit. A steep slope (a two level drop along
 * one edge) accepts nothing but an inclined straight piece, and a two-corner
 * slope rejects diagonal pieces outright. When the combination is illegal the
 * tile is silently refused, the corridor loses a piece and the loop dies.
 *
 * Reshape the terrain towards the piece instead of the piece towards the
 * terrain: raise the low corners one level at a time (a single point moves, so
 * no neighbour gets dug out), then re-test. If a bridge or house sits above
 * those corners, dig the high corners down instead.
 *
 * @return true when the tile now accepts the requested track piece.
 */
static bool ReshapeSlopeForRail(TileIndex tile, Track piece)
{
	if (!IsValidTile(tile)) return false;
	const TileType tt = GetTileType(tile);
	if (tt == TileType::Water || tt == TileType::Industry || tt == TileType::Station) return false;
	if (GetRailFoundation(GetTileSlope(tile), TrackBits{piece}) != Foundation::Invalid) return true;

	const auto flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
	for (int attempt = 0; attempt < 3; attempt++) {
		const Slope s = RemoveHalftileSlope(GetTileSlope(tile));
		if (s == SLOPE_FLAT) break;

		const Slope low = static_cast<Slope>(SLOPE_ELEVATED & ~s);
		auto [cost, money, err_tile] = Command<Commands::TerraformLand>::Do(flags, tile, low, true);
		if (cost.Failed()) {
			const Slope high = static_cast<Slope>(SLOPE_ELEVATED & s);
			auto [cost2, money2, err_tile2] = Command<Commands::TerraformLand>::Do(flags, tile, high, false);
			if (cost2.Failed()) return false;
		}
		if (GetRailFoundation(GetTileSlope(tile), TrackBits{piece}) != Foundation::Invalid) return true;
	}
	return GetRailFoundation(GetTileSlope(tile), TrackBits{piece}) != Foundation::Invalid;
}

/**
 * Terrain cannot be terraformed flat in one go: raise the low corners one level
 * at a time until the tile is level. Used to fix a crooked shore before a
 * bridge ramp is laid — CmdBuildBridge accepts a ramp tile only when it is flat
 * or inclined exactly along the bridge axis.
 */
static bool FlattenTileForRamp(TileIndex tile)
{
	if (!IsValidTile(tile)) return false;
	if (GetTileType(tile) == TileType::Water) return false;
	const auto flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
	for (int attempt = 0; attempt < 4 && !IsTileFlat(tile); attempt++) {
		const Slope s = RemoveHalftileSlope(GetTileSlope(tile));
		if (s == SLOPE_FLAT) break;
		const Slope low = static_cast<Slope>(SLOPE_ELEVATED & ~s);
		auto [cost, money, err_tile] = Command<Commands::TerraformLand>::Do(flags, tile, low, true);
		if (cost.Failed()) return false;
	}
	return IsTileFlat(tile);
}

/**
 * Pick a bridge type that actually spans this length. Type 0 is not universal:
 * every spec has its own min_length/max_length and availability year, while the
 * pathfinder's QueryCost probe only checks the global max length — so it
 * happily "confirms" a crossing that CmdBuildBridge later refuses.
 *
 * @param bridge_len length between the two end tiles, ramps not counted.
 * @param out_type   chosen bridge type.
 * @return true when some available bridge type fits.
 */
static bool FindBridgeTypeForLength(uint bridge_len, BridgeType &out_type)
{
	for (BridgeType bt = 0; bt < MAX_BRIDGES; bt++) {
		const BridgeSpec *spec = GetBridgeSpec(bt);
		if (spec->avail_year > TimerGameCalendar::year) continue;
		if (bridge_len < spec->min_length) continue;
		if (bridge_len > std::min<uint>(spec->max_length, _settings_game.construction.max_bridge_length)) continue;
		out_type = bt;
		return true;
	}
	return false;
}

void NeuralBuilder::RollbackPendingBuild()
{
	if (!Company::IsValidID(this->pending.company)) return;
	AutoRestoreBackup cur_company(_current_company, this->pending.company);
	auto flags = DoCommandFlags{DoCommandFlag::Execute};

	/* What exactly is about to disappear? The operator sees a line being
	 * built and then it vanishes - the log must say what was removed and
	 * why, otherwise it looks like a ghost. */
	const size_t out_len = this->pending.outbound_path.size();
	const size_t in_len = this->pending.inbound_path.size();
	const bool in_inbound = (this->pending.stage == BuildStage::BuildInbound ||
	                         this->pending.stage == BuildStage::Depot ||
	                         this->pending.stage == BuildStage::Signals ||
	                         this->pending.stage == BuildStage::Fleet);
	AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "ROLLBACK_BEGIN",
		"reason=" + (this->pending.build_fail_reason.empty() ? std::string("unknown") : this->pending.build_fail_reason) +
		" stage=" + std::to_string((int)this->pending.stage) +
		" out_tiles=" + std::to_string(out_len) +
		" in_tiles=" + std::to_string(in_len) +
		" laid_out=" + std::to_string((int)this->pending.path_index) +
		" A=@" + std::to_string(this->pending.site_a.base()) +
		" B=@" + std::to_string(this->pending.site_b.base()) +
		" depot=@" + std::to_string(this->pending.depot.base()) +
		" train=" + std::to_string(this->pending.train_id.base()));

	uint rails_removed = 0;
	uint stations_removed = 0;
	uint trains_removed = 0;
	uint depots_removed = 0;

	auto remove_path = [&](const std::vector<TileIndex> &path, size_t upto) {
		const size_t n = std::min(upto, path.size());
		for (size_t k = 0; k < n; k++) {
			const TileIndex t = path[k];
			if (!IsValidTile(t)) continue;
			const TileType tt = GetTileType(t);
			if (tt == TileType::Station || tt == TileType::TunnelBridge) continue;
			if (tt != TileType::Railway) continue;
			UpdateSignalsInBuffer();
			/* Best-effort: remove any rail bits we may have placed. */
			for (int tr = 0; tr < 6; tr++) {
				Command<Commands::RemoveRail>::Do(flags, t, static_cast<Track>(tr));
				UpdateSignalsInBuffer();
			}
			UpdateSignalsInBuffer();
			if (!IsPlainRailTile(t)) rails_removed++;
		}
	};

	if (in_inbound) {
		/* Outbound was fully laid for this attempt; inbound partially laid. */
		remove_path(this->pending.outbound_path, this->pending.outbound_path.size());
		remove_path(this->pending.inbound_path, static_cast<size_t>(std::max(0, this->pending.path_index)));
	} else {
		/* Failed during outbound. */
		remove_path(this->pending.outbound_path, static_cast<size_t>(std::max(0, this->pending.path_index)));
	}

	/* Best-effort: remove rail stations and throat rails built for this attempt. */
	auto cleanup_station = [&](TileIndex site, bool existing) {
		if (!IsValidTile(site)) return;
		const uint len = std::max<uint>(1, this->pending.platform_length);
		const uint trk = std::max<uint>(1, this->pending.tracks);
		const bool ax = this->pending.platform_axis_x;
		const TileIndex end = ax ? TileAddXY(site, (int)len - 1, (int)trk - 1)
		                         : TileAddXY(site, (int)trk - 1, (int)len - 1);
		if (!existing) {
			/* Collect the REAL tiles of the station first. The assumed length
			 * and track count can be wrong (a retried plot had different
			 * dimensions), and RemoveFromRailStation then leaves a tail of
			 * platform behind - the half station that stayed on the map
			 * after the rollback. */
			std::vector<TileIndex> station_tiles;
			if (const BaseStation *bs = BaseStation::GetByTile(site); bs != nullptr) {
				const Station *st = static_cast<const Station *>(bs);
				const TileArea ta = st->GetTileArea(StationType::Rail);
				for (uint y = 0; y < ta.h; y++) {
					for (uint x = 0; x < ta.w; x++) {
						station_tiles.push_back(TileAddXY(ta.tile, (int)x, (int)y));
					}
				}
			}
			UpdateSignalsInBuffer();
			/* Remove the station with ONE command, using the REAL opposite
			 * corner of the platform. The assumed end (from the requested
			 * length/track count) can point at the wrong edge when the plot
			 * was retried with different dimensions - the command then
			 * stops in the middle and a tail of platform survives. */
			TileIndex real_end = end;
			if (!station_tiles.empty()) {
				uint mx = TileX(site), my = TileY(site);
				for (TileIndex t : station_tiles) {
					mx = std::max(mx, (uint)TileX(t));
					my = std::max(my, (uint)TileY(t));
				}
				real_end = TileXY(mx, my);
			}
			Command<Commands::RemoveFromRailStation>::Do(flags, site, real_end, false);
			UpdateSignalsInBuffer();
			/* Remove any leftover station tiles the command missed - every
			 * tile of the real platform, so no tail survives. */
			for (TileIndex t : station_tiles) {
				if (!IsValidTile(t)) continue;
				if (GetTileType(t) == TileType::Station) {
					UpdateSignalsInBuffer();
					Command<Commands::LandscapeClear>::Do(flags, t);
					stations_removed++;
				}
			}
			for (uint a = 0; a < len; a++) {
				for (uint b = 0; b < trk; b++) {
					const TileIndex t = ax ? TileAddXY(site, (int)a, (int)b) : TileAddXY(site, (int)b, (int)a);
					if (!IsValidTile(t)) continue;
					if (GetTileType(t) == TileType::Station) {
						UpdateSignalsInBuffer();
						Command<Commands::LandscapeClear>::Do(flags, t);
						stations_removed++;
					}
				}
			}
		}
		/* Throat/stray rail cleanup: generous box around station (�5 along axis, �(tracks+1) perp).
		 * Skip Station tiles to avoid damaging an existing/reused station. */
		const int ax_len = (int)len + 5;
		const int pr_len = (int)trk + 2;
		for (int a = -5; a <= ax_len; a++) {
			for (int p = -pr_len; p <= pr_len; p++) {
				const TileIndex t = ax ? TileAddXY(site, a, p) : TileAddXY(site, p, a);
				if (!IsValidTile(t)) continue;
				const TileType tt = GetTileType(t);
				if (tt != TileType::Railway) continue;
				UpdateSignalsInBuffer();
				for (int trb = 0; trb < 6; trb++) {
					Command<Commands::RemoveRail>::Do(flags, t, static_cast<Track>(trb));
					UpdateSignalsInBuffer();
				}
				UpdateSignalsInBuffer();
			}
		}
		UpdateSignalsInBuffer();
	};
	cleanup_station(this->pending.site_a, this->pending.site_a_existing);
	cleanup_station(this->pending.site_b, this->pending.site_b_existing);

	/* How much platform is still lying around? A half station left behind
	 * after a rollback is what the operator saw on the map. */
	uint station_tails = 0;
	auto count_tails = [&](TileIndex site, bool existing) {
		if (!IsValidTile(site) || existing) return;
		const uint len = std::max<uint>(1, this->pending.platform_length);
		const uint trk = std::max<uint>(1, this->pending.tracks);
		const bool ax = this->pending.platform_axis_x;
		for (int a = -2; a <= (int)len + 2; a++) {
			for (int p = -3; p <= (int)trk + 2; p++) {
				const TileIndex t = ax ? TileAddXY(site, a, p) : TileAddXY(site, p, a);
				if (!IsValidTile(t)) continue;
				if (GetTileType(t) == TileType::Station) station_tails++;
			}
		}
	};
	count_tails(this->pending.site_a, this->pending.site_a_existing);
	count_tails(this->pending.site_b, this->pending.site_b_existing);

	/* The train and the depot belong to the route that is being undone: they
	 * must disappear with it. Leaving a depot (and a train parked in it)
	 * behind an erased line is what made a "line" appear and then vanish
	 * without a trace. */
	if (this->pending.train_id != VehicleID::Invalid()) {
		Vehicle *v = Vehicle::GetIfValid(this->pending.train_id);
		if (v != nullptr) {
			UpdateSignalsInBuffer();
			if (Command<Commands::SellVehicle>::Do(flags, this->pending.train_id, true, false, ClientID::Invalid()).Succeeded()) {
				trains_removed++;
			}
		}
		this->pending.train_id = VehicleID::Invalid();
	}
	if (IsValidTile(this->pending.depot) && IsRailDepotTile(this->pending.depot)) {
		UpdateSignalsInBuffer();
		if (Command<Commands::LandscapeClear>::Do(flags, this->pending.depot).Succeeded()) {
			depots_removed++;
		}
		this->pending.depot = INVALID_TILE;
	}

	AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "ROLLBACK",
		"reason=" + (this->pending.build_fail_reason.empty() ? std::string("unknown") : this->pending.build_fail_reason) +
		" rails=" + std::to_string(rails_removed) +
		" stations=" + std::to_string(stations_removed) +
		" depots=" + std::to_string(depots_removed) +
		" trains=" + std::to_string(trains_removed) +
		" station_tails_left=" + std::to_string(station_tails) +
		" | corridor rails, stations, depot and train of this attempt removed");
}

bool NeuralBuilder::BuildOneTileStage()
{
	const bool is_outbound = (this->pending.stage == BuildStage::BuildOutbound);
	std::vector<TileIndex> &path = is_outbound ? this->pending.outbound_path : this->pending.inbound_path;

	if (this->pending.path_index >= (int)path.size()) {
		// Current corridor complete
		if (is_outbound) {
			this->pending.stage = BuildStage::BuildInbound;
			this->pending.path_index = 0;
			this->pending.next_step_tick = TimerGameTick::counter + this->pending.ticks_per_step;
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "PIPELINE",
				"Outbound complete. Building inbound return corridor.");
			return true;
		} else {
			// Both corridors complete — log connectivity but never block on it:
			// the bit-level check is too strict and rejects visually intact loops.
			/* Density/clamp guard: log the exact chain ends so a seam that does
			 * not connect is identifiable without guessing. */
			{
				auto &ob = this->pending.outbound_path;
				auto &ib = this->pending.inbound_path;
				int ob_jumps = 0, ib_jumps = 0; // non-adjacent steps (expected for bridge/tunnel hops)
				for (size_t k = 0; k + 1 < ob.size(); k++) if (DistanceManhattan(ob[k], ob[k + 1]) != 1) ob_jumps++;
				for (size_t k = 0; k + 1 < ib.size(); k++) if (DistanceManhattan(ib[k], ib[k + 1]) != 1) ib_jumps++;
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "CHAIN",
					"OB " + std::to_string(ob.empty() ? 0 : ob.front().base()) + ".." + std::to_string(ob.empty() ? 0 : ob.back().base()) +
					" jumps=" + std::to_string(ob_jumps) +
					" | IB " + std::to_string(ib.empty() ? 0 : ib.front().base()) + ".." + std::to_string(ib.empty() ? 0 : ib.back().base()) +
					" jumps=" + std::to_string(ib_jumps) +
					" | ports aEx=" + std::to_string(this->pending.exit_a.base()) +
					" bEn=" + std::to_string(this->pending.entry_b.base()) +
					" bEx=" + std::to_string(this->pending.exit_b.base()) +
					" aEn=" + std::to_string(this->pending.entry_a.base()));
			}

			{
				auto &ob = this->pending.outbound_path;
				auto &ib = this->pending.inbound_path;
				std::string missing;
				int missing_count = 0;
				for (auto *vec : { &ob, &ib }) {
					for (TileIndex t : *vec) {
						/* Bridge and tunnel ramps carry no plain rail bits — the
						 * deck is the same structure. Not a missing piece. */
						if (GetTileType(t) == TileType::TunnelBridge) continue;
						if (TileRailBits(t).Any()) continue;
						missing_count++;
						if (missing.size() < 400) {
							missing += std::to_string(t.base()) + "(" + std::to_string((int)TileX(t)) + "," + std::to_string((int)TileY(t)) + ")"
								+ "t" + std::to_string((int)GetTileType(t)) + " ";
						}
					}
				}
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "MISSING",
					"count=" + std::to_string(missing_count) + " | " + missing);

				/* Now check bit-level seams along the very chains we built. This
				 * separates "no rail" (missing) from "rail with a wrong bit"
				 * (seam), which is what a train reads as a dead end. */
				std::string seams;
				int seam_count = 0;
				for (auto *vec : { &ob, &ib }) {
					for (size_t k = 0; k + 1 < vec->size(); k++) {
						TileIndex x = (*vec)[k];
						TileIndex y = (*vec)[k + 1];
						if (DistanceManhattan(x, y) != 1) {
						/* A gap in the path vector: only a bridge span may
						 * explain it. Anything else is a hole in the ring �
						 * the train drives into it and reverses forever. */
						const TileIndex far = GetOtherTunnelBridgeEnd(x);
						if (far != y) {
							seam_count++;
							if (seams.size() < 400) {
								seams += std::to_string(x.base()) + "(" + std::to_string((int)TileX(x)) + "," + std::to_string((int)TileY(x)) + ")"
									+ " -> " + std::to_string(y.base()) + "(" + std::to_string((int)TileX(y)) + "," + std::to_string((int)TileY(y)) + ") GAP ";
							}
						}
						continue;
					}
						/* A bridge/tunnel ramp has no plain rail bits by design. */
						if (GetTileType(x) == TileType::TunnelBridge || GetTileType(y) == TileType::TunnelBridge) continue;
						if (TilesRailLinked(x, y)) continue;
						seam_count++;
						if (seams.size() < 400) {
							seams += std::to_string(x.base()) + "(" + std::to_string((int)TileX(x)) + "," + std::to_string((int)TileY(x)) + ")"
								+ "b" + std::to_string((int)TileRailBits(x).base()) + "->"
								+ std::to_string(y.base()) + "(" + std::to_string((int)TileX(y)) + "," + std::to_string((int)TileY(y)) + ")"
								+ "b" + std::to_string((int)TileRailBits(y).base()) + " ";
						}
					}
				}
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SEAMS",
					"count=" + std::to_string(seam_count) + " | " + seams);
			}

			bool a_to_b = IsRailConnected(this->pending.exit_a, this->pending.entry_b);
			bool b_to_a = IsRailConnected(this->pending.exit_b, this->pending.entry_a);
			if (this->pending.build_failed) {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "RING_INCOMPLETE",
					"Build had failures (" + (this->pending.build_fail_reason.empty() ? "unknown" : this->pending.build_fail_reason) +
					") � depot/fleet skipped. A->B=" + std::to_string(a_to_b) + " B->A=" + std::to_string(b_to_a));
				StrategicPlanner::GetInstance().RecordFailedRoute(this->pending.origin_id, this->pending.dest_id,
					"corridor torn: " + (this->pending.build_fail_reason.empty() ? "build failure" : this->pending.build_fail_reason));
			} else {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "PIPELINE",
					"Ring closed! A->B=" + std::to_string(a_to_b) + " B->A=" + std::to_string(b_to_a) +
					" reach=" + std::to_string(g_conn_reach) + " last=" + std::to_string(g_conn_last.base()) +
					" type=" + std::to_string((int)GetTileType(g_conn_last)) +
					" bits=" + std::to_string((int)TileRailBits(g_conn_last).base()));
			}

			if (this->pending.build_failed) {
				this->RollbackPendingBuild();
				this->pending.active = false;
				return true;
			}

			this->pending.stage = BuildStage::Depot;
			this->pending.next_step_tick = TimerGameTick::counter + 60;
			return true;
		}
	}

	int i = this->pending.path_index;
	TileIndex cur = path[i];
	TileIndex prev = (i > 0) ? path[i - 1] : INVALID_TILE;
	TileIndex next = (i + 1 < (int)path.size()) ? path[i + 1] : INVALID_TILE;

	auto flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};
	AutoRestoreBackup cur_company(_current_company, this->pending.company);

	UpdateSignalsInBuffer(); // ensure the global signal buffer is empty before touching rails

	TileType tt = GetTileType(cur);
	// Never lay track on station tiles — only connect at portal/entry-exit points.
	if (tt == TileType::Station) {
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SKIP",
			"Skipping station tile @" + std::to_string(cur.base()) + " — corridor connects only at portals.");
		this->pending.path_index++;
		this->pending.next_step_tick = TimerGameTick::counter + this->pending.ticks_per_step;
		return true;
	}

	/* A bridge or tunnel ramp already carries its own rail deck. Laying rail on
	 * it again either fails or rewrites the tile into plain rail, which tears the
	 * span apart and leaves the far bank orphaned — skip such tiles outright.
	 * EXCEPTION: when the NEXT tile is another water jump, the ramp is the
	 * far bank of this span and the second span has to start here. Skipping
	 * it would leave a hole between the two decks with water in it: the
	 * train drives into the water and stops there for ever. Let the bridge
	 * branch handle it (it refuses the span and the line is rolled back). */
	const bool next_is_jump = (next != INVALID_TILE) && (DistanceManhattan(cur, next) > 1);
	if (tt == TileType::TunnelBridge && !next_is_jump) {
		this->pending.path_index++;
		this->pending.next_step_tick = TimerGameTick::counter + this->pending.ticks_per_step;
		return true;
	}

	/* Sanity: never terraform or lay rail on water (foundation spam / nonsense).
	 * Bridge crossings are handled by the hop branch above; a raw water tile in
	 * the corridor path means the plan is inconsistent � fail and roll back. */
	if (tt == TileType::Water) {
		this->pending.build_failed = true;
		this->pending.build_fail_reason = "water_in_path";
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "WATER_GUARD",
			(is_outbound ? "Out " : "In ") + std::to_string(i + 1) + "/" + std::to_string(path.size()) +
			" @" + std::to_string(cur.base()) + " water tile in corridor path; refusing terraform/build");
		StrategicPlanner::GetInstance().RecordFailedRoute(this->pending.origin_id, this->pending.dest_id, "water in corridor path");
		{
			const bool pax = this->pending.is_passenger;
			uint32_t plo = std::min(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
			uint32_t phi = std::max(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
			this->budget_reject_cooldown[{plo, phi}] = TimerGameTick::counter;
		}
		this->RollbackPendingBuild();
		this->pending.active = false;
		return true;
	}

	// Compute track bit via 3-tile context.
	// Only use neighbours when they are truly adjacent: a bridge hop skips water tiles,
	// so prev/next can be several tiles away and TrackFrom3Tiles would return garbage.
	const bool prev_adj = (prev != INVALID_TILE) && (DistanceManhattan(prev, cur) == 1);
	const bool next_adj = (next != INVALID_TILE) && (DistanceManhattan(cur, next) == 1);

	/* Bridge hop: A* jumps over water and stores only the far bank.
	 * Build the actual bridge here so the rail is not silently torn apart. */
	if (next != INVALID_TILE && !next_adj) {
		const uint span = (next != INVALID_TILE) ? (uint)DistanceManhattan(cur, next) - 1 : 0;
		BridgeType btype = 0;
		if (!FindBridgeTypeForLength(span, btype)) {
			this->pending.build_failed = true;
			this->pending.build_fail_reason = "no_bridge_type";
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "BRIDGE_FAIL",
				"@" + std::to_string(cur.base()) + " -> " + std::to_string(next.base()) +
				" span=" + std::to_string(span) + " no bridge type fits");
			/* Without the span the ring is open: tear the attempt down. */
			this->RollbackPendingBuild();
			this->pending.active = false;
			return true;
		} else {
			/* A bridge cannot start on a tile that already carries rail:
			 * CmdBuildBridge answers STR_ERROR_MUST_REMOVE_RAILROAD_TRACK
			 * (0x105F), which killed a whole loop on a one-tile bridge. The
			 * bridge brings its own deck, so plain rail on both ramps is ours
			 * to remove. Every bit is removed on its own and the result is
			 * checked: a ramp that still carries rail must abort the span
			 * instead of failing later inside the engine. */
			auto clear_ramp_rail = [&flags](TileIndex t) -> bool {
				if (!IsValidTile(t)) return false;
				const TileType tt = GetTileType(t);
				if (tt == TileType::Station) return false;
				if (tt != TileType::Railway) return true;
				bool cleared = true;
				for (int tr = 0; tr < 6; tr++) {
					const Track piece = static_cast<Track>(tr);
					if (!GetTrackBits(t).Test(piece)) continue;
					UpdateSignalsInBuffer();
					if (!Command<Commands::RemoveRail>::Do(flags, t, piece).Succeeded()) cleared = false;
					UpdateSignalsInBuffer();
				}
				return cleared;
			};
			/* Refuse to stack a new span on an existing one: check the whole
			 * straight line between the ramps for any bridge/tunnel deck. */
			bool span_blocked = (GetTileType(cur) == TileType::TunnelBridge ||
					GetTileType(next) == TileType::TunnelBridge);
			if (!span_blocked) {
				const int sx = (int)TileX(next) - (int)TileX(cur);
				const int sy = (int)TileY(next) - (int)TileY(cur);
				for (int k = 1; k < (int)span + 1; k++) {
					const TileIndex pt = TileXY((int)TileX(cur) + k * sx, (int)TileY(cur) + k * sy);
					if (!IsValidTile(pt)) continue;
					if (GetTileType(pt) == TileType::TunnelBridge || IsBridgeAbove(pt)) { span_blocked = true; break; }
				}
			}
			if (span_blocked) {
				this->pending.build_failed = true;
				this->pending.build_fail_reason = "bridge_blocked";
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "BRIDGE_FAIL",
					"@" + std::to_string(cur.base()) + " -> " + std::to_string(next.base()) +
					" span=" + std::to_string(span) + " crosses an existing bridge");
				/* A missing span is a hole in the ring: tear the attempt down
				 * instead of laying the rest of the corridor around it. */
				this->RollbackPendingBuild();
				this->pending.active = false;
				return true;
			}

			const bool ramp_ok = clear_ramp_rail(cur) && clear_ramp_rail(next);
			if (!ramp_ok) {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "BRIDGE_FAIL",
					"ramp @" + std::to_string(cur.base()) + " -> @" + std::to_string(next.base()) +
					" still carries rail (type " + std::to_string((int)GetTileType(cur)) + "/" +
					std::to_string((int)GetTileType(next)) + "); span not started");
				this->pending.build_failed = true;
				this->pending.build_fail_reason = "bridge_ramp_blocked";
				this->RollbackPendingBuild();
				this->pending.active = false;
				return true;
			}

			/* CmdBuildBridge(tile_end, tile_start) builds the whole span
			 * BETWEEN the two banks: every water tile in between becomes a
			 * bridge deck. Both ramps must be free of plain rail, otherwise
			 * the engine answers STR_ERROR_MUST_REMOVE_RAILROAD_TRACK
			 * (0x105F) and the corridor is torn apart at the far bank. */
			auto res = Command<Commands::BuildBridge>::Do(flags, next, cur, TransportType::Rail, btype, this->pending.rail_type, INVALID_ROADTYPE);
			UpdateSignalsInBuffer();
			if (!res.Succeeded()) {
				/* Crooked shore: CmdBuildBridge accepts a ramp only when the tile is
				 * flat or inclined exactly along the bridge axis. Level both ends
				 * and retry once, exactly what a human player does by hand. */
				const bool ramp_ok = FlattenTileForRamp(cur) && FlattenTileForRamp(next);
				if (ramp_ok) {
					res = Command<Commands::BuildBridge>::Do(flags, next, cur, TransportType::Rail, btype, this->pending.rail_type, INVALID_ROADTYPE);
					UpdateSignalsInBuffer();
				}
			}
			if (!res.Succeeded()) {
				this->pending.build_failed = true;
				this->pending.build_fail_reason = "bridge_build";
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "BRIDGE_FAIL",
					"@" + std::to_string(cur.base()) + " -> " + std::to_string(next.base()) +
					" span=" + std::to_string(span) + " type=" + std::to_string(btype) +
					" strid=" + std::to_string(res.GetErrorMessage().base()) +
					" | map:\n" + DumpTrackArea(cur, 6));
				/* A missing span tears the ring in half. Carrying on would lay
				 * a corridor with a hole in it and the train would drive into
				 * that hole and reverse forever. Tear the whole attempt down
				 * right here. */
				this->RollbackPendingBuild();
				this->pending.active = false;
				return true;
			} else {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "BRIDGE",
					std::to_string(cur.base()) + " -> " + std::to_string(next.base()) +
					" span=" + std::to_string(span) + " type=" + std::to_string(btype) +
					" endtypes=" + std::to_string((int)GetTileType(cur)) + "/" + std::to_string((int)GetTileType(next)) +
					" | map:\n" + DumpTrackArea(cur, 6));
			}
		}
		this->pending.path_index++;
		this->pending.next_step_tick = TimerGameTick::counter + this->pending.ticks_per_step;
		return true;
	}

	Track piece;
	if (prev_adj && next_adj) {
		piece = TrackFrom3Tiles(prev, cur, next);
	} else if (next_adj) {
		piece = ((int)TileX(next) != (int)TileX(cur)) ? Track::X : Track::Y;
	} else if (prev_adj) {
		piece = ((int)TileX(cur) != (int)TileX(prev)) ? Track::X : Track::Y;
	} else {
		piece = Track::X;
	}

	/* Sloped terrain: a track bit needs a legal foundation, otherwise the tile
	 * is refused and the corridor silently loses a piece. Reshape before build. */
	const Slope slope_before = GetTileSlope(cur);
	if (!IsTileFlat(cur)) {
		if (!ReshapeSlopeForRail(cur, piece)) {
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SLOPE_FAIL",
				(is_outbound ? "Out " : "In ") + std::to_string(i + 1) + "/" + std::to_string(path.size()) +
				" @" + std::to_string(cur.base()) + " slope=" + std::to_string((int)slope_before) +
				" track=" + std::to_string((int)piece));
		} else if (GetTileSlope(cur) != slope_before) {
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SLOPE",
				"@" + std::to_string(cur.base()) + " " + std::to_string((int)slope_before) +
				" -> " + std::to_string((int)GetTileSlope(cur)) + " track=" + std::to_string((int)piece));
		}
	}

	/* Guard: never create an unintended straight + crossing (X+Y) on a corridor tile.
	 * A turnout (straight+curve) is fine; a full perpendicular diamond blocks the path.
	 * Only a straight piece (X/Y) can complete a diamond with the perpendicular straight. */
	const bool is_straight_piece = (piece == Track::X || piece == Track::Y);
	if (is_straight_piece && IsPlainRailTile(cur) && !GetTrackBits(cur).Test(piece)) {
		const TrackBits existing = GetTrackBits(cur);
		const bool makes_cross = (piece == Track::X && existing.Test(Track::Y)) ||
		                         (piece == Track::Y && existing.Test(Track::X));
		if (makes_cross) {
			this->pending.build_failed = true;
			this->pending.build_fail_reason = "cross_guard";
			const auto tile_desc = [&](TileIndex t) {
				if (t == INVALID_TILE) return std::string("INVALID");
				return std::to_string(t.base()) + "(" + std::to_string((int)TileX(t)) + "," + std::to_string((int)TileY(t)) + ")";
			};
			std::string bits_s;
			for (Track tr = Track::Begin; tr < Track::End; tr = (Track)((int)tr + 1)) {
				if (existing.Test(tr)) { bits_s += std::to_string((int)tr); bits_s += ","; }
			}
			if (bits_s.empty()) bits_s = "none"; else bits_s.pop_back();
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "CROSS_GUARD",
				std::string(is_outbound ? "Out " : "In ") + std::to_string(i + 1) + "/" + std::to_string(path.size()) +
				" cur=" + tile_desc(cur) + " prev=" + tile_desc(prev) + " next=" + tile_desc(next) +
				" piece=" + std::to_string((int)piece) + "(straight)" +
				" existing_bits=" + std::to_string((int)existing.base()) + "[" + bits_s + "]" +
				" type=" + std::to_string((int)tt) +
				" refused: would form + crossing (diamond) | map:\n" + DumpTrackArea(cur, 8));
			StrategicPlanner::GetInstance().RecordFailedRoute(this->pending.origin_id, this->pending.dest_id, "cross_guard: would form + crossing");
			{
				const bool pax = this->pending.is_passenger;
				uint32_t plo = std::min(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
				uint32_t phi = std::max(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
				this->budget_reject_cooldown[{plo, phi}] = TimerGameTick::counter;
			}
			this->RollbackPendingBuild();
			this->pending.active = false;
			return true;
		}
	}

	// Lay rail if not already present
	if (!IsPlainRailTile(cur) || !GetTrackBits(cur).Test(piece)) {
		/* Flush pending signal updates BEFORE clearing: LandscapeClear runs
		 * UpdateSignalsOnSegment and asserts unless _globset is empty. */
		UpdateSignalsInBuffer();
		/* Roads, houses and trees block BuildRail silently. Clear the tile first.
		 * NOTE: CmdLandscapeClear with DoCommandFlag::Auto refuses to remove a road
		 * tile that has more than one RoadBit (double road). Fall back to a plain
		 * Execute clear, exactly what a human player does. */
		if (!IsPlainRailTile(cur) && tt != TileType::Station && tt != TileType::TunnelBridge) {
			auto clr = Command<Commands::LandscapeClear>::Do(flags, cur);
			if (!clr.Succeeded()) {
				clr = Command<Commands::LandscapeClear>::Do(DoCommandFlags{DoCommandFlag::Execute}, cur);
			}
			if (!clr.Succeeded()) {
				this->pending.build_failed = true;
				this->pending.build_fail_reason = "clear_fail";
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "CLEAR_FAIL",
					"@" + std::to_string(cur.base()) + " type=" + std::to_string((int)tt) +
					" strid=" + std::to_string(clr.GetErrorMessage().base()));
			}
		}

		/* Keep the global signal buffer clean between two track commands: a
		 * leftover entry makes the next signal update assert (_globset). */
		UpdateSignalsInBuffer();
		auto res = Command<Commands::BuildRail>::Do(flags, cur, this->pending.rail_type, piece, true);
		UpdateSignalsInBuffer();
		/* A curve needs flat ground: on a slope it can only run along the
		 * contour, and the engine answers STR_ERROR_LAND_SLOPED_IN_WRONG_
		 * DIRECTION. Fall back to the straight piece of the corridor - it
		 * follows the contour and keeps the ring closed. */
		if (!res.Succeeded() && res.GetErrorMessage() == STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION && next != INVALID_TILE) {
			const bool curve_piece = (piece != Track::X && piece != Track::Y);
			const Track straight = ((int)TileX(next) != (int)TileX(cur)) ? Track::X : Track::Y;
			if (curve_piece && straight != piece) {
				if (!IsTileFlat(cur)) ReshapeSlopeForRail(cur, straight);
				UpdateSignalsInBuffer();
				auto res2 = Command<Commands::BuildRail>::Do(flags, cur, this->pending.rail_type, straight, true);
				UpdateSignalsInBuffer();
				if (res2.Succeeded()) {
					AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SLOPE_FALLBACK",
						"@" + std::to_string(cur.base()) + " curve=" + std::to_string((int)piece) +
						" -> straight=" + std::to_string((int)straight) +
						" slope=" + std::to_string((int)GetTileSlope(cur)));
					piece = straight;
					res = res2;
				}
			}
		}
		/* The command itself fills the global signal buffer again. A train
		 * that moves in the same tick calls UpdateSignalsOnSegment, which
		 * asserts that the buffer is empty — so flush it right away. */
		UpdateSignalsInBuffer();
		if (!res.Succeeded()) {
			/* A road tile with tram tracks needs a second clear pass. */
			Command<Commands::LandscapeClear>::Do(DoCommandFlags{DoCommandFlag::Execute}, cur);
			res = Command<Commands::BuildRail>::Do(flags, cur, this->pending.rail_type, piece, true);
			UpdateSignalsInBuffer();
			if (!res.Succeeded()) {
				/* Never swallow failures: a silent gap here is a dead loop later.
				 * Stop immediately instead of paying for the rest of a corridor
				 * that can no longer be completed. */
				this->pending.build_failed = true;
				this->pending.build_fail_reason = "build_rail";
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "BUILD_FAIL",
					(is_outbound ? "Out " : "In ") + std::to_string(i + 1) + "/" + std::to_string(path.size()) +
					" @" + std::to_string(cur.base()) + " track=" + std::to_string((int)piece) +
					" type=" + std::to_string((int)GetTileType(cur)) +
					" slope=" + std::to_string((int)GetTileSlope(cur)) +
					" strid=" + std::to_string(res.GetErrorMessage().base()));
				StrategicPlanner::GetInstance().RecordFailedRoute(this->pending.origin_id, this->pending.dest_id, "build_rail failed");
				{
					const bool pax = this->pending.is_passenger;
					uint32_t plo = std::min(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
					uint32_t phi = std::max(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
					this->budget_reject_cooldown[{plo, phi}] = TimerGameTick::counter;
				}
				/* Remove what we already laid so a failed attempt doesn't leave ghost segments. */
				this->RollbackPendingBuild();
				this->pending.active = false;
				return true;
			}
		}
	}

	AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "BUILD",
		(is_outbound ? "Out " : "In ") + std::to_string(i + 1) + "/" + std::to_string(path.size()) +
		" @" + std::to_string(cur.base()));

	this->pending.path_index++;
	this->pending.next_step_tick = TimerGameTick::counter + this->pending.ticks_per_step;
	return true;
}

/* ----------------------------------------------------------------------------
 * 6. DEPOT & SIGNALS (AdmiralAI equivalent)
 * ---------------------------------------------------------------------------- */

bool NeuralBuilder::BuildDepotStage()
{
	AutoRestoreBackup cur_company(_current_company, this->pending.company);
	auto flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};

	// AdmiralAI depot placement: adjacent to corridor near station A exit
	TileIndex candidate_depot = INVALID_TILE;
	TileIndex connect_tile = INVALID_TILE;
	TileIndex prev_corridor = INVALID_TILE;
	TileIndex next_corridor = INVALID_TILE;
	DiagDirection depot_entrance = DiagDirection::NE;
	Track throat_entry = Track::Invalid;
	Track throat_exit = Track::Invalid;

	/* Depot sits on the return leg (B->A): the train leaves it heading to A,
	 * so its first order is "load at A" — no empty first run to the unload
	 * station B (that was the "idling freight train" bug). */
	// Search in the middle of the inbound corridor, kept well away from both
	// station portals: a depot curve glued right behind a station exit looked
	// like a "turn before the platform" and blocked clean station entries.
	const size_t path_len = this->pending.inbound_path.size();
	/* The shed belongs at the LOADING station (the far end of the B->A leg),
	 * not at the unloading one: the train leaves the depot nose-first into the
	 * pickup platform and starts earning on the spot. Keep a few tiles of air
	 * before the station so the depot throat never strangles the platform entry. */
	/* Walk BACKWARDS from the loading station: the first legal plot is the one
	 * closest to A. Stop eight tiles short of it so the depot throat never
	 * strangles the platform entry. */
	const size_t max_to_a = (path_len > 24) ? path_len - 8 : path_len / 2;
	const size_t min_from_b = 8;
	for (size_t i = max_to_a; i > min_from_b; i--) {
		TileIndex track_tile = this->pending.inbound_path[i];
		TileIndex p_tile     = this->pending.inbound_path[i - 1];
		TileIndex n_tile     = this->pending.inbound_path[i + 1];

		/* AdmiralAI places the depot only on a straight run: two switches on a
		 * curve tile are impossible, that is why only one branch ever appeared. */
		const bool straight =
			(TileX(p_tile) == TileX(track_tile) && TileX(track_tile) == TileX(n_tile)) ||
			(TileY(p_tile) == TileY(track_tile) && TileY(track_tile) == TileY(n_tile));
		if (!straight) continue;

		/* Never glue a depot to a bridge ramp: the train leaves the shed straight
		 * into the span and cannot stand anywhere, which is exactly the "depot
		 * pressed against the bridge" picture. */
		if (GetTileType(p_tile) == TileType::TunnelBridge ||
				GetTileType(n_tile) == TileType::TunnelBridge) continue;

		int tx = (int)TileX(track_tile);
		int ty = (int)TileY(track_tile);
		static const int ddx[4] = { -1, 0, 1, 0 };
		static const int ddy[4] = { 0, 1, 0, -1 };

		for (int d = 0; d < 4; d++) {
			TileIndex adj = TileXY(tx + ddx[d], ty + ddy[d]);
			if (!IsValidTile(adj) || !IsTileFlat(adj)) continue;

			/* Trees are free to fell; anything else stays untouched unless it is
			 * already clear � a depot plot must not cost a city house. */
			const TileType adj_type = GetTileType(adj);
			if (adj_type != TileType::Clear) {
				if (adj_type != TileType::Trees) continue;
				UpdateSignalsInBuffer();
				if (!Command<Commands::LandscapeClear>::Do(flags, adj).Succeeded()) continue;
			}

			/* A shed needs a clear tile beyond it: otherwise the locomotive
			 * spawns nose-first into water, a bridge ramp or a house. */
			{
				const TileIndex beyond = TileXY(tx + ddx[d] * 2, ty + ddy[d] * 2);
				if (!IsValidTile(beyond) || GetTileType(beyond) == TileType::Water ||
						GetTileType(beyond) == TileType::TunnelBridge) continue;
			}

			// OpenTTD ScriptRail::BuildRailDepot entrance direction formula:
			// entrance_dir points FROM depot TO front tile.
			DiagDirection entrance = (TileX(adj) == TileX(track_tile))
				? (TileY(adj) < TileY(track_tile) ? DiagDirection::SE : DiagDirection::NW)
				: (TileX(adj) < TileX(track_tile) ? DiagDirection::SW : DiagDirection::NE);

			auto test = Command<Commands::BuildRailDepot>::Do(
				CommandFlagsToDCFlags(GetCommandFlags<Commands::BuildRailDepot>()) | DoCommandFlag::QueryCost,
				adj, this->pending.rail_type, entrance);
			UpdateSignalsInBuffer();
			if (!test.Succeeded()) continue;

			UpdateSignalsInBuffer();
			auto res = Command<Commands::BuildRailDepot>::Do(flags, adj, this->pending.rail_type, entrance);
			UpdateSignalsInBuffer();
			if (!res.Succeeded()) continue;

			/* AdmiralAI: hook the shed to the line through the tile in front of
			 * it.
			 *
			 * The shed must hang off the corridor as a SPUR, and the train must
			 * leave it towards the loading station (the n_tile side). Only ONE
			 * corner bit may be added to the corridor tile: the corner has to
			 * connect the shed side with the corridor side. Adding the wrong
			 * corner leaves the shed unreachable � the train then reverses
			 * forever with "line_end_no_track" at the tile next to the depot. */
			auto dir_between = [](TileIndex from, TileIndex to) -> DiagDirection {
				const int dx = (int)TileX(to) - (int)TileX(from);
				const int dy = (int)TileY(to) - (int)TileY(from);
				if (dx < 0) return DiagDirection::NE;
				if (dx > 0) return DiagDirection::SW;
				if (dy > 0) return DiagDirection::SE;
				return DiagDirection::NW;
			};
			const DiagDirection to_depot = dir_between(track_tile, adj);
			const DiagDirection to_next = dir_between(track_tile, n_tile);
			const DiagDirection to_prev = dir_between(track_tile, p_tile);
			/* A shed ON the corridor line is a through-depot, not a spur: the
			 * train would drive into it on every lap and stop there. */
			if (to_depot == to_prev || to_depot == to_next) {
				UpdateSignalsInBuffer();
				Command<Commands::LandscapeClear>::Do(flags, adj);
				continue;
			}

			/* The corner must connect the shed side with the corridor end that
			 * leads towards the loading station (to_next).
			 *
			 * The test has to look at the CANDIDATE alone: the corridor tile
			 * already carries its straight track, so testing the union of the
			 * bits would be satisfied by that straight piece and pick a corner
			 * that hooks the shed to the WRONG side of the line. The train then
			 * leaves the shed and hits the end of the rail � exactly the
			 * "line_end_no_track" loop at the depot. */
			Track corner = Track::Invalid;
			{
				/* The two exits of a corner piece, as diag directions. */
				auto exits_of = [](Track t, int &e1, int &e2) {
					e1 = e2 = -1;
					int n = 0;
					const DiagDirection dirs[4] = {DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW};
					for (int i = 0; i < 4; i++) {
						if (TrackExitdirToTrackdir(t, dirs[i]) == Trackdir::Invalid) continue;
						if (n == 0) e1 = (int)dirs[i]; else if (n == 1) e2 = (int)dirs[i];
						n++;
					}
					return n;
				};
				for (Track cand : {Track::Upper, Track::Lower, Track::Left, Track::Right}) {
					int e1 = -1, e2 = -1;
					if (exits_of(cand, e1, e2) != 2) continue;
					if (e1 != (int)to_depot && e2 != (int)to_depot) continue;
					if (e1 != (int)to_next && e2 != (int)to_next) continue;
					corner = cand;
					break;
				}
			}
			/* The corner plus the corridor straight must form ONE unambiguous
			 * path: the train enters from the shed and must leave towards the
			 * loading station. If the straight rail already leads to the shed
			 * side, the junction offers the train a second way out and it
			 * drives past the shed into the dead end of the ring � the
			 * endless "line_end_no_track" next to the depot.
			 * The straight rail must therefore lead to to_next and NOT to
			 * to_depot. */
			const TrackBits straight_bits = TileRailBits(track_tile);
			const bool straight_to_next = TileExitsTowards(straight_bits, to_next);
			const bool straight_to_depot = TileExitsTowards(straight_bits, to_depot);
			if (corner == Track::Invalid || !straight_to_next || straight_to_depot) {
				UpdateSignalsInBuffer();
				Command<Commands::LandscapeClear>::Do(flags, adj);
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "DEPOT_BRANCH_FAIL",
					"no usable throat @" + std::to_string(track_tile.base()) +
					"(" + std::to_string((int)TileX(track_tile)) + "," + std::to_string((int)TileY(track_tile)) + ")" +
					" depot=" + std::to_string(adj.base()) +
					"(" + std::to_string((int)TileX(adj)) + "," + std::to_string((int)TileY(adj)) + ")" +
					" p=" + std::to_string(p_tile.base()) +
					" n=" + std::to_string(n_tile.base()) +
					" to_depot=" + std::to_string((int)to_depot) +
					" to_next=" + std::to_string((int)to_next) +
					" to_prev=" + std::to_string((int)to_prev) +
					" corner=" + std::to_string((int)corner) +
					" straight_to_next=" + std::to_string(straight_to_next ? 1 : 0) +
					" straight_to_depot=" + std::to_string(straight_to_depot ? 1 : 0) +
					" bits=" + std::to_string((int)straight_bits.base()) + ", plot skipped");
				continue;
			}

			/* A curve may not follow another curve. The engine cannot route a
			 * train through a double curve: the train drives into the first
			 * curve and stops there ("line_end_no_track" right next to the
			 * shed). The shed adds a curve to the corridor tile, so the tile
			 * the train leaves towards must carry a STRAIGHT piece. */
			const TrackBits next_bits = TileRailBits(n_tile);
			const bool next_is_straight = (next_bits == TrackBits{Track::X}) || (next_bits == TrackBits{Track::Y});
			const bool prev_is_straight = (TileRailBits(p_tile) == TrackBits{Track::X}) || (TileRailBits(p_tile) == TrackBits{Track::Y});
			if (!next_is_straight || !prev_is_straight) {
				UpdateSignalsInBuffer();
				Command<Commands::LandscapeClear>::Do(flags, adj);
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "DEPOT_BRANCH_FAIL",
					"double curve @" + std::to_string(track_tile.base()) +
					" next_bits=" + std::to_string((int)next_bits.base()) +
					" prev_bits=" + std::to_string((int)TileRailBits(p_tile).base()) +
					" (a curve may not follow a curve), plot skipped");
				continue;
			}

			UpdateSignalsInBuffer();
			const bool laid = Command<Commands::BuildRail>::Do(flags, track_tile, this->pending.rail_type, corner, true).Succeeded();
			UpdateSignalsInBuffer();
			if (!laid) {
				UpdateSignalsInBuffer();
				Command<Commands::LandscapeClear>::Do(flags, adj);
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "DEPOT_BRANCH_FAIL",
					"throat build failed @" + std::to_string(track_tile.base()) +
					" corner=" + std::to_string((int)corner) + ", plot skipped");
				continue;
			}

			/* Full geometry of the shed junction: everything needed to read the
			 * map and understand why the train does (or does not) leave. */
			{
				const TrackBits after = TileRailBits(track_tile);
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "DEPOT_GEOM",
					"track=@" + std::to_string(track_tile.base()) +
					"(" + std::to_string((int)TileX(track_tile)) + "," + std::to_string((int)TileY(track_tile)) + ")" +
					" shed=@" + std::to_string(adj.base()) +
					"(" + std::to_string((int)TileX(adj)) + "," + std::to_string((int)TileY(adj)) + ")" +
					" p=@" + std::to_string(p_tile.base()) +
					" n=@" + std::to_string(n_tile.base()) +
					" to_depot=" + std::to_string((int)to_depot) +
					" to_next=" + std::to_string((int)to_next) +
					" to_prev=" + std::to_string((int)to_prev) +
					" corner=" + std::to_string((int)corner) +
					" entrance=" + std::to_string((int)entrance) +
					" bits_after=" + std::to_string((int)after.base()) +
					" out_next=" + std::to_string(TileExitsTowards(after, to_next) ? 1 : 0) +
					" out_depot=" + std::to_string(TileExitsTowards(after, to_depot) ? 1 : 0) +
					" | track dump:\n" + DumpTrackArea(track_tile, 8));
			}

			candidate_depot = adj;
			connect_tile = track_tile;
			prev_corridor = p_tile;
			next_corridor = n_tile;
			depot_entrance = entrance;
			throat_entry = corner;
			throat_exit = corner;
			break;
		}
		if (candidate_depot != INVALID_TILE) break;
	}

	if (candidate_depot == INVALID_TILE) {
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "DEPOT_FAIL", "No flat tile for depot.");
		this->pending.active = false;
		return false;
	}

	this->pending.depot = candidate_depot;
	/* Depot was searched along the inbound corridor, so the train leaves it
	 * heading towards A: orders start with A (load), then B (unload). */
	this->pending.depot_on_outbound = false;

	/* No signals while a single train is running: a lone PBS signal at the station
	 * exit adds nothing and can hold the train in front of its own platform. */
	AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "DEPOT_OK",
		"Depot @" + std::to_string(candidate_depot.base()) + " built. distA=" +
		std::to_string(DistanceManhattan(candidate_depot, this->pending.site_a)) + " distB=" +
		std::to_string(DistanceManhattan(candidate_depot, this->pending.site_b)));

	this->pending.stage = BuildStage::Signals;
	this->pending.path_index = 0;
	this->pending.next_step_tick = TimerGameTick::counter + 60;
	return true;
}

/* ----------------------------------------------------------------------------
 * 6.5 ONE-WAY PBS SIGNALS (AdmiralAI SignalPath equivalent)
 * ---------------------------------------------------------------------------- */

bool NeuralBuilder::BuildSignalsStage()
{
	AutoRestoreBackup cur_company(_current_company, this->pending.company);
	auto flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};

	/* AdmiralAI SignalPath: one-way PBS signals every ~50 tiles along the driven
	 * path. One-way means the train physically cannot drive backwards through
	 * them — the "reverses at stations" class of bugs dies here. Signals are
	 * placed on straight plain-rail tiles only, skipping platforms and the
	 * depot throat. */
	constexpr int SIGNAL_SPACING = 30; // in path tile indices

	int placed = 0;
	auto signal_corridor = [&](const std::vector<TileIndex> &path, const char *leg) {
		for (size_t i = 2; i + 2 < path.size(); i++) {
			if ((int)i % SIGNAL_SPACING != 0) continue;
			TileIndex t = path[i];
			const TileIndex p = path[i - 1];
			const TileIndex n = path[i + 1];

			/* Travel trackdir at t (colinear tiles so p distinguishes the side). */
			Trackdir td;
			if (TileX(p) == TileX(t)) td = (TileY(n) > TileY(t)) ? Trackdir::Y_SE : Trackdir::Y_NW;
			else                      td = (TileX(n) > TileX(t)) ? Trackdir::X_NE : Trackdir::X_SW;

			auto tile_dir_name = [&]() -> std::string {
				switch (td) {
					case Trackdir::X_NE: return "X_NE";
					case Trackdir::X_SW: return "X_SW";
					case Trackdir::Y_SE: return "Y_SE";
					case Trackdir::Y_NW: return "Y_NW";
					default: return "curve";
				}
			};

			const bool straight = (td == Trackdir::X_NE || td == Trackdir::X_SW || td == Trackdir::Y_SE || td == Trackdir::Y_NW);
			if (!straight) continue;
			if (GetTileType(t) != TileType::Railway) continue;
			if (HasSignals(t)) continue;

			/* Never put a signal right after a station or the depot throat: a train
			 * standing on the platform occupies that segment with its tail and
			 * deadlocks on its own red light. Keep clear of stations/depot. */
			auto too_close = [&](TileIndex a, TileIndex b) {
				return std::max(
					std::abs((int)TileX(a) - (int)TileX(b)),
					std::abs((int)TileY(a) - (int)TileY(b))) < 8;
			};
			TileIndex ta = this->pending.site_a, tb = this->pending.site_b, td_depot = this->pending.depot;
			if ((ta != INVALID_TILE && too_close(t, ta)) ||
				(tb != INVALID_TILE && too_close(t, tb)) ||
				(td_depot != INVALID_TILE && too_close(t, td_depot))) {
				continue;
			}

			/* Cycle table (script_rail.cpp:414-420): straight trackdirs running
			 * SW or NW need one cycle; NE or SE none. */
			uint8_t cycles = (td == Trackdir::X_SW || td == Trackdir::Y_NW) ? 1 : 0;

			UpdateSignalsInBuffer(); // global signal buffer must be empty here
			auto res = Command<Commands::BuildSignal>::Do(
				flags, t, TrackdirToTrack(td), SignalType::Path, SignalVariant::Electric,
				false, false, false, SignalType::Block, SignalType::Block, cycles, 0);
			UpdateSignalsInBuffer();
			if (!res.Succeeded()) {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SIGNAL_FAIL",
					std::string(leg) + " @" + std::to_string(t.base()) + " strid=" + std::to_string(res.GetErrorMessage().base()));
				continue;
			}
			placed++;

			/* Verify the signal actually faces the travel direction; if the cycle
			 * parity put it on the wrong side, flip and re-apply. */
			if (!HasSignalOnTrackdir(t, td)) {
				UpdateSignalsInBuffer();
				Command<Commands::RemoveSignal>::Do(flags, t, TrackdirToTrack(td));
				UpdateSignalsInBuffer();
				auto flip = Command<Commands::BuildSignal>::Do(
					flags, t, TrackdirToTrack(td), SignalType::Path, SignalVariant::Electric,
					false, false, false, SignalType::Block, SignalType::Block, cycles ^ 1, 0);
				UpdateSignalsInBuffer();
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SIGNAL_SIDE",
					std::string(leg) + " @" + std::to_string(t.base()) + " td=" + tile_dir_name() +
					" flip_ok=" + std::to_string(flip.Succeeded() && HasSignalOnTrackdir(t, td) ? 1 : 0));
			} else {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SIGNAL_PLACE",
					std::string(leg) + " @" + std::to_string(t.base()) + " td=" + tile_dir_name());
			}
		}
	};

	signal_corridor(this->pending.outbound_path, "A2B");
	signal_corridor(this->pending.inbound_path, "B2A");

	AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "SIGNALS_OK",
		std::to_string(placed) + " one-way PBS signals placed (spacing " + std::to_string(SIGNAL_SPACING) + " tiles).");

	this->pending.stage = BuildStage::Fleet;
	this->pending.next_step_tick = TimerGameTick::counter + 60;
	return true;
}

/* ----------------------------------------------------------------------------
 * 7. FLEET DEPLOYMENT & ORDERS (AdmiralAI TrainManager equivalent)
 * ---------------------------------------------------------------------------- */

bool NeuralBuilder::BuildFleetStage()
{
	AutoRestoreBackup cur_company(_current_company, this->pending.company);
	auto flags = DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Auto};

	Station *st_a = Station::GetByTile(this->pending.site_a);
	Station *st_b = Station::GetByTile(this->pending.site_b);
	if (st_a == nullptr || st_b == nullptr || this->pending.depot == INVALID_TILE) {
		this->pending.active = false;
		return false;
	}

	// Determine cargo produced by origin industry
	Industry *src_ind = Industry::GetIfValid(this->pending.origin_id);
	CargoType freight_cargo = this->pending.is_passenger ? GetCargoTypeByLabel(CT_PASSENGERS) : INVALID_CARGO;
	if (!this->pending.is_passenger && src_ind != nullptr) {
		for (const auto &p : src_ind->produced) {
			if (p.cargo != INVALID_CARGO) { freight_cargo = p.cargo; break; }
		}
	}

	// Pick locomotive and wagon matching the route's rail type BEFORE spending money
	EngineID loco = EngineID::Invalid();
	EngineID wagon = EngineID::Invalid();
	EngineID fallback_wagon = EngineID::Invalid();
	/* Candidate list: the first matching wagon is not always the one that can
	 * actually carry the cargo (the engine ignores the cargo asked for at
	 * build time when the wagon does not haul it). Keep several and try them
	 * one after another until the wagon has real capacity. */
	std::vector<EngineID> wagon_candidates;
	for (const Engine *e : Engine::IterateType(VehicleType::Train)) {
		if (!IsEngineBuildable(e->index, VehicleType::Train, this->pending.company)) continue;
		const auto &rvi = e->VehInfo<RailVehicleInfo>();
		if (!rvi.railtypes.Test(this->pending.rail_type)) continue;

		if (rvi.railveh_type != RailVehicleType::Wagon) {
			if (loco == EngineID::Invalid()) loco = e->index;
			continue;
		}
		/* A passenger coach has NO cargo capacity (passengers travel by a
		 * separate mechanism), so CanCarryCargo() is false for it and its
		 * refit mask stays empty. The cargo label is what the vehicle really
		 * transports, so judge it by that. */
		const CargoType default_cargo = e->GetDefaultCargoType();
		const CargoType label_cargo = GetCargoTypeByLabel(VehicleCargoLabel(e));
		/* A wagon without cargo capacity can never haul anything: the train
		 * stands at the platform for ever with an empty wagon. For freight we
		 * therefore insist on real capacity. */
		const bool passenger_wagon = (label_cargo == GetCargoTypeByLabel(CT_PASSENGERS));
		if (!passenger_wagon && !e->CanCarryCargo()) continue;
		const bool hauls_wanted = (freight_cargo != INVALID_CARGO) &&
			(default_cargo == freight_cargo || label_cargo == freight_cargo ||
			 GetUnionOfArticulatedRefitMasks(e->index, true).Test(freight_cargo));
		/* A wagon must actually be able to haul this cargo. Picking the first
		 * refittable wagon blindly launched coal trains with livestock vans,
		 * which then waited forever for cargo the origin never produces. */
		if (hauls_wanted) {
			if (wagon == EngineID::Invalid()) wagon = e->index;
			if (wagon_candidates.size() < 8) wagon_candidates.push_back(e->index);
		} else if (freight_cargo == INVALID_CARGO && e->CanCarryCargo() &&
				fallback_wagon == EngineID::Invalid()) {
			fallback_wagon = e->index;
		}
	}
	/* Never launch a bare locomotive: an exact cargo match is preferred,
	 * but any compatible cargo wagon beats an empty train. */
	if (wagon == EngineID::Invalid()) wagon = fallback_wagon;
	if (wagon_candidates.empty() && wagon != EngineID::Invalid()) wagon_candidates.push_back(wagon);

	if (loco == EngineID::Invalid() || wagon == EngineID::Invalid()) {
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "FLEET_FAIL",
			loco == EngineID::Invalid() ? "No compatible locomotive." : "No compatible wagon.");
		this->pending.active = false;
		return false;
	}

	// Buy locomotive
	/* Rail was laid on a 256x256 map: the treasury is usually drained when we
	 * get here. Take the maximum available loan so the train can actually be
	 * bought instead of leaving a beautiful empty loop. */
	Company *c = Company::Get(_current_company);
	if (c->money < 150000) {
		Command<Commands::IncreaseLoan>::Do(flags, LoanCommand::Max, 0);
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "LOAN",
			"money after loan=" + std::to_string((int)Company::Get(_current_company)->money.base()));
	}

	auto [c1, vid, cap1, m1, cg1] = Command<Commands::BuildVehicle>::Do(
		flags, this->pending.depot, loco, false, INVALID_CARGO, ClientID::Invalid);

	if (vid == VehicleID::Invalid()) {
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "FLEET_FAIL",
			"BuildVehicle loco failed. money=" + std::to_string((int)Company::Get(_current_company)->money.base()) +
			" engine=" + std::to_string(loco.base()) +
			" strid=" + std::to_string(c1.GetErrorMessage().base()));
		this->pending.active = false;
		return false;
	}

	// Buy wagons: fill the platform — one wagon per platform tile minus the loco.
	/* Wagons are shorter than a tile, so a 3-tile platform takes a loco plus
	 * four wagons. Size the consist by haul budget, not by platform tiles. */
	int want_wagons = std::clamp<int>((int)this->pending.platform_length + 1, 2, 5);
	/* A consist must never swallow the loop: cap it at a quarter of the
	 * perimeter so the train cannot run into its own tail on a tight ring. */
	{
		const int perimeter = (int)this->pending.outbound_path.size() +
			(int)this->pending.inbound_path.size();
		const int max_units = std::max<int>(2, perimeter / 4);
		want_wagons = std::min(want_wagons, max_units - 1);
	}
	int wagons_bought = 0;
	uint wagon_cap_total = 0;
	if (!wagon_candidates.empty()) {
		/* CmdBuildVehicle ignores the cargo asked for when the wagon cannot
		 * haul it: the wagon keeps its default cargo with zero capacity.
		 * Try the candidates one after another and keep the first one that
		 * comes with real capacity. */
		VehicleID tail = vid;
		size_t cand = 0;
		for (int w = 0; w < want_wagons; w++) {
			VehicleID wvid = VehicleID::Invalid();
			for (size_t k = 0; k < wagon_candidates.size() && wvid == VehicleID::Invalid(); k++) {
				const EngineID eng = wagon_candidates[(cand + k) % wagon_candidates.size()];
				auto [c2, cand_vid, m2, cg2, cc2] = Command<Commands::BuildVehicle>::Do(
					flags, this->pending.depot, eng, false, freight_cargo, ClientID::Invalid);
				if (cand_vid == VehicleID::Invalid()) continue;
				Vehicle *cv = Vehicle::GetIfValid(cand_vid);
				if (cv == nullptr) continue;
				/* The wagon may not carry the wanted cargo yet: refit it
				 * explicitly. CmdBuildVehicle silently keeps the default
				 * cargo when the wagon cannot take the requested one. */
				if (!this->pending.is_passenger && freight_cargo != INVALID_CARGO &&
						cv->cargo_type != freight_cargo) {
					auto [rcost, rmoney, rsubtype, rcap] = Command<Commands::RefitVehicle>::Do(
						flags, cand_vid, freight_cargo, 0, false, true, 1);
					cv = Vehicle::GetIfValid(cand_vid);
					AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "WAGON_REFIT",
						"veh=" + std::to_string(cand_vid.base()) +
						" want=" + std::to_string((int)freight_cargo) +
						" ok=" + std::to_string(rcost.Succeeded() ? 1 : 0) +
						" strid=" + std::to_string(rcost.GetErrorMessage().base()) +
						" cargo_now=" + std::to_string((cv != nullptr) ? (int)cv->cargo_type : -1) +
						" cap_now=" + std::to_string((cv != nullptr) ? (int)cv->cargo_cap : -1));
				}
				if (cv == nullptr) continue;
				if (cv->cargo_cap == 0 && !this->pending.is_passenger) {
					/* This wagon cannot haul the cargo: scrap it and try
					 * the next candidate. */
					AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "WAGON_SCRAP",
						"engine=" + std::to_string(eng.base()) +
						" cargo=" + std::to_string((int)cv->cargo_type) +
						" cap=0 (cannot haul " + std::to_string((int)freight_cargo) + ")");
					Command<Commands::SellVehicle>::Do(flags, cand_vid, false, false, ClientID::Invalid);
					continue;
				}
				wvid = cand_vid;
				cand = (cand + k + 1) % wagon_candidates.size();
			}
			if (wvid == VehicleID::Invalid()) {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "WAGON_FAIL",
					"no wagon with capacity for cargo " + std::to_string((int)freight_cargo));
				continue;
			}
			auto mv = Command<Commands::MoveRailVehicle>::Do(flags, wvid, tail, true);
			if (!mv.Succeeded()) {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "WAGON_FAIL",
					"MoveRailVehicle failed. strid=" + std::to_string(mv.GetErrorMessage().base()));
				continue;
			}
			/* The capacity is only settled once the wagon is coupled to the
			 * consist: check it here and scrap a useless wagon. */
			{
				Vehicle *wv = Vehicle::GetIfValid(wvid);
				if (wv != nullptr && wv->cargo_cap == 0 && !this->pending.is_passenger) {
					AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "WAGON_SCRAP",
						"coupled wagon has no capacity. cargo=" + std::to_string((int)wv->cargo_type));
					Command<Commands::SellVehicle>::Do(flags, wvid, false, false, ClientID::Invalid);
					continue;
				}
				if (wv != nullptr) wagon_cap_total += wv->cargo_cap;
			}
			tail = wvid;
			wagons_bought++;
		}
	}

	/* The engine ignores the cargo asked for at build time when the wagon
	 * cannot carry it: the wagon keeps its default cargo with zero capacity
	 * and the train stands at the platform for ever ("cap=0" in CONSIST_OK).
	 * Refit the consist explicitly to the cargo the line is built for. */
	if (!this->pending.is_passenger && freight_cargo != INVALID_CARGO) {
		Vehicle *v = Vehicle::GetIfValid(vid);
		if (v != nullptr && v->cargo_cap == 0) {
			auto [rfcost, rfmoney, rfsubtype, rfcap] = Command<Commands::RefitVehicle>::Do(flags, vid, freight_cargo, 0, false, false, 0);
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "REFIT",
				"veh=" + std::to_string(vid.base()) +
				" cargo=" + std::to_string((int)freight_cargo) +
				" ok=" + std::to_string(rfcost.Succeeded() ? 1 : 0) +
				" strid=" + std::to_string(rfcost.GetErrorMessage().base()) +
				" cap_now=" + std::to_string((int)(v->cargo_cap)));
		}
	}

	/* A consist that cannot carry anything stands at the platform for ever.
	 * Catch it here instead of watching an idle train in the log.
	 * NOTE: cargo_cap is the capacity of ONE vehicle; the locomotive has none,
	 * so the capacity of the whole train is the sum over the wagons. */
	{
		Vehicle *v = Vehicle::GetIfValid(vid);
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "CONSIST_OK",
			"veh=" + std::to_string(vid.base()) +
			" wagons=" + std::to_string(wagons_bought) +
			" cargo=" + std::to_string((int)freight_cargo) +
			" head_cargo_type=" + std::to_string((v != nullptr) ? (int)v->cargo_type : -1) +
			" wagon_cap_total=" + std::to_string(wagon_cap_total) +
			" pax=" + std::to_string(this->pending.is_passenger ? 1 : 0));
		if (!this->pending.is_passenger && wagon_cap_total == 0) {
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "FLEET_FAIL",
				"consist has no cargo capacity; the train would stand at the platform for ever.");
			this->pending.active = false;
			return false;
		}
	}

	// Orders: start with the station the train is heading to when leaving the depot.
	// Depot sits on the inbound (B->A) leg -> leave depot towards A: A (full load), then B (unload).
	// Reversing orders makes YAPF see the first target behind the locomotive and back up immediately.
	/* The order list must be CYCLIC. With only two orders the list ran out
	 * after the unload at B: ProcessOrders then fell back to "nothing" and
	 * the engine reversed on the spot ("order_check_reverse_train") or
	 * simply stood there. Four orders make the shuttle A->B->A->B forever.
	 * Every order is a GOTO_STATION, so the engine never has a reason to
	 * reverse at all. */
	Order order_first{}, order_second{}, order_third{}, order_fourth{};
	/* Load what is there instead of waiting for a full load: a line that
	 * serves a slow or minor industry would otherwise stand at the platform
	 * for thousands of ticks and the network would look dead. */
	const OrderLoadType load_type = OrderLoadType::LoadIfPossible;
	if (this->pending.depot_on_outbound) {
		order_first.MakeGoToStation(st_b->index);
		order_first.SetUnloadType(OrderUnloadType::Unload);
		order_second.MakeGoToStation(st_a->index);
		order_second.SetLoadType(load_type);
		order_third.MakeGoToStation(st_b->index);
		order_third.SetUnloadType(OrderUnloadType::Unload);
		order_fourth.MakeGoToStation(st_a->index);
		order_fourth.SetLoadType(load_type);
	} else {
		order_first.MakeGoToStation(st_a->index);
		order_first.SetLoadType(load_type);
		order_second.MakeGoToStation(st_b->index);
		order_second.SetUnloadType(OrderUnloadType::Unload);
		order_third.MakeGoToStation(st_a->index);
		order_third.SetLoadType(load_type);
		order_fourth.MakeGoToStation(st_b->index);
		order_fourth.SetUnloadType(OrderUnloadType::Unload);
	}
	/* The cargo is pinned on the loading order (see the refit below): a train
	 * parked at a station whose catchment also holds a farm must not wait for
	 * livestock forever.
	 * NOTE: the refit must NOT be set before the order is inserted: CmdInsertOrder
	 * rejects any order whose refit cargo is not CARGO_NO_REFIT (CMD_ERROR), which
	 * silently left the train with an empty order list. The refit is applied
	 * afterwards through Commands::OrderRefit. */
	CargoType refit_cargo = CARGO_NO_REFIT;
	if (!this->pending.is_passenger && freight_cargo != INVALID_CARGO) {
		refit_cargo = freight_cargo;
	}

	/* Insert the cyclic chain: A, B, A, B. */
	const Order orders[4] = {order_first, order_second, order_third, order_fourth};
	for (int i = 0; i < 4; i++) {
		auto ins = Command<Commands::InsertOrder>::Do(flags, vid, i, orders[i]);
		if (!ins.Succeeded()) {
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "ORDER_FAIL",
				"InsertOrder(" + std::to_string(i) + ") failed. strid=" + std::to_string(ins.GetErrorMessage().base()));
		}
	}

	/* Pin the cargo on the loading orders (0 and 2 for a depot on the
	 * inbound leg, 1 and 3 for a depot on the outbound leg). */
	if (refit_cargo != CARGO_NO_REFIT) {
		const VehicleOrderID load_indices[2] = {
			static_cast<VehicleOrderID>(this->pending.depot_on_outbound ? 1 : 0),
			static_cast<VehicleOrderID>(this->pending.depot_on_outbound ? 3 : 2)
		};
		for (VehicleOrderID load_index : load_indices) {
			auto rf = Command<Commands::OrderRefit>::Do(flags, vid, load_index, refit_cargo);
			if (!rf.Succeeded()) {
				AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "ORDER_FAIL",
					"OrderRefit failed. cargo=" + std::to_string((int)refit_cargo) +
					" idx=" + std::to_string((int)load_index) +
					" strid=" + std::to_string(rf.GetErrorMessage().base()));
			}
		}
	}

	/* Verify the order chain really landed: an empty order list means the train
	 * wanders the ring with no destination (order=OT_NOTHING in the telemetry). */
	{
		Vehicle *v = Vehicle::GetIfValid(vid);
		const int num_orders = (v != nullptr) ? (int)v->GetNumOrders() : 0;
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "ORDERS_OK",
			"veh=" + std::to_string(vid.base()) + " orders=" + std::to_string(num_orders) +
			" refit=" + std::to_string((int)refit_cargo) +
			" A=" + std::to_string(st_a->index.base()) +
			" B=" + std::to_string(st_b->index.base()) +
			" depot_on_outbound=" + std::to_string(this->pending.depot_on_outbound ? 1 : 0));
		if (num_orders < 4) {
			AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "FLEET_FAIL",
				"Order chain incomplete (" + std::to_string(num_orders) + " orders); aborting launch.");
			this->pending.active = false;
			return false;
		}
	}

	// Start train
	if (wagons_bought == 0) {
		AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "FLEET_FAIL", "No compatible wagon; refusing empty train.");
		this->pending.active = false;
		return false;
	}
	UpdateSignalsInBuffer(); // prevent _globset assert on vehicle start
	Command<Commands::StartStopVehicle>::Do(flags, vid, true);

	// Register active route tracker
	ActiveRouteTracker tracker;
	tracker.company = this->pending.company;
	tracker.train_id = vid;
	this->pending.train_id = vid;
	tracker.station_a = st_a->index;
	tracker.station_b = st_b->index;
	tracker.origin_id = this->pending.origin_id;
	tracker.dest_id = this->pending.dest_id;
	tracker.initial_company_revenue = Company::Get(this->pending.company)->cur_economy.income.base();
	tracker.start_tick = TimerGameTick::counter;
	tracker.verified_first_arrival = false;
	this->active_routes.push_back(tracker);

	AIThoughtLog::GetInstance().LogStep(this->pending.company.base(), "FLEET_OK",
		"Train #" + std::to_string(vid.base()) + " (" + std::to_string(wagons_bought) + " wagons) launched. Loop active.");

	/* Only now the pair counts as built: a failed pipeline must not poison the pair forever. */
	const bool pax = this->pending.is_passenger;
	const uint32_t p_lo = std::min(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
	const uint32_t p_hi = std::max(PairKeyId(this->pending.origin_id, pax), PairKeyId(this->pending.dest_id, pax));
	this->built_pairs.insert({p_lo, p_hi});
	this->built_route_count++;
	if (this->pending.is_passenger) {
		this->built_passenger_count++;
	} else {
		this->built_freight_count++;
	}

	this->pending.stage = BuildStage::Done;
	this->pending.active = false;
	return true;
}

void NeuralBuilder::AuditOperationalRoutes([[maybe_unused]] CompanyID company)
{
	this->AdvanceBuild();
}

bool NeuralBuilder::PlanStage()
{
	return true;
}
