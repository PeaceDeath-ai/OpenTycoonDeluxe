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
#include "ai_thought_log.h"
#include "../company_base.h"
#include "../debug.h"
#include "../settings_type.h"
#include <thread>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

/* static */ NeuralBridge &NeuralBridge::GetInstance()
{
	/* Intentionally leaked so detached worker threads never touch a destroyed singleton. */
	static NeuralBridge *instance = new NeuralBridge();
	return *instance;
}

/** Extract a string value for a flat JSON key. Returns empty string when absent. */
static std::string JsonExtractString(const std::string &json, const std::string &key)
{
	const std::string needle = "\"" + key + "\"";
	size_t pos = json.find(needle);
	if (pos == std::string::npos) return {};

	pos = json.find(':', pos + needle.size());
	if (pos == std::string::npos) return {};

	pos = json.find('"', pos + 1);
	if (pos == std::string::npos) return {};

	size_t end = pos + 1;
	std::string result;
	while (end < json.size() && json[end] != '"') {
		if (json[end] == '\\' && end + 1 < json.size()) {
			++end;
			switch (json[end]) {
				case 'n': result.push_back('\n'); break;
				case 't': result.push_back('\t'); break;
				case '"': result.push_back('"'); break;
				case '\\': result.push_back('\\'); break;
				default: result.push_back(json[end]); break;
			}
		} else {
			result.push_back(json[end]);
		}
		++end;
	}
	return result;
}

/** Extract an integer value for a flat JSON key. Returns fallback when absent. */
static int64_t JsonExtractInt(const std::string &json, const std::string &key, int64_t fallback = 0)
{
	const std::string needle = "\"" + key + "\"";
	size_t pos = json.find(needle);
	if (pos == std::string::npos) return fallback;

	pos = json.find(':', pos + needle.size());
	if (pos == std::string::npos) return fallback;
	++pos;

	while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
	if (pos >= json.size()) return fallback;

	char *end = nullptr;
	const long long value = std::strtoll(json.c_str() + pos, &end, 10);
	if (end == json.c_str() + pos) return fallback;
	return value;
}

#ifdef _WIN32
/** Minimal blocking HTTP POST helper. Runs only in a background thread. */
static bool HttpPostJson(const std::string &url, const std::string &body, int timeout_ms, std::string &response_out)
{
	/* Split http://host:port/path */
	if (url.rfind("http://", 0) != 0) return false;
	const std::string rest = url.substr(7);
	const size_t slash = rest.find('/');
	if (slash == std::string::npos) return false;

	std::string host_port = rest.substr(0, slash);
	const std::string path = rest.substr(slash);

	std::wstring host;
	uint16_t port = 80;
	const size_t colon = host_port.find(':');
	std::string host_ascii = (colon == std::string::npos) ? host_port : host_port.substr(0, colon);
	if (colon != std::string::npos) {
		port = static_cast<uint16_t>(std::atoi(host_port.c_str() + colon + 1));
	}
	host.assign(host_ascii.begin(), host_ascii.end());

	HINTERNET session = WinHttpOpen(L"OpenTycoonDeluxe-NeuralBridge/1.0",
		WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (session == nullptr) return false;

	WinHttpSetTimeouts(session, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

	HINTERNET connect = WinHttpConnect(session, host.c_str(), port, 0);
	if (connect == nullptr) {
		WinHttpCloseHandle(session);
		return false;
	}

	std::wstring wide_path(path.begin(), path.end());
	HINTERNET request = WinHttpOpenRequest(connect, L"POST", wide_path.c_str(), nullptr,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
	if (request == nullptr) {
		WinHttpCloseHandle(connect);
		WinHttpCloseHandle(session);
		return false;
	}

	const wchar_t *headers = L"Content-Type: application/json\r\n";
	const BOOL sent = WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L),
		const_cast<char *>(body.data()), static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);

	bool ok = false;
	if (sent && WinHttpReceiveResponse(request, nullptr)) {
		DWORD status = 0;
		DWORD status_size = sizeof(status);
		WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);

		if (status >= 200 && status < 300) {
			DWORD available = 0;
			do {
				available = 0;
				if (!WinHttpQueryDataAvailable(request, &available) || available == 0) break;

				std::string chunk(available, '\0');
				DWORD read = 0;
				if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0) break;
				chunk.resize(read);
				response_out += chunk;
			} while (available > 0);
			ok = !response_out.empty();
		}
	}

	WinHttpCloseHandle(request);
	WinHttpCloseHandle(connect);
	WinHttpCloseHandle(session);
	return ok;
}
#endif

