#include "editor/panels/console_panel.hpp"
#include "editor/ui/ui.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace editor {

	std::vector<LogMessage> ConsolePanel::s_Messages;

	namespace {

		bool contains_ci(const std::string& haystack, const char* needle) {
			if (!needle || !*needle) return true;
			auto it = std::search(haystack.begin(), haystack.end(), needle, needle + std::char_traits<char>::length(needle),
				[](char a, char b) { return std::tolower((unsigned char)a) == std::tolower((unsigned char)b); });
			return it != haystack.end();
		}

		// Toggle button showing a level's icon and message count.
		bool level_toggle(const char* icon, int count, const ImVec4& color, bool* enabled, const char* tip) {
			char label[48];
			snprintf(label, sizeof(label), "%s  %d##%s", icon, count, tip);
			ImGui::PushStyleColor(ImGuiCol_Text, *enabled ? color : ui::col::text_faint);
			const bool pressed = ui::button(label, *enabled ? ui::Kind::Secondary : ui::Kind::Ghost);
			ImGui::PopStyleColor();
			if (pressed) *enabled = !*enabled;
			ui::tooltip(tip);
			return pressed;
		}

	} // namespace

	void ConsolePanel::add_log(const std::string& message, me::logger::LogLevel level) {
		s_Messages.push_back({ message, level });

		if (s_Messages.size() > 1000) {
			s_Messages.erase(s_Messages.begin());
		}
	}

	void ConsolePanel::clear() {
		s_Messages.clear();
	}

	void ConsolePanel::on_imgui_render() {
		ImGui::Begin("Console");

		int infos = 0, warnings = 0, errors = 0;
		for (const auto& msg : s_Messages) {
			if (msg.level == me::logger::LogLevel::Error) ++errors;
			else if (msg.level == me::logger::LogLevel::Warning) ++warnings;
			else ++infos;
		}

		// --- Toolbar: clear, level filters, search, auto-scroll ---
		if (ui::button(ICON_FA_TRASH_CAN "  Clear", ui::Kind::Ghost)) clear();
		ImGui::SameLine();
		level_toggle(ICON_FA_CIRCLE_INFO, infos, ui::col::text_dim, &m_ShowInfo, "Show messages");
		ImGui::SameLine(0.0f, 2.0f);
		level_toggle(ICON_FA_TRIANGLE_EXCLAMATION, warnings, ui::col::warning, &m_ShowWarnings, "Show warnings");
		ImGui::SameLine(0.0f, 2.0f);
		level_toggle(ICON_FA_CIRCLE_XMARK, errors, ui::col::danger, &m_ShowErrors, "Show errors");

		ImGui::SameLine();
		const float scroll_w = ImGui::GetFrameHeight();
		ImGui::SetNextItemWidth(std::max(80.0f, ImGui::GetContentRegionAvail().x - scroll_w - ImGui::GetStyle().ItemSpacing.x));
		ImGui::InputTextWithHint("##ConsoleFilter", ICON_FA_MAGNIFYING_GLASS "  Filter", m_Filter, sizeof(m_Filter));
		ImGui::SameLine();
		if (ui::icon_button(ICON_FA_ARROW_DOWN, m_AutoScroll)) m_AutoScroll = !m_AutoScroll;
		ui::tooltip(m_AutoScroll ? "Auto-scroll: on" : "Auto-scroll: off");

		// --- Log ---
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ui::col::chrome);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 6.0f));
		ImGui::BeginChild("ScrollingRegion", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_HorizontalScrollbar);
		ImGui::PopStyleVar();

		// Visible rows after the filters, then a clipper so only the rows on
		// screen are submitted.
		std::vector<int> rows;
		rows.reserve(s_Messages.size());
		for (int i = 0; i < (int)s_Messages.size(); ++i) {
			const auto& msg = s_Messages[i];
			const bool level_ok = (msg.level == me::logger::LogLevel::Error) ? m_ShowErrors
				: (msg.level == me::logger::LogLevel::Warning) ? m_ShowWarnings : m_ShowInfo;
			if (level_ok && contains_ci(msg.text, m_Filter)) rows.push_back(i);
		}

		if (s_Messages.empty()) {
			ImGui::TextColored(ui::col::text_faint, "No messages yet. Engine and Lua output appears here.");
		}

		ImGuiListClipper clipper;
		clipper.Begin((int)rows.size());
		while (clipper.Step()) {
			for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
				const auto& msg = s_Messages[rows[r]];
				const char* icon = ICON_FA_CIRCLE_INFO;
				ImVec4 icon_col = ui::col::text_faint;
				ImVec4 text_col = ui::col::text;
				if (msg.level == me::logger::LogLevel::Warning) {
					icon = ICON_FA_TRIANGLE_EXCLAMATION;
					icon_col = text_col = ui::col::warning;
				} else if (msg.level == me::logger::LogLevel::Error) {
					icon = ICON_FA_CIRCLE_XMARK;
					icon_col = text_col = ui::col::danger;
				} else if (msg.text.find("[LUA]") != std::string::npos) {
					// Script output stands out from the engine's own messages.
					icon = ICON_FA_CODE;
					icon_col = ui::col::success;
				} else {
					text_col = ui::col::text_dim;
				}
				ImGui::TextColored(icon_col, "%s", icon);
				ImGui::SameLine();
				ImGui::PushStyleColor(ImGuiCol_Text, text_col);
				ImGui::TextUnformatted(msg.text.c_str());
				ImGui::PopStyleColor();
			}
		}
		clipper.End();

		// Keep scrolled at the bottom if new messages arrive
		if (m_AutoScroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
			ImGui::SetScrollHereY(1.0f);
		}

		ImGui::EndChild();
		ImGui::PopStyleColor();
		ImGui::End();
	}
}
