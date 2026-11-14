/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file ai_thought_log_gui.cpp The AI thought log window. */

#include "../stdafx.h"
#include "../error.h"
#include "../company_base.h"
#include "../gfx_func.h"
#include "../widget_type.h"
#include "../window_func.h"
#include "../strings_func.h"
#include "ai_thought_log.h"
#include "../widgets/ai_widget.h"
#include "table/strings.h"

static constexpr std::initializer_list<NWidgetPart> _nested_ai_thought_log_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Mauve),
		NWidget(WWT_CAPTION, Colours::Mauve), SetStringTip(STR_AI_THOUGHT_LOG_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Mauve, WID_AITL_BACKGROUND),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_MATRIX, Colours::Mauve, WID_AITL_LIST), SetMinimalSize(600, 200), SetFill(1, 1), SetMatrixDataTip(1, 8, STR_JUST_RAW_STRING),
			NWidget(NWID_VSCROLLBAR, Colours::Mauve, WID_AITL_SCROLLBAR),
		EndContainer(),
	EndContainer(),
};

static WindowDesc _ai_thought_log_desc(
	WindowPosition::Center, {}, 0, 0,
	WindowClass::AiThoughtLog, WindowClass::None,
	{},
	_nested_ai_thought_log_widgets
);

struct AIThoughtLogWindow : Window {
	Scrollbar *vscroll = nullptr;
	int line_height = 0;

	AIThoughtLogWindow() : Window(_ai_thought_log_desc)
	{
		this->InitNested(0);
		this->vscroll = this->GetScrollbar(WID_AITL_SCROLLBAR);
		this->line_height = GetCharacterHeight(FontSize::Normal);
		this->vscroll->SetCapacity(1);
		this->InvalidateData();
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		if (widget == WID_AITL_LIST) {
			this->line_height = GetCharacterHeight(FontSize::Normal) + padding.height;
			fill.height = resize.height = this->line_height;
			size.height = 10 * this->line_height;
		}
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		const auto &log = AIThoughtLog::GetInstance().GetLog();
		if (this->vscroll != nullptr) {
			this->vscroll->SetCount(static_cast<int>(log.size()));
		}
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget != WID_AITL_LIST) {
			this->Window::DrawWidget(r, widget);
			return;
		}

		Rect tr = r.Shrink(WidgetDimensions::scaled.matrix);
		const auto &log = AIThoughtLog::GetInstance().GetLog();
		if (this->vscroll == nullptr || log.empty()) return;

		int pos = this->vscroll->GetPosition();
		int capacity = this->vscroll->GetCapacity();
		if (capacity <= 0) capacity = 1;

		for (int i = 0; i < capacity; i++) {
			int idx = pos + i;
			if (idx < 0 || idx >= static_cast<int>(log.size())) break;

			const auto &rec = log[idx];
			std::string text = "[T+" + std::to_string(rec.tick) + "] C" + std::to_string(rec.company_id) +
				" [" + rec.stage + "] " + rec.action +
				(rec.origin_id != 0 ? (" (" + std::to_string(rec.origin_id) + "->" + std::to_string(rec.dest_id) + ")") : "") +
				(!rec.details.empty() ? (" | " + rec.details) : "") +
				(!rec.reasoning.empty() ? (" | " + rec.reasoning) : "");
			DrawString(tr, text);
			tr.top += this->line_height;
		}
	}

	void OnRealtimeTick(uint delta_ms) override
	{
		if (delta_ms < 500) return;
		this->SetDirty();
	}
};

void ShowAIThoughtLogWindow()
{
	if (BringWindowToFrontById(WindowClass::AiThoughtLog, 0) != nullptr) return;
	new AIThoughtLogWindow();
}