#include "editor/ui/ui.hpp"

#include <imgui_internal.h> // ArrowButtonEx (sized arrow buttons)
#include <raylib.h>
#include <extras/FA6FreeSolidFontData.h>

#include <algorithm>
#include <cfloat>
#include <cstdio>

namespace editor::ui {

	namespace {

		constexpr const char* kFontPath = "assets/fonts/Roboto-Regular.ttf";

		// Icons are rasterized slightly smaller than the text (sizes of merged
		// fonts are relative to the main font's) and get a minimum advance, so a
		// column of different icons still lines up.
		constexpr float kIconSize = 13.0f;
		constexpr float kIconAdvance = 17.0f;

		struct KindColors { ImVec4 normal, hovered, active, text; };

		KindColors kind_colors(Kind kind) {
			using namespace col;
			switch (kind) {
			case Kind::Primary: return { accent, accent_hover, accent_active, ImVec4(1, 1, 1, 1) };
			case Kind::Success: return { success, ImVec4(0.235f, 0.714f, 0.427f, 1.0f), ImVec4(0.169f, 0.553f, 0.325f, 1.0f), ImVec4(1, 1, 1, 1) };
			case Kind::Danger:  return { danger, ImVec4(0.906f, 0.369f, 0.400f, 1.0f), ImVec4(0.761f, 0.239f, 0.267f, 1.0f), ImVec4(1, 1, 1, 1) };
			case Kind::Warning: return { warning, ImVec4(0.925f, 0.702f, 0.290f, 1.0f), ImVec4(0.784f, 0.557f, 0.169f, 1.0f), ImVec4(0.10f, 0.08f, 0.04f, 1.0f) };
			// Neutral kinds keep the current text color, so callers can tint it.
			case Kind::Ghost:   return { ImVec4(0, 0, 0, 0), ImVec4(1, 1, 1, 0.07f), ImVec4(1, 1, 1, 0.11f),
										 ImGui::GetStyleColorVec4(ImGuiCol_Text) };
			case Kind::Secondary:
			default:            return { ImGui::GetStyleColorVec4(ImGuiCol_Button), ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered),
										 ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive), ImGui::GetStyleColorVec4(ImGuiCol_Text) };
			}
		}

	} // namespace

	// =====================================================================
	// SETUP
	// =====================================================================

	void load_fonts() {
		ImGuiIO& io = ImGui::GetIO();

		ImFont* font = nullptr;
		if (FileExists(kFontPath)) {
			ImFontConfig cfg;
			font = io.Fonts->AddFontFromFileTTF(kFontPath, kFontSize, &cfg);
		}
		if (!font) {
			ImFontConfig cfg;
			cfg.SizePixels = kFontSize;
			font = io.Fonts->AddFontDefaultVector(&cfg);
		}

		ImFontConfig icons;
		icons.MergeMode = true;
		icons.PixelSnapH = true;
		icons.GlyphMinAdvanceX = kIconAdvance;
		io.Fonts->AddFontFromMemoryCompressedTTF(fa_solid_900_compressed_data, (int)fa_solid_900_compressed_size, kIconSize, &icons);

		io.FontDefault = font;
	}

	float ui_scale() { return ImGui::GetStyle().FontScaleMain; }

	void set_ui_scale(float scale) {
		ImGui::GetStyle().FontScaleMain = std::clamp(scale, 0.5f, 3.0f);
	}

	void apply_theme() {
		ImGuiStyle& s = ImGui::GetStyle();
		ImVec4* c = s.Colors;
		using namespace col;
		const ImVec4 none(0.0f, 0.0f, 0.0f, 0.0f);

		c[ImGuiCol_Text] = text;
		c[ImGuiCol_TextDisabled] = text_faint;
		c[ImGuiCol_WindowBg] = panel;
		c[ImGuiCol_ChildBg] = none;
		c[ImGuiCol_PopupBg] = ImVec4(0.141f, 0.141f, 0.169f, 0.98f);
		c[ImGuiCol_Border] = border;
		c[ImGuiCol_BorderShadow] = none;
		c[ImGuiCol_FrameBg] = field;
		c[ImGuiCol_FrameBgHovered] = field_hover;
		c[ImGuiCol_FrameBgActive] = field_active;
		c[ImGuiCol_TitleBg] = chrome;
		c[ImGuiCol_TitleBgActive] = chrome;
		c[ImGuiCol_TitleBgCollapsed] = chrome;
		c[ImGuiCol_MenuBarBg] = chrome;
		c[ImGuiCol_ScrollbarBg] = none;
		c[ImGuiCol_ScrollbarGrab] = ImVec4(0.255f, 0.255f, 0.302f, 1.0f);
		c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.325f, 0.325f, 0.384f, 1.0f);
		c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.400f, 0.400f, 0.467f, 1.0f);
		c[ImGuiCol_CheckMark] = accent_text;
		c[ImGuiCol_SliderGrab] = accent;
		c[ImGuiCol_SliderGrabActive] = accent_hover;
		c[ImGuiCol_Button] = ImVec4(0.204f, 0.204f, 0.247f, 1.0f);
		c[ImGuiCol_ButtonHovered] = ImVec4(0.259f, 0.259f, 0.310f, 1.0f);
		c[ImGuiCol_ButtonActive] = ImVec4(0.298f, 0.298f, 0.357f, 1.0f);
		// Headers = selection and hover in lists, trees and menus: accent tints.
		c[ImGuiCol_Header] = alpha(accent, 0.32f);
		c[ImGuiCol_HeaderHovered] = alpha(accent, 0.20f);
		c[ImGuiCol_HeaderActive] = alpha(accent, 0.42f);
		c[ImGuiCol_Separator] = border;
		c[ImGuiCol_SeparatorHovered] = alpha(accent, 0.70f);
		c[ImGuiCol_SeparatorActive] = accent;
		c[ImGuiCol_ResizeGrip] = none;
		c[ImGuiCol_ResizeGripHovered] = alpha(accent, 0.60f);
		c[ImGuiCol_ResizeGripActive] = accent;
		c[ImGuiCol_InputTextCursor] = text;
		// Tabs: the selected tab joins its panel (same background) and gets an
		// accent overline; the rest sit on the darker chrome.
		c[ImGuiCol_Tab] = chrome;
		c[ImGuiCol_TabHovered] = raised;
		c[ImGuiCol_TabSelected] = panel;
		c[ImGuiCol_TabSelectedOverline] = accent;
		c[ImGuiCol_TabDimmed] = chrome;
		c[ImGuiCol_TabDimmedSelected] = panel;
		c[ImGuiCol_TabDimmedSelectedOverline] = none;
		c[ImGuiCol_DockingPreview] = alpha(accent, 0.55f);
		c[ImGuiCol_DockingEmptyBg] = chrome;
		c[ImGuiCol_PlotLines] = text_dim;
		c[ImGuiCol_PlotLinesHovered] = accent_text;
		c[ImGuiCol_PlotHistogram] = accent;
		c[ImGuiCol_PlotHistogramHovered] = accent_hover;
		c[ImGuiCol_TableHeaderBg] = raised;
		c[ImGuiCol_TableBorderStrong] = border;
		c[ImGuiCol_TableBorderLight] = alpha(border, 0.6f);
		c[ImGuiCol_TableRowBg] = none;
		c[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);
		c[ImGuiCol_TextLink] = accent_text;
		c[ImGuiCol_TextSelectedBg] = alpha(accent, 0.40f);
		c[ImGuiCol_TreeLines] = border;
		c[ImGuiCol_DragDropTarget] = accent_text;
		c[ImGuiCol_DragDropTargetBg] = alpha(accent, 0.12f);
		c[ImGuiCol_UnsavedMarker] = text;
		c[ImGuiCol_NavCursor] = accent_text;
		c[ImGuiCol_NavWindowingHighlight] = ImVec4(1.0f, 1.0f, 1.0f, 0.70f);
		c[ImGuiCol_NavWindowingDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.45f);
		c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.55f);

		s.FontSizeBase = kFontSize;

		s.WindowPadding = ImVec2(10.0f, 8.0f);
		s.FramePadding = ImVec2(8.0f, 5.0f);
		s.CellPadding = ImVec2(6.0f, 3.0f);
		s.ItemSpacing = ImVec2(8.0f, 6.0f);
		s.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
		s.TouchExtraPadding = ImVec2(0.0f, 0.0f);
		s.IndentSpacing = 16.0f;
		s.ScrollbarSize = 11.0f;
		s.ScrollbarPadding = 2.0f;
		s.GrabMinSize = 10.0f;

		s.WindowBorderSize = 1.0f;
		s.ChildBorderSize = 1.0f;
		s.PopupBorderSize = 1.0f;
		s.FrameBorderSize = 0.0f;
		s.TabBorderSize = 0.0f;
		s.TabBarBorderSize = 1.0f;
		s.TabBarOverlineSize = 2.0f;
		s.DockingSeparatorSize = 2.0f;

		s.WindowRounding = 6.0f;
		s.ChildRounding = 6.0f;
		s.FrameRounding = 4.0f;
		s.PopupRounding = 6.0f;
		s.ScrollbarRounding = 6.0f;
		s.GrabRounding = 3.0f;
		s.TabRounding = 5.0f;

		s.WindowTitleAlign = ImVec2(0.0f, 0.5f);
		// The per-panel "v" menu only offered hiding the tab bar; panels are
		// toggled from View > Panels instead, so the button is just clutter.
		s.WindowMenuButtonPosition = ImGuiDir_None;
		s.SelectableTextAlign = ImVec2(0.0f, 0.5f);
		s.SeparatorTextBorderSize = 1.0f;
		s.SeparatorTextPadding = ImVec2(0.0f, 4.0f);
		s.HoverDelayNormal = 0.45f;

		// Without FLAG_WINDOW_HIGHDPI raylib draws in physical pixels, so on a
		// scaled display everything would come out small (rlImGui scales its
		// default font for the same reason).
		if (!IsWindowState(FLAG_WINDOW_HIGHDPI)) {
			float dpi = GetWindowScaleDPI().y;
			if (dpi > 1.01f) {
				s.FontScaleDpi = dpi;
				s.ScaleAllSizes(dpi);
			}
		}
	}

	// =====================================================================
	// BUTTONS
	// =====================================================================

	bool button(const char* label, Kind kind, const ImVec2& size) {
		const KindColors k = kind_colors(kind);
		ImGui::PushStyleColor(ImGuiCol_Button, k.normal);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, k.hovered);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, k.active);
		ImGui::PushStyleColor(ImGuiCol_Text, k.text);

		// A button given a width narrower than its label plus padding (an icon
		// button) would start the label at the padding and look off-center:
		// shrink the padding so the label sits in the middle.
		const ImGuiStyle& style = ImGui::GetStyle();
		float pad_x = style.FramePadding.x;
		if (size.x > 0.0f) {
			const float label_w = ImGui::CalcTextSize(label, nullptr, true).x;
			if (label_w + pad_x * 2.0f > size.x) pad_x = std::max(0.0f, (size.x - label_w) * 0.5f);
		}
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad_x, style.FramePadding.y));
		bool pressed = ImGui::Button(label, size);
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(4);
		return pressed;
	}

	bool arrow_button(const char* id, ImGuiDir dir, Kind kind, const ImVec2& size) {
		const KindColors k = kind_colors(kind);
		ImGui::PushStyleColor(ImGuiCol_Button, k.normal);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, k.hovered);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, k.active);
		ImGui::PushStyleColor(ImGuiCol_Text, k.text);
		const ImVec2 sz(size.x > 0.0f ? size.x : ImGui::GetFrameHeight(), size.y > 0.0f ? size.y : ImGui::GetFrameHeight());
		bool pressed = ImGui::ArrowButtonEx(id, dir, sz);
		ImGui::PopStyleColor(4);
		return pressed;
	}

	bool icon_button(const char* icon, bool selected, float size) {
		if (size <= 0.0f) size = ImGui::GetFrameHeight();
		const KindColors k = kind_colors(selected ? Kind::Primary : Kind::Ghost);
		ImGui::PushStyleColor(ImGuiCol_Button, k.normal);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, k.hovered);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, k.active);
		ImGui::PushStyleColor(ImGuiCol_Text, selected ? ImVec4(1, 1, 1, 1) : col::text_dim);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
		bool pressed = ImGui::Button(icon, ImVec2(size, size));
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(4);
		return pressed;
	}

	void tooltip(const char* text, const char* shortcut) {
		if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) return;
		if (!ImGui::BeginTooltip()) return;
		ImGui::TextUnformatted(text);
		if (shortcut && *shortcut) {
			ImGui::SameLine();
			ImGui::TextColored(col::text_faint, "%s", shortcut);
		}
		ImGui::EndTooltip();
	}

	// =====================================================================
	// TEXT
	// =====================================================================

	void heading(const char* text, float size) {
		ImGui::PushFont(nullptr, size);
		ImGui::TextUnformatted(text);
		ImGui::PopFont();
	}

	void dim_text(const char* text) {
		ImGui::PushStyleColor(ImGuiCol_Text, col::text_dim);
		ImGui::TextUnformatted(text);
		ImGui::PopStyleColor();
	}

	void empty_state(const char* icon, const char* title, const char* hint) {
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const float wrap = std::max(120.0f, std::min(avail.x - 24.0f, 320.0f));

		ImGui::PushFont(nullptr, 30.0f);
		const ImVec2 icon_size = ImGui::CalcTextSize(icon);
		ImGui::PopFont();
		const ImVec2 title_size = ImGui::CalcTextSize(title);
		const ImVec2 hint_size = ImGui::CalcTextSize(hint, nullptr, false, wrap);
		const float spacing = ImGui::GetStyle().ItemSpacing.y;
		const float block_h = icon_size.y + title_size.y + hint_size.y + spacing * 3.0f;

		const float top = ImGui::GetCursorPosY() + std::max(0.0f, (avail.y - block_h) * 0.4f);
		const float left = ImGui::GetCursorPosX();
		ImGui::SetCursorPosY(top);

		ImGui::PushFont(nullptr, 30.0f);
		ImGui::SetCursorPosX(left + (avail.x - icon_size.x) * 0.5f);
		ImGui::TextColored(col::text_faint, "%s", icon);
		ImGui::PopFont();

		ImGui::Dummy(ImVec2(0.0f, spacing * 0.5f));
		ImGui::SetCursorPosX(left + (avail.x - title_size.x) * 0.5f);
		ImGui::TextColored(col::text_dim, "%s", title);

		ImGui::SetCursorPosX(left + (avail.x - hint_size.x) * 0.5f);
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
		ImGui::TextColored(col::text_faint, "%s", hint);
		ImGui::PopTextWrapPos();
	}

	// =====================================================================
	// SECTIONS
	// =====================================================================

	bool section_header(const char* id, const char* icon, const char* label, bool default_open) {
		ImGui::PushStyleColor(ImGuiCol_Header, col::raised);
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.192f, 0.192f, 0.231f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.220f, 0.220f, 0.263f, 1.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 6.0f));

		ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth |
			ImGuiTreeNodeFlags_AllowOverlap | ImGuiTreeNodeFlags_NoTreePushOnOpen;
		if (default_open) flags |= ImGuiTreeNodeFlags_DefaultOpen;
		const bool open = (icon && *icon)
			? ImGui::TreeNodeEx(id, flags, "%s  %s", icon, label)
			: ImGui::TreeNodeEx(id, flags, "%s", label);

		ImGui::PopStyleVar();
		ImGui::PopStyleColor(3);
		return open;
	}

	bool header_button(const char* icon, const char* tip, bool danger) {
		return header_button(icon, tip, danger, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), 0);
	}

	bool header_button(const char* icon, const char* tip, bool danger, ImVec2 hmin, ImVec2 hmax, int slot) {
		const float size = (hmax.y - hmin.y) - 4.0f;
		const ImVec2 pos(hmax.x - (size + 3.0f) * (float)(slot + 1), hmin.y + 2.0f);

		ImGui::SameLine();
		ImGui::SetCursorScreenPos(pos);
		const bool pressed = ImGui::InvisibleButton(icon, ImVec2(size, size));
		const bool hovered = ImGui::IsItemHovered();

		ImDrawList* dl = ImGui::GetWindowDrawList();
		if (hovered) {
			const ImVec4 bg = danger ? col::danger : ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
			dl->AddRectFilled(pos, ImVec2(pos.x + size, pos.y + size), ImGui::GetColorU32(bg), ImGui::GetStyle().FrameRounding);
		}
		const ImVec4 fg = hovered ? (danger ? ImVec4(1, 1, 1, 1) : col::text) : col::text_faint;
		const ImVec2 ts = ImGui::CalcTextSize(icon);
		dl->AddText(ImVec2(pos.x + (size - ts.x) * 0.5f, pos.y + (size - ts.y) * 0.5f), ImGui::GetColorU32(fg), icon);

		if (tip) tooltip(tip);
		return pressed;
	}

	// =====================================================================
	// PROPERTY GRID
	// =====================================================================

	bool begin_properties(const char* id) {
		const ImGuiTableFlags flags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings;
		if (!ImGui::BeginTable(id, 2, flags)) return false;

		// The label column takes about a third of the panel, within limits, so
		// a narrow inspector keeps room for the values and a wide one doesn't
		// push them far from their labels.
		const float width = ImGui::GetContentRegionAvail().x;
		const float label_w = std::clamp(width * 0.36f, 70.0f, 170.0f * ui_scale());
		ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, label_w);
		ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
		return true;
	}

	void end_properties() { ImGui::EndTable(); }

	void property(const char* label, const char* help) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::AlignTextToFramePadding();
		ImGui::PushStyleColor(ImGuiCol_Text, col::text_dim);
		ImGui::TextUnformatted(label);
		ImGui::PopStyleColor();
		if (help) tooltip(help);
		ImGui::TableNextColumn();
		ImGui::SetNextItemWidth(-FLT_MIN);
	}

	EditResult drag_float3(const char* id, float* v, float speed, float v_min, float v_max, const char* format) {
		static const ImVec4 kAxis[3] = { col::axis_x, col::axis_y, col::axis_z };
		static const char* kIds[3] = { "##x", "##y", "##z" };

		EditResult result;
		ImGui::PushID(id);

		const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
		const float total = ImGui::CalcItemWidth();
		const float w = std::max(1.0f, (total - spacing * 2.0f) / 3.0f);
		const float tab_w = 3.0f;
		ImDrawList* dl = ImGui::GetWindowDrawList();

		for (int i = 0; i < 3; ++i) {
			if (i > 0) ImGui::SameLine(0.0f, spacing);
			ImGui::SetNextItemWidth(w);
			// Leave room for the color tab so numbers don't run under it.
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
				ImVec2(ImGui::GetStyle().FramePadding.x + tab_w, ImGui::GetStyle().FramePadding.y));
			result.changed |= ImGui::DragFloat(kIds[i], &v[i], speed, v_min, v_max, format);
			ImGui::PopStyleVar();
			result.activated |= ImGui::IsItemActivated();
			result.deactivated_after_edit |= ImGui::IsItemDeactivatedAfterEdit();

			const ImVec2 mn = ImGui::GetItemRectMin();
			const ImVec2 mx = ImGui::GetItemRectMax();
			dl->AddRectFilled(mn, ImVec2(mn.x + tab_w, mx.y), ImGui::GetColorU32(kAxis[i]),
				ImGui::GetStyle().FrameRounding, ImDrawFlags_RoundCornersLeft);
		}

		ImGui::PopID();
		return result;
	}

	bool asset_slot(const char* id, const char* icon, const char* text, bool empty) {
		ImGui::PushID(id);
		ImGui::PushStyleColor(ImGuiCol_Button, col::field);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, col::field_hover);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, col::field_active);
		ImGui::PushStyleColor(ImGuiCol_Text, empty ? col::text_faint : col::text);
		ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
		char label[512];
		snprintf(label, sizeof(label), "%s  %s##slot", icon, text);
		const bool pressed = ImGui::Button(label, ImVec2(ImGui::CalcItemWidth(), 0.0f));
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(4);
		ImGui::PopID();
		return pressed;
	}

	void drop_zone(const char* id, const char* icon, const char* text, const char* payload_type, float height) {
		if (height <= 0.0f) height = ImGui::GetFrameHeight() * 1.8f;
		const ImVec2 size(ImGui::GetContentRegionAvail().x, height);
		ImGui::InvisibleButton(id, size);

		const ImVec2 mn = ImGui::GetItemRectMin();
		const ImVec2 mx = ImGui::GetItemRectMax();
		const ImGuiPayload* payload = ImGui::GetDragDropPayload();
		const bool armed = payload && payload->IsDataType(payload_type);
		const bool hovered = armed && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

		ImDrawList* dl = ImGui::GetWindowDrawList();
		const float rounding = ImGui::GetStyle().FrameRounding + 2.0f;
		if (hovered) dl->AddRectFilled(mn, mx, ImGui::GetColorU32(col::alpha(col::accent, 0.16f)), rounding);
		dl->AddRect(mn, mx, ImGui::GetColorU32(armed ? col::accent_text : col::border), rounding, 0, armed ? 1.5f : 1.0f);

		char label[256];
		snprintf(label, sizeof(label), "%s  %s", icon, text);
		const ImVec2 ts = ImGui::CalcTextSize(label);
		dl->AddText(ImVec2(mn.x + (size.x - ts.x) * 0.5f, mn.y + (size.y - ts.y) * 0.5f),
			ImGui::GetColorU32(armed ? col::accent_text : col::text_faint), label);
	}

} // namespace editor::ui
