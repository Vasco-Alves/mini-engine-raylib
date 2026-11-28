#include "editor/panels/content_browser_panel.hpp"
#include "editor/ui/ui.hpp"
#include "editor/utils/file_dialogs.hpp"
#include <mini-engine-raylib/scene/scene_manager.hpp>
#include <mini-engine-raylib/core/engine.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/assets/assets.hpp>
#include <mini-engine-raylib/core/file_system.hpp>
#include <mini-engine-raylib/core/events.hpp>
#include <mini-engine-raylib/audio/audio.hpp>
#include <mini-ecs/registry.hpp>
#include <imgui.h>
#include <imgui_internal.h> // RenderTextEllipsis (tile labels)
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <system_error>
#include <vector>

namespace editor {

	namespace {

		struct FileKind {
			const char* icon;
			ImVec4 color;
			const char* type;
			const char* hint; // what you can do with it (tooltip)
		};

		std::string to_lower(std::string s) {
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
			return s;
		}

		bool ends_with(const std::string& s, const std::string& suffix) {
			return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
		}

		// Icon, color and a type name per asset kind, so the grid reads at a
		// glance instead of "[DIR]" / "[SCN]" text tags.
		FileKind classify(const std::filesystem::path& path, bool is_dir) {
			namespace col = ui::col;
			if (is_dir) return { ICON_FA_FOLDER, ImVec4(0.93f, 0.74f, 0.33f, 1.0f), "Folder", "Double-click to open" };
			const std::string name = to_lower(path.filename().string());
			const std::string ext = to_lower(path.extension().string());
			if (ends_with(name, ".anim.json")) return { ICON_FA_FILM, col::info, "Animation tracks", "Loaded with its scene" };
			if (ext == ".json") return { ICON_FA_MOUNTAIN_SUN, col::accent_text, "Scene", "Double-click to open" };
			if (ext == ".lua") return { ICON_FA_FILE_CODE, col::success, "Lua script", "Drag onto an object in the viewport or the Inspector" };
			const ImVec4 model_col(0.96f, 0.58f, 0.36f, 1.0f);
			if (ext == ".glb" || ext == ".obj")
				return { ICON_FA_CUBES, model_col, "3D model", "Drag into the viewport, or double-click, to add it" };
			if (ext == ".gltf") return { ICON_FA_CUBES, model_col, "3D model", "The editor takes .glb and .obj: export it as .glb" };
			if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".tga" || ext == ".hdr")
				return { ICON_FA_FILE_IMAGE, ImVec4(0.92f, 0.47f, 0.72f, 1.0f), "Image", "" };
			if (ext == ".wav" || ext == ".ogg" || ext == ".mp3")
				return { ICON_FA_FILE_AUDIO, ImVec4(0.36f, 0.78f, 0.76f, 1.0f), "Sound", "Double-click to preview; drag onto an Audio Source" };
			return { ICON_FA_FILE, col::text_dim, "File", "" };
		}

	} // namespace

	void ContentBrowserPanel::set_project_path(const std::filesystem::path& path) {
		m_ProjectPath = path;
		m_CurrentDirectory = m_ProjectPath / "assets";
		m_Selected.clear();
	}

	void ContentBrowserPanel::list_directory() {
		// Folders first, then files, each alphabetically; dotfiles (the play
		// snapshot, etc.) stay hidden.
		std::error_code ec;
		m_Entries.clear();
		for (const auto& de : std::filesystem::directory_iterator(m_CurrentDirectory, ec)) {
			std::string name = de.path().filename().string();
			if (name.empty() || name[0] == '.') continue;
			m_Entries.push_back({ de.path(), name, de.is_directory(ec) });
		}
		std::sort(m_Entries.begin(), m_Entries.end(), [](const Entry& a, const Entry& b) {
			if (a.is_dir != b.is_dir) return a.is_dir;
			return to_lower(a.name) < to_lower(b.name);
		});
		m_ListedDir = m_CurrentDirectory;
		m_ListedAt = ImGui::GetTime();
	}

	void ContentBrowserPanel::on_imgui_render() {
		ImGui::Begin("Content Browser");

		// The folder may have been removed outside the editor.
		std::error_code ec;
		if (!std::filesystem::is_directory(m_CurrentDirectory, ec)) m_CurrentDirectory = m_ProjectPath / "assets";

		draw_header();

		// The listing is cached (reading the folder every frame was a directory
		// walk per frame): it is read again on navigation, after the panel's own
		// changes or an import (refresh()), and once a second for changes made
		// outside the editor.
		if (m_ListedDir != m_CurrentDirectory || m_ListedAt < 0.0 || ImGui::GetTime() - m_ListedAt > 1.0)
			list_directory();
		const std::vector<Entry>& entries = m_Entries;

		ImGui::BeginChild("##ContentGrid");

		// --- Right click on empty space ---
		if (ImGui::BeginPopupContextWindow("ContentBrowserBackground", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems)) {
			draw_new_menu_items();
			ImGui::Separator();
			if (ImGui::MenuItem(ICON_FA_ARROW_UP_RIGHT_FROM_SQUARE "  Show in Explorer")) {
				editor::utils::open_folder_dialog(std::filesystem::absolute(m_CurrentDirectory).string());
			}
			ImGui::EndPopup();
		}

		if (entries.empty()) {
			ui::empty_state(ICON_FA_FOLDER_OPEN, "This folder is empty", "Use + or right-click to add a folder or a Lua script.");
		}

		// --- Tile grid ---
		const float scale = ui::ui_scale();
		const float thumb = 50.0f * scale;
		const float pad = 8.0f;
		const float tile_w = thumb + 36.0f * scale;
		const float label_h = ImGui::GetTextLineHeight();
		const float tile_h = pad + thumb + 6.0f + label_h + pad;
		const float spacing = 6.0f;
		const int columns = std::max(1, (int)((ImGui::GetContentRegionAvail().x + spacing) / (tile_w + spacing)));

		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(spacing, spacing));
		ImDrawList* dl = ImGui::GetWindowDrawList();
		int index = 0;
		bool clicked_empty = ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

		for (const Entry& entry : entries) {
			if (index++ % columns != 0) ImGui::SameLine();
			const FileKind kind = classify(entry.path, entry.is_dir);
			ImGui::PushID(entry.name.c_str());

			const ImVec2 p = ImGui::GetCursorScreenPos();
			ImGui::InvisibleButton("##Tile", ImVec2(tile_w, tile_h));
			const bool hovered = ImGui::IsItemHovered();
			if (ImGui::IsItemClicked(ImGuiMouseButton_Left) || ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
				m_Selected = entry.path;
				clicked_empty = false;
			}

			// --- Drag & drop source ---
			if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
				std::string relative_vfs = "game://" + std::filesystem::relative(entry.path, m_ProjectPath / "assets").string();
				std::replace(relative_vfs.begin(), relative_vfs.end(), '\\', '/');
				ImGui::SetDragDropPayload("CONTENT_BROWSER_ITEM", relative_vfs.c_str(), relative_vfs.size() + 1);
				ImGui::TextColored(kind.color, "%s", kind.icon);
				ImGui::SameLine();
				ImGui::TextUnformatted(entry.name.c_str());
				ImGui::EndDragDropSource();
			}

			// --- Right click on an item ---
			if (ImGui::BeginPopupContextItem("##ItemMenu")) {
				if (ImGui::MenuItem(ICON_FA_FOLDER_OPEN "  Open")) open_item(entry.path, entry.is_dir);
				ImGui::Separator();
				ImGui::PushStyleColor(ImGuiCol_Text, ui::col::danger);
				if (ImGui::MenuItem(ICON_FA_TRASH_CAN "  Delete...")) m_PendingDelete = entry.path;
				ImGui::PopStyleColor();
				ImGui::EndPopup();
			}

			if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
				open_item(entry.path, entry.is_dir);
			}

			if (hovered && !ImGui::IsMouseDragging(ImGuiMouseButton_Left) && ImGui::BeginItemTooltip()) {
				ImGui::TextUnformatted(entry.name.c_str());
				ImGui::TextColored(ui::col::text_dim, "%s", kind.type);
				if (*kind.hint) ImGui::TextColored(ui::col::text_faint, "%s", kind.hint);
				ImGui::EndTooltip();
			}

			// --- Tile ---
			const bool selected = (m_Selected == entry.path);
			const ImVec2 q(p.x + tile_w, p.y + tile_h);
			if (selected) {
				dl->AddRectFilled(p, q, ImGui::GetColorU32(ui::col::alpha(ui::col::accent, 0.24f)), 6.0f);
				dl->AddRect(p, q, ImGui::GetColorU32(ui::col::alpha(ui::col::accent, 0.65f)), 6.0f);
			} else if (hovered) {
				dl->AddRectFilled(p, q, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.05f)), 6.0f);
			}

			ImGui::PushFont(nullptr, thumb * 0.66f);
			const ImVec2 isz = ImGui::CalcTextSize(kind.icon);
			dl->AddText(ImVec2(p.x + (tile_w - isz.x) * 0.5f, p.y + pad + (thumb - isz.y) * 0.5f), ImGui::GetColorU32(kind.color), kind.icon);
			ImGui::PopFont();

			const float ty = p.y + pad + thumb + 6.0f;
			const ImVec2 lsz = ImGui::CalcTextSize(entry.name.c_str());
			if (lsz.x <= tile_w - 8.0f) {
				dl->AddText(ImVec2(p.x + (tile_w - lsz.x) * 0.5f, ty), ImGui::GetColorU32(ImGuiCol_Text), entry.name.c_str());
			} else {
				ImGui::RenderTextEllipsis(dl, ImVec2(p.x + 4.0f, ty), ImVec2(q.x - 4.0f, ty + label_h), q.x - 4.0f,
					entry.name.c_str(), nullptr, &lsz);
			}

			ImGui::PopID();
		}
		ImGui::PopStyleVar();

		// Clicking empty space clears the selection.
		if (clicked_empty) m_Selected.clear();

		ImGui::EndChild();

		draw_modals();
		ImGui::End();
	}

	void ContentBrowserPanel::draw_header() {
		const std::filesystem::path root = m_ProjectPath / "assets";
		const bool at_root = (m_CurrentDirectory == root);

		if (at_root) ImGui::BeginDisabled();
		if (ui::icon_button(ICON_FA_ARROW_LEFT)) {
			m_CurrentDirectory = m_CurrentDirectory.parent_path();
			m_Selected.clear();
		}
		if (at_root) ImGui::EndDisabled();
		ui::tooltip("Up one folder");

		// Clickable path: each folder jumps back to it.
		std::error_code ec;
		const std::filesystem::path rel = std::filesystem::relative(m_CurrentDirectory, m_ProjectPath, ec);
		std::filesystem::path accum = m_ProjectPath;
		int i = 0;
		for (const auto& part : rel) {
			accum /= part;
			ImGui::SameLine(0.0f, i == 0 ? 6.0f : 2.0f);
			if (i > 0) {
				ImGui::AlignTextToFramePadding();
				ImGui::TextColored(ui::col::text_faint, ICON_FA_CHEVRON_RIGHT);
				ImGui::SameLine(0.0f, 2.0f);
			}
			ImGui::PushID(i++);
			const bool current = (accum == m_CurrentDirectory);
			ImGui::PushStyleColor(ImGuiCol_Text, current ? ui::col::text : ui::col::text_dim);
			if (ui::button(part.string().c_str(), ui::Kind::Ghost) && !current) {
				m_CurrentDirectory = accum;
				m_Selected.clear();
			}
			ImGui::PopStyleColor();
			ImGui::PopID();
		}

		// New / show-in-Explorer, right-aligned.
		const float bw = ImGui::GetFrameHeight();
		const float right_x = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw * 2.0f - 2.0f;
		ImGui::SameLine(std::max(right_x, ImGui::GetCursorPosX() + 8.0f));
		if (ui::icon_button(ICON_FA_PLUS)) ImGui::OpenPopup("##NewAssetPopup");
		ui::tooltip("New folder or Lua script");
		ImGui::SameLine(0.0f, 2.0f);
		if (ui::icon_button(ICON_FA_ARROW_UP_RIGHT_FROM_SQUARE)) {
			editor::utils::open_folder_dialog(std::filesystem::absolute(m_CurrentDirectory).string());
		}
		ui::tooltip("Show in Explorer");
		if (ImGui::BeginPopup("##NewAssetPopup")) {
			draw_new_menu_items();
			ImGui::EndPopup();
		}

		ImGui::Separator();
	}

	void ContentBrowserPanel::draw_new_menu_items() {
		if (ImGui::MenuItem(ICON_FA_FOLDER_PLUS "  New Folder")) {
			m_ShowNewFolderModal = true;
			snprintf(m_NewItemName, sizeof(m_NewItemName), "%s", "NewFolder");
		}
		if (ImGui::MenuItem(ICON_FA_FILE_CODE "  New Lua Script")) {
			m_ShowNewScriptModal = true;
			snprintf(m_NewItemName, sizeof(m_NewItemName), "%s", "new_script");
		}
	}

	void ContentBrowserPanel::open_item(const std::filesystem::path& path, bool is_dir) {
		if (is_dir) {
			m_CurrentDirectory = path;
			m_Selected.clear();
			return;
		}

		const std::string name = to_lower(path.filename().string());
		const std::string ext = to_lower(path.extension().string());
		std::string relative_vfs = "game://" + std::filesystem::relative(path, m_ProjectPath / "assets").string();
		std::replace(relative_vfs.begin(), relative_vfs.end(), '\\', '/');

		if (ext == ".json" && !ends_with(name, ".anim.json")) {
			// Ask the editor to open it: the editor prompts about unsaved
			// changes first, then loads and updates the current-scene path
			// (loading directly here would leave Ctrl+S pointed at the OLD
			// scene file and a stale undo history).
			me::get_event_bus().publish<me::events::SceneOpenRequestEvent>(relative_vfs);

		} else if (ext == ".glb" || ext == ".obj") {
			if (on_spawn_model) on_spawn_model(relative_vfs);

		} else if (ext == ".wav" || ext == ".ogg" || ext == ".mp3") {
			// Preview at full volume, centered in the stereo field.
			me::audio::SoundId preview_snd = me::audio::load(relative_vfs.c_str());
			me::audio::play(preview_snd, 1.0f, 1.0f, 0.5f);
		}
	}

	void ContentBrowserPanel::draw_modals() {
		const ImVec2 center(GetScreenWidth() / 2.0f, GetScreenHeight() / 2.0f);
		const ImVec2 button_size(110.0f * ui::ui_scale(), 0.0f);

		// Name prompt shared by the folder and script modals. Enter confirms,
		// Escape cancels.
		auto name_prompt = [&](const char* title, bool* show, const char* prompt, auto&& on_create) {
			if (*show) ImGui::OpenPopup(title);
			ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
			if (ImGui::BeginPopupModal(title, show, ImGuiWindowFlags_AlwaysAutoResize)) {
				ImGui::TextUnformatted(prompt);
				if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
				ImGui::SetNextItemWidth(260.0f * ui::ui_scale());
				const bool entered = ImGui::InputText("##Name", m_NewItemName, sizeof(m_NewItemName), ImGuiInputTextFlags_EnterReturnsTrue);
				ImGui::Spacing();
				const bool valid = m_NewItemName[0] != '\0';
				if (!valid) ImGui::BeginDisabled();
				const bool create = ui::button("Create", ui::Kind::Primary, button_size) || (entered && valid);
				if (!valid) ImGui::EndDisabled();
				ImGui::SameLine();
				const bool cancel = ui::button("Cancel", ui::Kind::Secondary, button_size) || ImGui::IsKeyPressed(ImGuiKey_Escape);
				if (create) on_create();
				if (create || cancel) {
					*show = false;
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
		};

		name_prompt("New Folder", &m_ShowNewFolderModal, "Folder name", [&]() {
			me::fs::create_directory((m_CurrentDirectory / m_NewItemName).string());
			refresh();
		});

		name_prompt("New Lua Script", &m_ShowNewScriptModal, "Script name", [&]() {
			std::string filename = m_NewItemName;
			if (filename.find(".lua") == std::string::npos) filename += ".lua";

			// The boilerplate every script starts from.
			std::string boilerplate =
				"-- " + filename + "\n\n"
				"function start(entity)\n\nend\n\n"
				"function update(entity, dt)\n\nend\n";

			me::fs::write_text((m_CurrentDirectory / filename).string(), boilerplate);
			refresh();
		});

		// --- Delete confirmation: it removes the files from disk ---
		if (!m_PendingDelete.empty()) ImGui::OpenPopup("Delete Asset");
		ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		bool keep_open = true;
		if (ImGui::BeginPopupModal("Delete Asset", &keep_open, ImGuiWindowFlags_AlwaysAutoResize)) {
			ImGui::TextColored(ui::col::warning, ICON_FA_TRIANGLE_EXCLAMATION);
			ImGui::SameLine();
			ImGui::Text("Delete \"%s\"?", m_PendingDelete.filename().string().c_str());
			ImGui::TextColored(ui::col::text_dim, std::filesystem::is_directory(m_PendingDelete)
				? "The folder and everything in it are deleted from disk. This can't be undone."
				: "The file is deleted from disk. This can't be undone.");
			ImGui::Spacing();
			const bool confirm = ui::button(ICON_FA_TRASH_CAN "  Delete", ui::Kind::Danger, button_size);
			ImGui::SameLine();
			const bool cancel = ui::button("Cancel", ui::Kind::Secondary, button_size) || ImGui::IsKeyPressed(ImGuiKey_Escape);
			if (confirm) {
				me::fs::remove_all(m_PendingDelete.string());
				if (m_Selected == m_PendingDelete) m_Selected.clear();
				refresh();
			}
			if (confirm || cancel) {
				m_PendingDelete.clear();
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
		if (!keep_open) m_PendingDelete.clear();
	}

}
