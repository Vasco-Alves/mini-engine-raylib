#include "editor/panels/project_hub_panel.hpp"
#include "editor/ui/ui.hpp"
#include "editor/utils/file_dialogs.hpp"

#include <imgui.h>
#include <imgui_internal.h> // RenderTextEllipsis (long project paths)
#include <rlImGui.h>
#include <mini-engine-raylib/core/file_system.hpp>
#include <mini-engine-raylib/core/version.hpp>
#include <algorithm>
#include <cstdio>
#include <system_error>

namespace editor {

	namespace {

		// Small dim caps label above a group ("NEW PROJECT").
		void group_label(const char* text) {
			ImGui::PushFont(nullptr, ui::kFontSizeSmall);
			ImGui::TextColored(ui::col::text_faint, "%s", text);
			ImGui::PopFont();
		}

	} // namespace

	void ProjectHubPanel::unload_background() {
		if (m_Background.id != 0) {
			UnloadTexture(m_Background);
			m_Background = {};
		}
		if (m_Logo.id != 0) {
			UnloadTexture(m_Logo);
			m_Logo = {};
		}
		m_TriedLoadBackground = false; // reload if the hub ever shows again
	}

	void ProjectHubPanel::on_imgui_render() {
		// ------------------------------------------------------------------
		// Background: a branded render stretched to the window (falls back to
		// a plain dark clear when the asset is missing).
		// ------------------------------------------------------------------
		if (!m_TriedLoadBackground) {
			m_TriedLoadBackground = true;
			m_Background = LoadTexture("assets/hub_bg.png");
			m_Logo = LoadTexture("assets/icon.png");
			if (m_Logo.id != 0) SetTextureFilter(m_Logo, TEXTURE_FILTER_BILINEAR);
		}

		ClearBackground({ 18, 18, 23, 255 });
		if (m_Background.id != 0) {
			Rectangle src{ 0.0f, 0.0f, (float)m_Background.width, (float)m_Background.height };
			Rectangle dst{ 0.0f, 0.0f, (float)GetScreenWidth(), (float)GetScreenHeight() };
			DrawTexturePro(m_Background, src, dst, { 0.0f, 0.0f }, 0.0f, WHITE);
		}

		rlImGuiBegin();

		// ------------------------------------------------------------------
		// The card: header, then "new project" (left) and recents (right).
		// ------------------------------------------------------------------
		const float s = ui::ui_scale();
		const ImVec2 screen((float)GetScreenWidth(), (float)GetScreenHeight());
		const ImVec2 card(std::min(880.0f * s, screen.x - 40.0f), std::min(520.0f * s, screen.y - 40.0f));
		ImGui::SetNextWindowPos(ImVec2(screen.x * 0.5f, screen.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowSize(card);

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28.0f, 24.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::col::alpha(ui::col::panel, 0.97f));
		ImGui::Begin("##ProjectHub", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(2);

		// --- Header: logo, name, tagline, version ---
		const float logo = 52.0f * s;
		if (m_Logo.id != 0) {
			rlImGuiImageSize(&m_Logo, (int)logo, (int)logo);
		} else {
			ImGui::PushFont(nullptr, logo * 0.8f);
			ImGui::TextColored(ui::col::accent_text, ICON_FA_CUBE);
			ImGui::PopFont();
		}
		ImGui::SameLine(0.0f, 14.0f);
		ImGui::BeginGroup();
		ui::heading("Mini Engine", ui::kFontSizeTitle);
		ui::dim_text("Build a scene once: play it as a game, or render it as film.");
		ImGui::EndGroup();

		{
			char version[32];
			snprintf(version, sizeof(version), "v%s", ME_VERSION_STRING);
			ImGui::PushFont(nullptr, ui::kFontSizeSmall);
			const float vw = ImGui::CalcTextSize(version).x;
			ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - vw);
			ImGui::TextColored(ui::col::text_faint, "%s", version);
			ImGui::PopFont();
		}

		ImGui::Dummy(ImVec2(0.0f, 10.0f));
		ImGui::Separator();
		ImGui::Dummy(ImVec2(0.0f, 10.0f));

		// --- Body ---
		ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(14.0f, 0.0f));
		if (ImGui::BeginTable("##HubBody", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
			ImGui::TableSetupColumn("##New", ImGuiTableColumnFlags_WidthStretch, 0.42f);
			ImGui::TableSetupColumn("##Recent", ImGuiTableColumnFlags_WidthStretch, 0.58f);
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			draw_new_project();
			ImGui::TableNextColumn();
			draw_recent_projects();
			ImGui::EndTable();
		}
		ImGui::PopStyleVar();

		ImGui::End();
		rlImGuiEnd();
	}

	// ------------------------------------------------------------------
	// NEW PROJECT: name + location -> creates <location>/<name>/ and
	// scaffolds the project (assets folders + demo scene) inside it.
	// ------------------------------------------------------------------
	void ProjectHubPanel::draw_new_project() {
		const float frame_h = ImGui::GetFrameHeight();
		group_label("NEW PROJECT");
		ImGui::Spacing();

		ui::dim_text("Name");
		ImGui::SetNextItemWidth(-FLT_MIN);
		ImGui::InputTextWithHint("##Name", "MyGame", m_ProjectName, sizeof(m_ProjectName));

		ImGui::Spacing();
		ui::dim_text("Location");
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - frame_h - ImGui::GetStyle().ItemSpacing.x);
		ImGui::InputTextWithHint("##Location", "Choose a folder", m_ProjectLocation, sizeof(m_ProjectLocation));
		ImGui::SameLine();
		if (ui::button(ICON_FA_FOLDER_OPEN "##Browse", ui::Kind::Secondary, ImVec2(frame_h, frame_h))) {
			std::string dir = editor::utils::select_folder_dialog("Choose where to create the project", m_ProjectLocation);
			if (!dir.empty()) {
				std::replace(dir.begin(), dir.end(), '\\', '/');
				snprintf(m_ProjectLocation, sizeof(m_ProjectLocation), "%s", dir.c_str());
			}
		}
		ui::tooltip("Browse...");

		// Live preview of the folder the project will live in.
		std::string name = m_ProjectName;
		std::string location = m_ProjectLocation;
		std::string full_path = (location.empty() || name.empty()) ? "" : location + "/" + name;
		if (!full_path.empty()) {
			ImGui::PushFont(nullptr, ui::kFontSizeSmall);
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextColored(ui::col::text_faint, "Creates %s", full_path.c_str());
			ImGui::PopTextWrapPos();
			ImGui::PopFont();
		}

		ImGui::Dummy(ImVec2(0.0f, 8.0f));
		if (ui::button(ICON_FA_PLUS "  Create Project", ui::Kind::Primary, ImVec2(-FLT_MIN, frame_h + 12.0f))) {
			m_Error.clear();
			if (name.empty()) {
				m_Error = "Enter a project name.";
			} else if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
				m_Error = "The project name can't contain slashes.";
			} else if (location.empty()) {
				m_Error = "Choose a location for the project.";
			} else {
				std::error_code ec;
				std::filesystem::create_directories(full_path, ec);
				if (ec || !std::filesystem::exists(full_path)) {
					m_Error = "Could not create the project folder - check the path and permissions.";
				} else if (me::fs::exists((std::filesystem::path(full_path) / "assets").string())) {
					// A project already lives there — just open it.
					if (on_project_open) on_project_open(full_path);
				} else {
					if (on_project_create) on_project_create(full_path);
				}
			}
		}

