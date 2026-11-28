#pragma once

#include <filesystem>
#include <string>
#include <functional>
#include <vector>

namespace editor {

	class ContentBrowserPanel {
	public:
		ContentBrowserPanel() = default;

		void set_project_path(const std::filesystem::path& path);

		std::filesystem::path get_current_directory() const { return m_CurrentDirectory; }

		void on_imgui_render();

		// Reads the current folder again on the next frame (after files were
		// added or removed by the editor; outside changes show within a second).
		void refresh() { m_ListedAt = -1.0; }

		// Double-clicking a model asks the editor to add it to the scene (an
		// undoable create, placed where the view meets the ground).
		std::function<void(const std::string& vfs_path)> on_spawn_model;

	private:
		struct Entry {
			std::filesystem::path path;
			std::string name;
			bool is_dir;
		};

		// Lists the current folder into m_Entries.
		void list_directory();
		// Back button, clickable path ("assets > models") and the New menu.
		void draw_header();
		// Double-click action for a file or folder (open, add to scene, preview).
		void open_item(const std::filesystem::path& path, bool is_dir);
		void draw_new_menu_items();
		void draw_modals();

	private:
		std::filesystem::path m_ProjectPath = "";
		std::filesystem::path m_CurrentDirectory = "";
		std::filesystem::path m_Selected;      // highlighted tile (single click)

		// The current folder's listing (see on_imgui_render).
		std::vector<Entry> m_Entries;
		std::filesystem::path m_ListedDir;
		double m_ListedAt = -1.0;

		// --- Modal State Tracking ---
		bool m_ShowNewFolderModal = false;
		bool m_ShowNewScriptModal = false;
		char m_NewItemName[256] = "";
		// Deleting asks first: it removes the files from disk.
		std::filesystem::path m_PendingDelete;
	};

} // namespace editor
