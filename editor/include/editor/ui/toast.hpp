#pragma once

// Short notices in the bottom-right corner ("Saved main.json", "Render saved",
// warnings and errors), so results show up where you're looking instead of
// only in the Console. Each fades out after a few seconds; a repeat of the
// same text keeps it up longer instead of stacking a copy.

#include <string>
#include <string_view>

namespace editor::ui {

	enum class ToastKind { Info, Success, Warning, Error };

	// `channel`: notices on the same non-empty channel share one slot. A new one
	// replaces the text and counts the arrivals ("+3 more"), so a burst (a
	// script failing every frame) reads as one notice instead of a flickering
	// stack.
	void toast(ToastKind kind, std::string text, std::string_view channel = {});

	// Draws the live notices; call once per frame, after the panels.
	void draw_toasts();

} // namespace editor::ui