		// ------------------------------------------------------------------
		// OPEN EXISTING: browse straight to a project folder.
		// ------------------------------------------------------------------
		ImGui::Spacing();
		ImGui::PushStyleVar(ImGuiStyleVar_SeparatorTextAlign, ImVec2(0.5f, 0.5f));
		ImGui::PushStyleColor(ImGuiCol_Text, ui::col::text_faint);
		ImGui::SeparatorText("or");
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
		ImGui::Spacing();

		if (ui::button(ICON_FA_FOLDER_OPEN "  Open Project...", ui::Kind::Secondary, ImVec2(-FLT_MIN, frame_h + 8.0f))) {
			m_Error.clear();
			std::string dir = editor::utils::select_folder_dialog("Open a project folder", location);
			if (!dir.empty()) {
				std::replace(dir.begin(), dir.end(), '\\', '/');
				if (me::fs::exists((std::filesystem::path(dir) / "assets").string())) {
					if (on_project_open) on_project_open(dir);
				} else {
					m_Error = "That folder doesn't look like a project (no assets/ inside).";
				}
			}
		}

		if (!m_Error.empty()) {
			ImGui::Spacing();
			ImGui::TextColored(ui::col::danger, ICON_FA_CIRCLE_EXCLAMATION);
			ImGui::SameLine();
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextColored(ui::col::danger, "%s", m_Error.c_str());
			ImGui::PopTextWrapPos();
		}
	}

	// ------------------------------------------------------------------
	// RECENT PROJECTS: click to open; missing folders are flagged and can
	// be dropped from the list (the x on hover, or right-click).
	// ------------------------------------------------------------------
	void ProjectHubPanel::draw_recent_projects() {
		group_label("RECENT PROJECTS");
		ImGui::Spacing();

		ImGui::PushStyleColor(ImGuiCol_ChildBg, ui::col::chrome);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f));
		ImGui::BeginChild("##Recents", ImVec2(0.0f, ImGui::GetContentRegionAvail().y), ImGuiChildFlags_AlwaysUseWindowPadding);
		ImGui::PopStyleVar(2);

		if (m_RecentProjects.empty()) {
			ui::empty_state(ICON_FA_CLOCK, "No recent projects", "Projects you create or open show up here.");
		}

		// Deferred until after the loop: both callbacks rewrite this list.
		std::string remove_path;
		std::string open_path;
		const float line = ImGui::GetTextLineHeight();
		ImGui::PushFont(nullptr, ui::kFontSizeSmall);
		const float small_line = ImGui::GetTextLineHeight();
		ImGui::PopFont();
		const float row_h = line + small_line + 16.0f;
		ImDrawList* dl = ImGui::GetWindowDrawList();

		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f));
		for (const auto& proj_path : m_RecentProjects) {
			const std::string proj_name = std::filesystem::path(proj_path).filename().string();
			std::error_code ec;
			const bool missing = !std::filesystem::exists(proj_path, ec);
			ImGui::PushID(proj_path.c_str());

			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float w = ImGui::GetContentRegionAvail().x;
			const bool clicked = ImGui::Selectable("##Row", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(w, row_h));
			const bool row_hovered = ImGui::IsItemHovered();

			if (ImGui::BeginPopupContextItem("##RowMenu")) {
				if (!missing && ImGui::MenuItem(ICON_FA_FOLDER_OPEN "  Open")) open_path = proj_path;
				if (!missing && ImGui::MenuItem(ICON_FA_ARROW_UP_RIGHT_FROM_SQUARE "  Show in Explorer")) {
					editor::utils::open_folder_dialog(proj_path);
				}
				if (ImGui::MenuItem(ICON_FA_XMARK "  Remove from List")) remove_path = proj_path;
				ImGui::EndPopup();
			}

			// Remove button, shown while the row is hovered.
			bool remove_clicked = false;
			const float bsize = ImGui::GetFrameHeight();
			if (row_hovered || ImGui::IsPopupOpen("##RowMenu")) {
				const ImVec2 bpos(p.x + w - bsize - 6.0f, p.y + (row_h - bsize) * 0.5f);
				ImGui::SetCursorScreenPos(bpos);
				remove_clicked = ImGui::InvisibleButton("##Remove", ImVec2(bsize, bsize));
				const bool bh = ImGui::IsItemHovered();
				if (bh) dl->AddRectFilled(bpos, ImVec2(bpos.x + bsize, bpos.y + bsize), ImGui::GetColorU32(ImVec4(1, 1, 1, 0.10f)), 4.0f);
				const ImVec2 xs = ImGui::CalcTextSize(ICON_FA_XMARK);
				dl->AddText(ImVec2(bpos.x + (bsize - xs.x) * 0.5f, bpos.y + (bsize - xs.y) * 0.5f),
					ImGui::GetColorU32(bh ? ui::col::text : ui::col::text_faint), ICON_FA_XMARK);
				ui::tooltip("Remove from list (the folder stays on disk)");
				ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + row_h));
				ImGui::Dummy(ImVec2(0.0f, 0.0f));
			}
			if (remove_clicked) remove_path = proj_path;

			if (clicked && !remove_clicked) {
				if (missing) {
					// Don't crash into a folder that's gone — report and forget it.
					m_Error = "Project not found: " + proj_path + " (removed from the list)";
					remove_path = proj_path;
				} else {
					open_path = proj_path;
				}
			}

			// --- Row contents ---
			const float icon_box = line + small_line + 4.0f;
			const ImVec2 ib(p.x + 8.0f, p.y + (row_h - icon_box) * 0.5f);
			dl->AddRectFilled(ib, ImVec2(ib.x + icon_box, ib.y + icon_box), ImGui::GetColorU32(ui::col::raised), 6.0f);
			const char* glyph = missing ? ICON_FA_TRIANGLE_EXCLAMATION : ICON_FA_CUBE;
			const ImVec4 glyph_col = missing ? ui::col::warning : ui::col::accent_text;
			const ImVec2 gs = ImGui::CalcTextSize(glyph);
			dl->AddText(ImVec2(ib.x + (icon_box - gs.x) * 0.5f, ib.y + (icon_box - gs.y) * 0.5f), ImGui::GetColorU32(glyph_col), glyph);

			const float tx = ib.x + icon_box + 12.0f;
			const float text_right = p.x + w - bsize - 12.0f;
			const float ty = p.y + 8.0f;
			dl->AddText(ImVec2(tx, ty), ImGui::GetColorU32(missing ? ui::col::text_dim : ui::col::text), proj_name.c_str());
			if (missing) {
				const float nx = tx + ImGui::CalcTextSize(proj_name.c_str()).x + 8.0f;
				ImGui::PushFont(nullptr, ui::kFontSizeSmall);
				const ImVec2 ms = ImGui::CalcTextSize("Missing");
				const ImVec2 pm(nx, ty + (line - ms.y) * 0.5f - 1.0f);
				dl->AddRectFilled(pm, ImVec2(pm.x + ms.x + 10.0f, pm.y + ms.y + 2.0f), ImGui::GetColorU32(ui::col::alpha(ui::col::warning, 0.18f)), 4.0f);
				dl->AddText(ImVec2(pm.x + 5.0f, pm.y + 1.0f), ImGui::GetColorU32(ui::col::warning), "Missing");
				ImGui::PopFont();
			}

			ImGui::PushFont(nullptr, ui::kFontSizeSmall);
			const ImVec2 ps = ImGui::CalcTextSize(proj_path.c_str());
			const float py = ty + line + 2.0f;
			ImGui::PushStyleColor(ImGuiCol_Text, ui::col::text_faint);
			ImGui::RenderTextEllipsis(dl, ImVec2(tx, py), ImVec2(text_right, py + small_line), text_right,
				proj_path.c_str(), nullptr, &ps);
			ImGui::PopStyleColor();
			ImGui::PopFont();

			ImGui::PopID();
		}
		ImGui::PopStyleVar();

		ImGui::EndChild();
		ImGui::PopStyleColor();

		if (!remove_path.empty() && on_recent_remove) on_recent_remove(remove_path);
		else if (!open_path.empty() && on_project_open) on_project_open(open_path);
	}
}
