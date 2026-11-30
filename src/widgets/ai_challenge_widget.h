/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file ai_challenge_widget.h Types related to the AI Challenge window widgets. */

#ifndef WIDGETS_AI_CHALLENGE_WIDGET_H
#define WIDGETS_AI_CHALLENGE_WIDGET_H

/** Widgets of the #AIChallengeWindow class. */
enum AIChallengeWidgets : WidgetID {
	WID_AICH_BACKGROUND,        ///< Window background panel.
	WID_AICH_SERVER_STATUS,     ///< Neural inference server status text.
	WID_AICH_SERVER_TOGGLE,     ///< Start/stop the embedded neural inference server.
	WID_AICH_MODEL_NAME,        ///< Currently selected model / engine description.
	WID_AICH_DECREASE_BOTS,     ///< Decrease number of AI competitors.
	WID_AICH_INCREASE_BOTS,     ///< Increase number of AI competitors.
	WID_AICH_BOT_COUNT,         ///< Number of AI competitors text.
	WID_AICH_DECREASE_INTERVAL, ///< Decrease competitor launch interval.
	WID_AICH_INCREASE_INTERVAL, ///< Increase competitor launch interval.
	WID_AICH_INTERVAL,          ///< Competitor launch interval text.
	WID_AICH_PERSONALITY,       ///< Cycle through personality presets.
	WID_AICH_LAUNCH,            ///< Launch the AI arena with current settings.
	WID_AICH_MEMORY_STATS,      ///< Experience memory statistics text.
	WID_AICH_LAST_DECISION,     ///< Last neural decision text.
};

#endif /* WIDGETS_AI_CHALLENGE_WIDGET_H */
