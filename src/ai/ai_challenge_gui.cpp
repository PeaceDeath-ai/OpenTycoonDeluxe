/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file ai_challenge_gui.cpp The AI Challenge arena: neural competitors, model server and learning memory. */

#include "../stdafx.h"
#include "../error.h"
#include "../company_base.h"
#include "../company_cmd.h"
#include "../command_func.h"
#include "../settings_func.h"
#include "../strings_func.h"
#include "../window_func.h"

#include "ai_challenge_gui.h"
#include "experience_memory.h"
#include "neural_bridge.h"
#include "neural_builder.h"
#include "neural_context.h"
#include "neural_server_mgr.h"

#include "../widgets/ai_challenge_widget.h"

#include "table/strings.h"

#include "../safeguards.h"

/** Widget layout of the AI Challenge arena window. */
static constexpr std::initializer_list<NWidgetPart> _nested_ai_challenge_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Mauve),
		NWidget(WWT_CAPTION, Colours::Mauve), SetStringTip(STR_AI_CHALLENGE_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Mauve, WID_AICH_BACKGROUND), SetMinimalSize(420, 0),
		NWidget(NWID_VERTICAL), SetPIP(0, WidgetDimensions::unscaled.vsep_wide, 0), SetPadding(WidgetDimensions::unscaled.sparse),
			NWidget(WWT_FRAME, Colours::Mauve), SetStringTip(STR_AI_CHALLENGE_SERVER_FRAME), SetPIP(0, WidgetDimensions::unscaled.vsep_normal, 0),
				NWidget(WWT_TEXT, Colours::Invalid, WID_AICH_SERVER_STATUS), SetFill(1, 0),
				NWidget(WWT_TEXT, Colours::Invalid, WID_AICH_MODEL_NAME), SetFill(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Yellow, WID_AICH_SERVER_TOGGLE), SetFill(1, 0), SetStringTip(STR_AI_CHALLENGE_SERVER_START, STR_AI_CHALLENGE_SERVER_START_TOOLTIP),
			EndContainer(),
			NWidget(WWT_FRAME, Colours::Mauve), SetStringTip(STR_AI_CHALLENGE_BOTS_FRAME), SetPIP(0, WidgetDimensions::unscaled.vsep_normal, 0),
				NWidget(NWID_HORIZONTAL), SetPIP(0, WidgetDimensions::unscaled.hsep_wide, 0),
					NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
						NWidget(WWT_PUSHARROWBTN, Colours::Yellow, WID_AICH_DECREASE_BOTS), SetArrowWidgetTypeTip(ArrowWidgetType::Decrease),
						NWidget(WWT_PUSHARROWBTN, Colours::Yellow, WID_AICH_INCREASE_BOTS), SetArrowWidgetTypeTip(ArrowWidgetType::Increase),
					EndContainer(),
					NWidget(WWT_TEXT, Colours::Invalid, WID_AICH_BOT_COUNT), SetFill(1, 0),
				EndContainer(),
				NWidget(NWID_HORIZONTAL), SetPIP(0, WidgetDimensions::unscaled.hsep_wide, 0),
					NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
						NWidget(WWT_PUSHARROWBTN, Colours::Yellow, WID_AICH_DECREASE_INTERVAL), SetArrowWidgetTypeTip(ArrowWidgetType::Decrease),
						NWidget(WWT_PUSHARROWBTN, Colours::Yellow, WID_AICH_INCREASE_INTERVAL), SetArrowWidgetTypeTip(ArrowWidgetType::Increase),
					EndContainer(),
					NWidget(WWT_TEXT, Colours::Invalid, WID_AICH_INTERVAL), SetFill(1, 0),
				EndContainer(),
				NWidget(WWT_PUSHTXTBTN, Colours::Yellow, WID_AICH_PERSONALITY), SetFill(1, 0), SetStringTip(STR_AI_CHALLENGE_PERSONALITY, STR_AI_CHALLENGE_PERSONALITY),
				NWidget(WWT_PUSHTXTBTN, Colours::Yellow, WID_AICH_LAUNCH), SetFill(1, 0), SetStringTip(STR_AI_CHALLENGE_LAUNCH, STR_AI_CHALLENGE_LAUNCH_TOOLTIP),
			EndContainer(),
			NWidget(WWT_FRAME, Colours::Mauve), SetStringTip(STR_AI_CHALLENGE_MEMORY_FRAME), SetPIP(0, WidgetDimensions::unscaled.vsep_normal, 0),
				NWidget(WWT_TEXT, Colours::Invalid, WID_AICH_MEMORY_STATS), SetFill(1, 0),
				NWidget(WWT_TEXT, Colours::Invalid, WID_AICH_LAST_DECISION), SetFill(1, 0),
			EndContainer(),
		EndContainer(),
	EndContainer(),
};

