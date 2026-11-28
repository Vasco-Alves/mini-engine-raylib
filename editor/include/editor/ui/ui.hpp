#pragma once

// Editor look & feel: palette, fonts and the small widget vocabulary the panels
// share (button kinds, icon toggles, property rows, empty states). Panels use
// these instead of pushing their own colors, so the editor stays consistent.

#include <imgui.h>
#include <extras/IconsFontAwesome6.h>

namespace editor::ui {

	// =====================================================================
	// PALETTE
	// One accent (violet, the project's color) plus semantic colors; the rest
	// is a neutral ramp: darkest for the chrome, lighter for things you edit.
	// =====================================================================
	namespace col {
		inline constexpr ImVec4 chrome       { 0.086f, 0.086f, 0.106f, 1.0f }; // menu, toolbar, status bar, tab bars
		inline constexpr ImVec4 panel        { 0.118f, 0.118f, 0.141f, 1.0f }; // panel background
		inline constexpr ImVec4 raised       { 0.157f, 0.157f, 0.188f, 1.0f }; // section headers, cards
		inline constexpr ImVec4 field        { 0.173f, 0.173f, 0.208f, 1.0f }; // input frames
		inline constexpr ImVec4 field_hover  { 0.212f, 0.212f, 0.255f, 1.0f };
		inline constexpr ImVec4 field_active { 0.243f, 0.243f, 0.294f, 1.0f };
		inline constexpr ImVec4 border       { 0.204f, 0.204f, 0.247f, 1.0f };

		inline constexpr ImVec4 text         { 0.894f, 0.894f, 0.918f, 1.0f };
		inline constexpr ImVec4 text_dim     { 0.620f, 0.620f, 0.667f, 1.0f };
		inline constexpr ImVec4 text_faint   { 0.431f, 0.431f, 0.482f, 1.0f };

		inline constexpr ImVec4 accent        { 0.545f, 0.361f, 0.965f, 1.0f };
		inline constexpr ImVec4 accent_hover  { 0.616f, 0.455f, 0.973f, 1.0f };
		inline constexpr ImVec4 accent_active { 0.478f, 0.290f, 0.902f, 1.0f };
		inline constexpr ImVec4 accent_text   { 0.733f, 0.639f, 1.000f, 1.0f }; // accent that reads on dark

		inline constexpr ImVec4 success { 0.196f, 0.631f, 0.373f, 1.0f }; // play
		inline constexpr ImVec4 danger  { 0.851f, 0.290f, 0.322f, 1.0f }; // stop, delete
		inline constexpr ImVec4 warning { 0.882f, 0.639f, 0.208f, 1.0f }; // pause, warnings
		inline constexpr ImVec4 info    { 0.384f, 0.659f, 1.000f, 1.0f };

		inline constexpr ImVec4 axis_x { 0.898f, 0.306f, 0.322f, 1.0f };
		inline constexpr ImVec4 axis_y { 0.373f, 0.722f, 0.384f, 1.0f };
		inline constexpr ImVec4 axis_z { 0.290f, 0.576f, 0.969f, 1.0f };

		// Same color, different opacity (selection tints, hover washes).
		constexpr ImVec4 alpha(const ImVec4& c, float a) { return ImVec4(c.x, c.y, c.z, a); }
	}

	// =====================================================================
	// SETUP
	// =====================================================================

	// Roboto with Font Awesome icons merged in, so any label can carry an
	// ICON_FA_* glyph. Falls back to ImGui's built-in font if the file is gone.
	void load_fonts();
	void apply_theme();

	// The user's UI scale (Layout > UI Scale): scales every font size.
	float ui_scale();
	void set_ui_scale(float scale);

	// Font sizes, unscaled (PushFont(nullptr, size) applies the UI scale).
	inline constexpr float kFontSize = 15.0f;
	inline constexpr float kFontSizeSmall = 13.0f;
	inline constexpr float kFontSizeLarge = 20.0f;
	inline constexpr float kFontSizeTitle = 26.0f;

	// =====================================================================
	// BUTTONS
	// Primary = the one action a screen is about; Secondary = everything else;
	// Success/Danger/Warning = play/stop/pause style state changes; Ghost =
	// transparent until hovered (row actions, icon tools).
	// =====================================================================
	enum class Kind { Secondary, Primary, Success, Danger, Warning, Ghost };

	bool button(const char* label, Kind kind = Kind::Secondary, const ImVec2& size = ImVec2(0, 0));

	// Button with ImGui's own triangle (e.g. a dropdown next to another button).
	// Unlike an icon glyph it is centered by geometry, not by font metrics.
	bool arrow_button(const char* id, ImGuiDir dir, Kind kind, const ImVec2& size = ImVec2(0, 0));

	// Square icon button for toolbars; `selected` shows it in the accent color.
	bool icon_button(const char* icon, bool selected = false, float size = 0.0f);

	// Tooltip for the last item (after the usual hover delay); the shortcut, if
	// any, is shown dimmed after the text.
	void tooltip(const char* text, const char* shortcut = nullptr);

	// =====================================================================
	// TEXT
	// =====================================================================
	void heading(const char* text, float size = kFontSizeLarge);
	void dim_text(const char* text);
	// Centered icon, title and hint for a panel with nothing to show yet.
	void empty_state(const char* icon, const char* title, const char* hint);

	// =====================================================================
	// SECTIONS
	// =====================================================================

	// Collapsible header (framed, neutral grey), e.g. one per component in the
	// inspector. The content below is not indented. Returns true when open.
	bool section_header(const char* id, const char* icon, const char* label, bool default_open = true);
	// Small icon button over the right end of the header just submitted (row
	// actions such as "remove component"). `danger` turns it red on hover.
	bool header_button(const char* icon, const char* tip, bool danger = false);
	// Same, for a header with several buttons: pass the header's rect (taken
	// right after submitting it); `slot` 0 is the rightmost, 1 the next left.
	bool header_button(const char* icon, const char* tip, bool danger, ImVec2 header_min, ImVec2 header_max, int slot);

	// =====================================================================
	// PROPERTY GRID
	// Two columns: the label on the left, the widget filling the right. Labels
	// stay aligned however long the widget is, unlike ImGui's label-after style.
	// =====================================================================
	bool begin_properties(const char* id);
	void end_properties();
	// Starts a row: draws the label; the next widget fills the value cell
	// (give it a "##hidden" label). `help` becomes the label's tooltip.
	void property(const char* label, const char* help = nullptr);

	// Result of a widget made of several items (three drags for a vector), so
	// undo tracking can see the edit begin and end on any of them.
	struct EditResult {
		bool changed = false;
		bool activated = false;
		bool deactivated_after_edit = false;
	};

	// Three drag fields with X/Y/Z color tabs, filling the current item width.
	// v_min == v_max means no limits.
	EditResult drag_float3(const char* id, float* v, float speed, float v_min = 0.0f, float v_max = 0.0f,
		const char* format = "%.3f");

	// A field-looking button that names an asset (model, sound...) and is
	// meant as a drag & drop target: call BeginDragDropTarget() right after.
	// `empty` shows the text dimmed (no asset assigned yet).
	bool asset_slot(const char* id, const char* icon, const char* text, bool empty);

	// A dashed-style drop area (e.g. "drop a .lua script here"). It lights up
	// while a payload of `payload_type` is being dragged. Call
	// BeginDragDropTarget() right after it.
	void drop_zone(const char* id, const char* icon, const char* text, const char* payload_type, float height = 0.0f);

} // namespace editor::ui