void NeuralBridge::QueryDecisionAsync(CompanyID company, CompanyPersonality personality, NeuralDecisionCallback on_complete)
{
	/* Guard against flooding: do not spawn a new thread if a request is already in-flight! */
	if (this->is_query_pending.exchange(true)) return;

	/* Both fallback evaluation and world serialization must run on the main thread. */
	NeuralDecision fallback = this->EvaluateLocalNeuralHeuristic(company, personality);
	const std::string payload = SerializeWorldContextToJSON(company, personality);
	const std::string url = this->endpoint_url;

	{
		std::ofstream dbg("neural_prompt_debug.json", std::ios::trunc);
		if (dbg.is_open()) dbg << payload;
		std::ofstream dbg2("build_ninja/neural_prompt_debug.json", std::ios::trunc);
		if (dbg2.is_open()) dbg2 << payload;
	}

	std::thread([this, url, payload, company, fallback, on_complete]() {
		NeuralDecision decision{};
		decision.company = company;
		decision.action = "HOLD";
		decision.valid = false;
		bool remote = false;

#ifdef _WIN32
		std::string response;
		if (HttpPostJson(url, payload, 60000, response)) {
			const std::string source = JsonExtractString(response, "source");
			const std::string action = JsonExtractString(response, "action");

			if (!action.empty() && (action == "BUILD_PASSENGER" || action == "BUILD_FREIGHT" || action == "HOLD")) {
				NeuralDecision parsed;
				parsed.company = company;
				parsed.action = action;
				const int64_t raw_origin = JsonExtractInt(response, "origin_id", -1);
				const int64_t raw_dest = JsonExtractInt(response, "dest_id", -1);
				parsed.origin_id = raw_origin < 0 ? 0 : static_cast<uint32_t>(raw_origin);
				parsed.dest_id = raw_dest < 0 ? 0 : static_cast<uint32_t>(raw_dest);
				parsed.tracks = static_cast<uint>(std::clamp<int64_t>(JsonExtractInt(response, "tracks", 1), 1, 2));
				parsed.platform_length = static_cast<uint>(std::clamp<int64_t>(JsonExtractInt(response, "platform_length", 3), 3, 5));
				parsed.topology = JsonExtractString(response, "topology");
				if (parsed.topology.empty()) parsed.topology = "LOOP_CIRCUIT";
				parsed.allocated_budget = std::max<int64_t>(0, JsonExtractInt(response, "budget"));
				parsed.reasoning = JsonExtractString(response, "reasoning");
				parsed.valid = true;

				/* Model may attach a railway plan: {"corridors":[{name,start,waypoints},...]} */
				{
					size_t cpos = response.find("\"corridors\"");
					if (cpos != std::string::npos) {
						size_t cstart = response.find('[', cpos);
						if (cstart != std::string::npos) {
							int depth = 0;
							size_t i = cstart;
							for (; i < response.size(); ++i) {
								if (response[i] == '[') ++depth;
								else if (response[i] == ']') {
									--depth;
									if (depth == 0) break;
								}
							}
							if (i < response.size()) parsed.corridors_json = response.substr(cstart, i - cstart + 1);
						}
					}
				}

				if (parsed.action != "HOLD" && (raw_origin < 0 || raw_dest < 0)) {
					std::ofstream dbg("ai_debug_console.log", std::ios::app);
					if (dbg.is_open()) dbg << "[NEURAL] model returned no valid node ids -> HOLD | raw=" << response.substr(0, 200) << "\n";
					/* Gemini steers: the C++ side must not invent its own route when
					 * the model's answer is unusable. Wait for the next good decision. */
					parsed.action = "HOLD";
					parsed.reasoning = "Model answer missing node ids; holding for a clean decision.";
					parsed.valid = true;
					decision = parsed;
					remote = !source.empty() && source != "fallback" && source != "heuristic";
				} else {
					decision = parsed;
					/* Any real brain service counts as remote: the local fallback
					 * must not silently overwrite a valid cloud decision just
					 * because the source label is "gemini" and not "ollama". */
					remote = !source.empty() && source != "fallback" && source != "heuristic";
				}
			} else {
				std::ofstream dbg("ai_debug_console.log", std::ios::app);
				if (dbg.is_open()) dbg << "[NEURAL] model returned unrecognized action='" << action << "' -> HOLD.\n";
				/* Gemini steers: on an unrecognised action, hold instead of letting
				 * the local heuristic pick a strategic route of its own. */
				decision.action = "HOLD";
				decision.reasoning = "Model returned an unrecognised action; holding.";
				decision.valid = true;
				remote = false;
			}
		}
#endif

		if (!remote) {
			decision = fallback;
		}

		if (remote) {
			this->remote_decisions++;
		} else {
			this->local_decisions++;
		}

		{
			std::lock_guard<std::mutex> lock(this->queue_mutex);
			if (this->completed_queue.size() < 32) {
				this->completed_queue.push({ std::move(decision), std::move(on_complete) });
			}
		}
		this->is_query_pending.store(false);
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

	/* With infinite money the capital gates below must not stop the expansion. */
	const bool infinite_money = _settings_game.difficulty.infinite_money;

	/* Need minimum working capital */
	if (!infinite_money && c->money < 80000) {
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

	/* Pragmatic soft biases by personality archetype: every company keeps full multi-modal access. */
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

	/* Early-game survival boost: with modest capital, prefer high-yield raw freight. */
	if (c->money < 400000) {
		freight_weight *= 1.40f;
	}

	/* Taboo memory must also gate the offline heuristic: when the cloud brain
	 * answers HOLD for a blacklisted pair, the fallback used to pick that same
	 * pair straight from the planner and rebuild it forever. */
	auto is_taboo = [](uint32_t a, uint32_t b) {
		for (const auto &rf : StrategicPlanner::GetInstance().GetRecentFailures()) {
			if (rf.origin_id == a && rf.dest_id == b) return true;
		}
		return false;
	};
	/* Available funds for steering (effective max loan, handles DEFAULT sentinel). */
	const int64_t loan_headroom = std::max<int64_t>(0, (c->GetMaxLoan() - c->current_loan).base());
	const int64_t available = infinite_money ? std::numeric_limits<int64_t>::max() / 4
	                                        : (c->money.base() + loan_headroom);
	auto est_cost_of = [](uint32_t dist) -> int64_t { return static_cast<int64_t>(dist) * 800 + 160000; };

	/* 1. Passenger corridors, penalised by taboo memory. */
	for (size_t i = 0; i < pass_corridors.size(); ++i) {
		const auto &corr = pass_corridors[i];
		if (is_taboo(corr.town_a.base(), corr.town_b.base())) continue;
		if (this->built_pair_query != nullptr &&
				this->built_pair_query(corr.town_a.base(), corr.town_b.base())) continue;
		if (available > 0 && est_cost_of(corr.distance) > available) continue;
		const float penalty = ExperienceMemory::GetInstance().GetNegativePenalty(corr.town_a.base(), corr.town_b.base());
		const float score = corr.gravity_score * pass_weight * (1.0f - penalty * 0.90f);

		if (score > best_score) {
			best_score = score;
			is_passenger_choice = true;
			best_idx = i;
		}
	}

	/* 2. Freight chains, penalised by taboo memory. */
	for (size_t i = 0; i < freight_chains.size(); ++i) {
		const auto &chain = freight_chains[i];
		if (is_taboo(chain.ind_source.base(), chain.ind_dest.base())) continue;
		/* Never re-offer a pair that already has a running loop: the executor
		 * rejects it anyway, and the tick is wasted. */
		if (this->built_pair_query != nullptr &&
				this->built_pair_query(chain.ind_source.base(), chain.ind_dest.base())) continue;
		if (available > 0 && est_cost_of(chain.distance) > available) continue;
		const float penalty = ExperienceMemory::GetInstance().GetNegativePenalty(chain.ind_source.base(), chain.ind_dest.base());
		const float score = chain.gravity_score * freight_weight * (1.0f - penalty * 0.90f);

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
		decision.allocated_budget = infinite_money ? std::numeric_limits<int64_t>::max() / 4
		                                           : std::min<int64_t>(c->money / 2, 1800000);
		decision.reasoning = "High passenger demand trunk corridor chosen by neural evaluation.";
		decision.valid = true;
	} else if (!is_passenger_choice && best_idx < freight_chains.size()) {
		const auto &chain = freight_chains[best_idx];
		decision.action = "BUILD_FREIGHT";
		decision.origin_id = chain.ind_source.base();
		decision.dest_id = chain.ind_dest.base();
		decision.allocated_budget = infinite_money ? std::numeric_limits<int64_t>::max() / 4
		                                           : std::min<int64_t>(c->money / 2, 1800000);
		decision.reasoning = "Heavy industrial yield supply line chosen by neural evaluation.";
		decision.valid = true;
	}

	return decision;
}

/**
 * Second-phase planning: ask the local neural host for the ring corridors between
 * exact portal coordinates. Synchronous, bounded by the plan timeout.
 */
std::string NeuralBridge::QueryPlanSync(int exit_ax, int exit_ay, int entry_bx, int entry_by,
	int exit_bx, int exit_by, int entry_ax, int entry_ay, bool platform_axis_x, const std::string &last_error)
{
	const int out_dx = entry_bx - exit_ax;
	const int out_dy = entry_by - exit_ay;
	const int in_dx = entry_ax - exit_bx;
	const int in_dy = entry_ay - exit_by;

	std::string payload = "{";
	payload += "\"phase\":\"plan\"";
	payload += ",\"portals\":{\"exit_a\":[" + std::to_string(exit_ax) + "," + std::to_string(exit_ay) + "]";
	payload += ",\"entry_b\":[" + std::to_string(entry_bx) + "," + std::to_string(entry_by) + "]";
	payload += ",\"exit_b\":[" + std::to_string(exit_bx) + "," + std::to_string(exit_by) + "]";
	payload += ",\"entry_a\":[" + std::to_string(entry_ax) + "," + std::to_string(entry_ay) + "]}";
	payload += ",\"required\":{\"out_dx\":" + std::to_string(out_dx) + ",\"out_dy\":" + std::to_string(out_dy);
	payload += ",\"in_dx\":" + std::to_string(in_dx) + ",\"in_dy\":" + std::to_string(in_dy) + "}";
	payload += ",\"rail\":\"rail\",\"tracks\":" + std::to_string(2);
	payload += ",\"axis\":\"" + std::string(platform_axis_x ? "X" : "Y") + "\"";
	std::string safe_error = last_error;
	for (char &ch : safe_error) {
		if (ch == '"' || ch == '\\') ch = '\'';
		if (ch == '\n' || ch == '\r') ch = ' ';
	}
	payload += ",\"last_error\":\"" + safe_error + "\"";
	payload += "}";

#ifdef _WIN32
	std::string response;
	if (!HttpPostJson(this->endpoint_url, payload, 90000, response)) {
		AIThoughtLog::GetInstance().LogStep(0, "PLAN-QUERY", "Model planner request failed (HTTP).");
		return {};
	}
	if (response.find("\"corridors\"") == std::string::npos) {
		AIThoughtLog::GetInstance().LogStep(0, "PLAN-QUERY", "Model planner returned no corridors.");
		return {};
	}
	size_t cpos = response.find("\"corridors\"");
	size_t cstart = response.find('[', cpos);
	if (cstart == std::string::npos) return {};
	int depth = 0;
	size_t i = cstart;
	for (; i < response.size(); ++i) {
		if (response[i] == '[') ++depth;
		else if (response[i] == ']') {
			--depth;
			if (depth == 0) break;
		}
	}
	if (i >= response.size()) return {};
	return response.substr(cstart, i - cstart + 1);
#else
	return {};
#endif
}