/** Window description of the AI Challenge arena. */
static WindowDesc _ai_challenge_desc(
	WindowPosition::Center, {}, 0, 0,
	WindowClass::AiChallenge, WindowClass::None,
	{},
	_nested_ai_challenge_widgets
);

/** The AI Challenge arena window. */
struct AIChallengeWindow : Window {
private:
	size_t cached_decisions = 0;
	size_t cached_failures = 0;
	size_t cached_taboo = 0;
	std::string cached_last_decision;

public:
	AIChallengeWindow() : Window(_ai_challenge_desc)
	{
		this->InitNested(0);
		/* Make sure the neural host is alive as soon as the arena is opened. */
		NeuralServerManager::GetInstance().StartServer();
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		switch (widget) {
			case WID_AICH_SERVER_STATUS:
				if (NeuralServerManager::GetInstance().IsServerRunning()) {
					return GetString(STR_AI_CHALLENGE_SERVER_ONLINE, static_cast<uint64_t>(NeuralServerManager::GetInstance().GetPort()));
				}
				return GetString(STR_AI_CHALLENGE_SERVER_OFFLINE);

			case WID_AICH_SERVER_TOGGLE:
				return GetString(NeuralServerManager::GetInstance().IsServerRunning() ?
					STR_AI_CHALLENGE_SERVER_STOP : STR_AI_CHALLENGE_SERVER_START);

			case WID_AICH_MODEL_NAME:
				return GetString(STR_AI_CHALLENGE_MODEL, NeuralServerManager::GetInstance().GetEngineDescription());

			case WID_AICH_BOT_COUNT:
				return GetString(STR_AI_CHALLENGE_BOT_COUNT, GetGameSettings().difficulty.max_no_competitors);

			case WID_AICH_INTERVAL:
				return GetString(STR_AI_CHALLENGE_INTERVAL, GetGameSettings().difficulty.competitors_interval);

			case WID_AICH_PERSONALITY: {
				StringID preset = STR_AI_CHALLENGE_PRESET_MIXED;
				switch (GetAIPersonalityPreset()) {
					case AIPersonalityPreset::Passenger:  preset = STR_AI_CHALLENGE_PRESET_PASSENGER; break;
					case AIPersonalityPreset::Freight:    preset = STR_AI_CHALLENGE_PRESET_FREIGHT; break;
					case AIPersonalityPreset::Balanced:   preset = STR_AI_CHALLENGE_PRESET_BALANCED; break;
					case AIPersonalityPreset::Aggressive: preset = STR_AI_CHALLENGE_PRESET_AGGRESSIVE; break;
					case AIPersonalityPreset::Mixed:
					default: break;
				}
				return GetString(STR_AI_CHALLENGE_PERSONALITY, GetString(preset));
			}

			case WID_AICH_MEMORY_STATS:
				return GetString(STR_AI_CHALLENGE_MEMORY_STATS,
					static_cast<uint64_t>(ExperienceMemory::GetInstance().GetTotalDecisions()),
					static_cast<uint64_t>(ExperienceMemory::GetInstance().GetFailureCount()),
					static_cast<uint64_t>(ExperienceMemory::GetInstance().GetTabooCount()));

			case WID_AICH_LAST_DECISION:
				return GetString(STR_AI_CHALLENGE_LAST_DECISION, NeuralBuilder::GetInstance().GetLastDecisionText());

			default:
				return this->Window::GetWidgetString(widget, stringid);
		}
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		switch (widget) {
			case WID_AICH_SERVER_STATUS:
			case WID_AICH_MODEL_NAME:
			case WID_AICH_BOT_COUNT:
			case WID_AICH_INTERVAL:
			case WID_AICH_MEMORY_STATS:
			case WID_AICH_LAST_DECISION:
				size.height = std::max<uint>(size.height, static_cast<uint>(GetCharacterHeight(FontSize::Normal)));
				break;
			default:
				break;
		}
	}

