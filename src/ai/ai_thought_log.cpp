/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file ai_thought_log.cpp Implementation of the AI thought log singleton. */

#include "../stdafx.h"
#include "ai_thought_log.h"
#include "../timer/timer_game_tick.h"
#include <fstream>

/* static */ AIThoughtLog &AIThoughtLog::GetInstance()
{
	static AIThoughtLog instance;
	return instance;
}

void AIThoughtLog::Record(const AIThoughtRecord &rec)
{
	this->log.push_back(rec);
	if (this->log.size() > MAX_LOG) {
		this->log.erase(this->log.begin());
	}

	std::ofstream out("ai_debug_console.log", std::ios::app);
	if (out.is_open()) {
		out << "[T+" << rec.tick << "] C" << rec.company_id
		    << " [" << rec.stage << "] " << rec.action
		    << " (" << rec.origin_id << "->" << rec.dest_id << ")"
		    << " | " << rec.details << " | " << rec.reasoning << "\n";
	}
	std::ofstream out2("build_ninja/ai_debug_console.log", std::ios::app);
	if (out2.is_open()) {
		out2 << "[T+" << rec.tick << "] C" << rec.company_id
		     << " [" << rec.stage << "] " << rec.action
		     << " (" << rec.origin_id << "->" << rec.dest_id << ")"
		     << " | " << rec.details << " | " << rec.reasoning << "\n";
	}
}

void AIThoughtLog::LogStep(uint32_t company_id, const std::string &stage, const std::string &details)
{
	AIThoughtRecord rec;
	rec.tick = TimerGameTick::counter;
	rec.company_id = company_id;
	rec.stage = stage;
	rec.action = "STEP";
	rec.details = details;
	this->Record(rec);
}