	void OnRealtimeTick(uint delta_ms) override
	{
		if (delta_ms < 250) return;

		const size_t decisions = ExperienceMemory::GetInstance().GetTotalDecisions();
		const size_t failures = ExperienceMemory::GetInstance().GetFailureCount();
		const size_t taboo = ExperienceMemory::GetInstance().GetTabooCount();
		const std::string &last = NeuralBuilder::GetInstance().GetLastDecisionText();

		if (decisions != this->cached_decisions || failures != this->cached_failures ||
				taboo != this->cached_taboo || last != this->cached_last_decision) {
			this->cached_decisions = decisions;
			this->cached_failures = failures;
			this->cached_taboo = taboo;
			this->cached_last_decision = last;
			this->SetDirty();
		}
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_AICH_SERVER_TOGGLE:
				if (NeuralServerManager::GetInstance().IsServerRunning()) {
					NeuralServerManager::GetInstance().StopServer();
				} else {
					NeuralServerManager::GetInstance().StartServer();
				}
				this->SetDirty();
				break;

			case WID_AICH_DECREASE_BOTS: {
				const int value = std::max(0, GetGameSettings().difficulty.max_no_competitors - 1);
				IConsoleSetSetting("difficulty.max_no_competitors", value);
				this->SetDirty();
				break;
			}

			case WID_AICH_INCREASE_BOTS: {
				const int value = std::min<int>(MAX_COMPANIES - 1, GetGameSettings().difficulty.max_no_competitors + 1);
				IConsoleSetSetting("difficulty.max_no_competitors", value);
				this->SetDirty();
				break;
			}

			case WID_AICH_DECREASE_INTERVAL: {
				const int value = std::max(0, GetGameSettings().difficulty.competitors_interval - 1);
				IConsoleSetSetting("difficulty.competitors_interval", value);
				this->SetDirty();
				break;
			}

			case WID_AICH_INCREASE_INTERVAL: {
				const int value = std::min(60, GetGameSettings().difficulty.competitors_interval + 1);
				IConsoleSetSetting("difficulty.competitors_interval", value);
				this->SetDirty();
				break;
			}

			case WID_AICH_PERSONALITY: {
				AIPersonalityPreset preset = GetAIPersonalityPreset();
				switch (preset) {
					case AIPersonalityPreset::Mixed:      preset = AIPersonalityPreset::Passenger; break;
					case AIPersonalityPreset::Passenger:  preset = AIPersonalityPreset::Freight; break;
					case AIPersonalityPreset::Freight:    preset = AIPersonalityPreset::Balanced; break;
					case AIPersonalityPreset::Balanced:   preset = AIPersonalityPreset::Aggressive; break;
					case AIPersonalityPreset::Aggressive: preset = AIPersonalityPreset::Mixed; break;
				}
				SetAIPersonalityPreset(preset);
				this->SetDirty();
				break;
			}

			case WID_AICH_LAUNCH: {
				const int wanted = std::max(1, static_cast<int>(GetGameSettings().difficulty.max_no_competitors));

				/* Make sure the arena is not waiting for a lazy interval before the first rival appears. */
				if (GetGameSettings().difficulty.competitors_interval == 0) {
					IConsoleSetSetting("difficulty.competitors_interval", 1);
				}

				for (int i = 0; i < wanted; i++) {
					Command<Commands::CompanyControl>::Post(CompanyCtrlAction::NewAI, CompanyID::Invalid(),
						CompanyRemoveReason::None, ClientID::Invalid);
				}

				ShowErrorMessage(GetEncodedString(STR_AI_CHALLENGE_LAUNCHED, static_cast<uint64_t>(wanted)), {}, WarningLevel::Info);
				this->SetDirty();
				break;
			}

			default:
				break;
		}
	}
};

/**
 * Open the AI Challenge arena window, reusing an existing one when already present.
 */
void ShowAIChallengeWindow()
{
	if (BringWindowToFrontById(WindowClass::AiChallenge, 0) != nullptr) return;
	new AIChallengeWindow();
}
