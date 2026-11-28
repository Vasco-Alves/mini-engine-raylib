#include "editor/panels/scene_hierarchy_panel.hpp"
#include "editor/core/entity_commands.hpp"
#include "editor/core/spawn.hpp"
#include "editor/ui/entity_icon.hpp"
#include "editor/ui/ui.hpp"

#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <string>
#include <cstdio>
#include <memory>
#include <raylib.h>
#include <raymath.h>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/ecs/audio_components.hpp>
#include <mini-engine-raylib/assets/assets.hpp>
#include <mini-engine-raylib/audio/audio.hpp>

namespace editor {

	namespace {

		std::string entity_name(me::Registry& reg, me::entity::entity_id e) {
			auto* tag = reg.try_get_component<me::components::TagComponent>(e);
			if (tag && !tag->name.empty()) return tag->name;
			return "Entity " + std::to_string(e);
		}

		std::string to_lower(std::string s) {
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
			return s;
		}

		// True when `ancestor` is `entity` or one of its parents. Bounded, since
		// a corrupt scene can hold a parent cycle.
		bool is_self_or_ancestor(me::Registry& reg, me::entity::entity_id ancestor, me::entity::entity_id entity) {
			for (int depth = 0; entity != me::entity::null && depth < 1024; ++depth) {
				if (entity == ancestor) return true;
				auto* t = reg.try_get_component<me::components::TransformComponent>(entity);
				entity = t ? t->parent : me::entity::null;
			}
			return false;
		}

	} // namespace

	void SceneHierarchyPanel::set_context(me::Registry* context) {
		m_Context = context;
		set_selected_entity(me::entity::null);
		m_RenamingEntity = me::entity::null;
		m_RowOrder.clear();
	}

	// =====================================================================
	// SELECTION
	// =====================================================================

	bool SceneHierarchyPanel::is_selected(me::entity::entity_id entity) const {
		return entity != me::entity::null &&
			std::find(m_Selection.begin(), m_Selection.end(), entity) != m_Selection.end();
	}

	void SceneHierarchyPanel::set_selected_entity(me::entity::entity_id entity) {
		m_Selection.clear();
		if (entity != me::entity::null) m_Selection.push_back(entity);
		m_SelectionContext = entity;
		m_RangeAnchor = entity;
		m_PendingClick = me::entity::null;
	}

	void SceneHierarchyPanel::toggle_selected(me::entity::entity_id entity) {
		if (entity == me::entity::null) return;
		auto it = std::find(m_Selection.begin(), m_Selection.end(), entity);
		if (it != m_Selection.end()) {
			m_Selection.erase(it);
			if (m_SelectionContext == entity)
				m_SelectionContext = m_Selection.empty() ? me::entity::null : m_Selection.back();
		} else {
			m_Selection.push_back(entity);
			m_SelectionContext = entity;
		}
		m_RangeAnchor = entity;
	}

	void SceneHierarchyPanel::set_selection(const std::vector<me::entity::entity_id>& entities, me::entity::entity_id active) {
		m_Selection.clear();
		for (auto e : entities)
			if (e != me::entity::null && !is_selected(e)) m_Selection.push_back(e);
		m_SelectionContext = is_selected(active) ? active
			: (m_Selection.empty() ? me::entity::null : m_Selection.back());
		m_RangeAnchor = m_SelectionContext;
		m_PendingClick = me::entity::null;
	}

	void SceneHierarchyPanel::select_all() {
		if (!m_Context) return;
		std::vector<me::entity::entity_id> all;
		for (auto [e, t] : m_Context->view<me::components::TransformComponent>()) {
			(void)t;
			all.push_back(e);
		}
		set_selection(all, m_SelectionContext);
	}

	std::vector<me::entity::entity_id> SceneHierarchyPanel::selection_roots() const {
		std::vector<me::entity::entity_id> roots;
		if (!m_Context) return roots;
		for (auto e : m_Selection) {
			if (!m_Context->is_alive(e)) continue;
			auto* t = m_Context->try_get_component<me::components::TransformComponent>(e);
			bool covered = false;
			me::entity::entity_id p = t ? t->parent : me::entity::null;
			for (int depth = 0; p != me::entity::null && depth < 1024; ++depth) {
				if (is_selected(p)) { covered = true; break; }
				auto* pt = m_Context->try_get_component<me::components::TransformComponent>(p);
				p = pt ? pt->parent : me::entity::null;
			}
			if (!covered) roots.push_back(e);
		}
		return roots;
	}

	void SceneHierarchyPanel::prune_selection() {
		if (!m_Context) return;
		const size_t before = m_Selection.size();
		m_Selection.erase(std::remove_if(m_Selection.begin(), m_Selection.end(),
			[this](me::entity::entity_id e) { return !m_Context->is_alive(e); }), m_Selection.end());
		if (m_Selection.size() != before && !is_selected(m_SelectionContext))
			m_SelectionContext = m_Selection.empty() ? me::entity::null : m_Selection.back();
		if (m_SelectionContext != me::entity::null && !m_Context->is_alive(m_SelectionContext))
			m_SelectionContext = me::entity::null;
	}

	void SceneHierarchyPanel::select_range(me::entity::entity_id to) {
		auto a = std::find(m_RowOrder.begin(), m_RowOrder.end(), m_RangeAnchor);
		auto b = std::find(m_RowOrder.begin(), m_RowOrder.end(), to);
		if (a == m_RowOrder.end() || b == m_RowOrder.end()) {
			set_selected_entity(to);
			return;
		}
		if (a > b) std::swap(a, b);
		const auto anchor = m_RangeAnchor;
		set_selection(std::vector<me::entity::entity_id>(a, b + 1), to);
		m_RangeAnchor = anchor; // further Shift+clicks pivot around the same row
	}

	std::vector<me::entity::entity_id> SceneHierarchyPanel::drag_movers(me::entity::entity_id dragged) const {
		if (is_selected(dragged)) return selection_roots();
		return { dragged };
	}

	// =====================================================================
	// OPERATIONS ON THE SELECTION
	// =====================================================================

	void SceneHierarchyPanel::delete_selection(editor::CommandHistory& command_history) {
		if (!m_Context) return;
		std::vector<me::entity::entity_id> targets;
		for (auto e : m_Selection)
			if (m_Context->is_alive(e)) targets.push_back(e);
		if (targets.empty()) return;
		// Undoable: snapshots the entities (components + hierarchy). Children
		// left out of the selection are orphaned to the root.
		command_history.AddCommand(std::make_unique<editor::DeleteEntitiesCommand>(*m_Context, targets));
		set_selected_entity(me::entity::null);
	}

	void SceneHierarchyPanel::duplicate_selection(editor::CommandHistory& command_history) {
		if (!m_Context) return;
		auto batch = std::make_unique<editor::BatchCommand>();
		std::vector<std::pair<me::entity::entity_id, editor::DuplicateEntityCommand*>> dups;
		for (auto e : m_Selection) {
			if (!m_Context->is_alive(e)) continue;
			auto cmd = std::make_unique<editor::DuplicateEntityCommand>(*m_Context, e);
			dups.push_back({ e, cmd.get() });
			batch->add(std::move(cmd));
		}
		if (batch->empty()) return;
		command_history.AddCommand(std::move(batch));

		// The copies become the selection, the active one's copy active.
		std::vector<me::entity::entity_id> clones;
		me::entity::entity_id active_clone = me::entity::null;
		for (const auto& [source, cmd] : dups) {
			if (cmd->clone_id() == me::entity::null) continue;
			clones.push_back(cmd->clone_id());
			if (source == m_SelectionContext) active_clone = cmd->clone_id();
		}
		set_selection(clones, active_clone);
	}

	void SceneHierarchyPanel::unparent_selection(editor::CommandHistory& command_history) {
		if (!m_Context) return;
		auto batch = std::make_unique<editor::BatchCommand>();
		for (auto e : selection_roots()) {
			auto* t = m_Context->try_get_component<me::components::TransformComponent>(e);
			if (!t || t->parent == me::entity::null) continue;
			batch->add(std::make_unique<editor::ReparentCommand>(*m_Context, e, me::entity::null)); // stays put in the world
		}
		if (!batch->empty()) command_history.AddCommand(std::move(batch));
	}

	void SceneHierarchyPanel::begin_rename(me::entity::entity_id entity) {
		if (!m_Context || entity == me::entity::null || !m_Context->is_alive(entity)) return;

		m_RenamingEntity = entity;
		m_RenameFocusPending = true;

		auto* tag = m_Context->try_get_component<me::components::TagComponent>(entity);
		std::string current = (tag && !tag->name.empty()) ? tag->name : ("Entity " + std::to_string(entity));
		snprintf(m_RenameBuffer, sizeof(m_RenameBuffer), "%s", current.c_str());
	}

	void SceneHierarchyPanel::on_imgui_render(editor::CommandHistory& command_history) {
		if (!m_Context) return;
		prune_selection();
		m_RowOrderBuilding.clear();

		ImGui::Begin("Scene Hierarchy");

		// ------------------------------------------------------------------
		// Header: search field + create button. Creating used to hide behind a
		// right-click on empty space; the "+" makes it discoverable.
		// ------------------------------------------------------------------
		const float add_w = ImGui::GetFrameHeight();
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - add_w - ImGui::GetStyle().ItemSpacing.x);
		ImGui::InputTextWithHint("##HierarchySearch", ICON_FA_MAGNIFYING_GLASS "  Search", m_Filter, sizeof(m_Filter));
		ImGui::SameLine();
		if (ui::button(ICON_FA_PLUS "##AddEntity", ui::Kind::Primary, ImVec2(add_w, add_w)))
			ImGui::OpenPopup("##CreateEntityPopup");
		ui::tooltip("Create an entity");
		if (ImGui::BeginPopup("##CreateEntityPopup")) {
			draw_create_menu(command_history, me::entity::null);
			ImGui::EndPopup();
		}
		ImGui::Spacing();

		// ------------------------------------------------------------------
		// The tree (or the search results), in its own scrolling region so the
		// header stays put.
		// ------------------------------------------------------------------
		ImGui::BeginChild("##HierarchyTree");

		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 1.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f));
		bool any_entity = false;
		if (m_Filter[0] != '\0') {
			draw_filtered(command_history);
			any_entity = true;
		} else {
			// Only kick off the drawing chain at top-level entities.
			for (auto [entity, t] : m_Context->view<me::components::TransformComponent>()) {
				any_entity = true;
				if (t.parent == me::entity::null) draw_entity_node(entity, command_history);
			}
		}
		ImGui::PopStyleVar(2);

		if (!any_entity)
			ui::empty_state(ICON_FA_CUBES, "This scene is empty", "Create an entity with the + button, or right-click here.");

		// A plain click inside a multi-selection becomes a single selection on
		// release, unless it started a drag of the whole set.
		if (m_PendingClick != me::entity::null && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
			if (!m_DragStarted) set_selected_entity(m_PendingClick);
			m_PendingClick = me::entity::null;
		}
		if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) m_DragStarted = false;

		// Deselect when clicking empty space. "Empty" means no row under the
		// mouse: with Ctrl or Shift held a row doesn't take the click (ImGui
		// leaves modified clicks on tree nodes to the caller), so the window
		// alone would read as clicked.
		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered()) {
			set_selected_entity(me::entity::null);
		}

		// Right-click empty space -> create menu.
		if (ImGui::BeginPopupContextWindow("HierarchyContext", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems)) {
			draw_create_menu(command_history, me::entity::null);
			ImGui::EndPopup();
		}

		// Drag & drop into empty space to "unparent" (move to root).
		ImGui::Dummy(ImGui::GetContentRegionAvail()); // invisible drop zone filling the rest
		if (ImGui::BeginDragDropTarget()) {
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("HIERARCHY_ENTITY")) {
				const me::entity::entity_id dropped = *(const me::entity::entity_id*)payload->Data;
				auto batch = std::make_unique<editor::BatchCommand>();
				for (auto e : drag_movers(dropped)) {
					auto* t = m_Context->try_get_component<me::components::TransformComponent>(e);
					if (!t || t->parent == me::entity::null) continue;
					// Undoable; the entity stays where it is in the world.
					batch->add(std::make_unique<editor::ReparentCommand>(*m_Context, e, me::entity::null));
				}
				if (!batch->empty()) command_history.AddCommand(std::move(batch));
			}
			ImGui::EndDragDropTarget();
		}

		ImGui::EndChild();
		ImGui::End();

		m_RowOrder.swap(m_RowOrderBuilding);
	}

	void SceneHierarchyPanel::draw_create_menu(editor::CommandHistory& command_history, me::entity::entity_id parent) {
		using namespace me::components;

		// New root entities appear where the view meets the ground; under a
		// parent they stay at the parent's origin (positions are local there).
		const Vector3 ground = view_spawn_point(m_ViewEye, m_ViewTarget);
		auto create = [&](const char* name, std::optional<Shape3DComponent::Type> primitive, Vector3 position,
			std::function<void(me::Entity)> setup = nullptr, Vector3 rotation = { 0.0f, 0.0f, 0.0f }) {
			auto cmd = std::make_unique<editor::CreateEntityCommand>(*m_Context, name, parent, primitive);
			if (parent == me::entity::null) cmd->at(position, rotation);
			if (setup) cmd->with(std::move(setup));
			auto* raw = cmd.get();
			command_history.AddCommand(std::move(cmd));
			set_selected_entity(raw->created_id()); // auto-select the new entity
		};

		if (ImGui::MenuItem(ICON_FA_CIRCLE_DOT "  Empty Entity")) create("New Entity", std::nullopt, ground);

		// Common primitives one click away, instead of empty entity + Add
		// Component + picking the shape type. Cubes and spheres (2 units across)
		// rest on the ground; a plane sits just above it to avoid z-fighting.
		ImGui::SeparatorText("3D Primitives");
		const Vector3 resting = Vector3Add(ground, { 0.0f, 1.0f, 0.0f });
		if (ImGui::MenuItem(ICON_FA_CUBE "  Cube"))    create("Cube", Shape3DComponent::Cube, resting);
		if (ImGui::MenuItem(ICON_FA_GLOBE "  Sphere")) create("Sphere", Shape3DComponent::Sphere, resting);
		if (ImGui::MenuItem(ICON_FA_SQUARE "  Plane")) create("Plane", Shape3DComponent::Plane, Vector3Add(ground, { 0.0f, 0.01f, 0.0f }));

		ImGui::SeparatorText("Lights & Camera");
		if (ImGui::MenuItem(ICON_FA_LIGHTBULB "  Point Light")) {
			// Intensity 10 from 3 units up lights the ground about as brightly as
			// the default sun (10 / 3^2 = 1.1).
			create("Point Light", std::nullopt, Vector3Add(ground, { 0.0f, 3.0f, 0.0f }),
				[](me::Entity e) { e.add_component(LightComponent{ me::Color::white, 10.0f, 0.1f }); });
		}
		if (ImGui::MenuItem(ICON_FA_SUN "  Directional Light")) {
			// Same sun as a new scene's: pitched down, lighting the default view
			// from the front-left. Its position doesn't matter, only its rotation.
			create("Directional Light", std::nullopt, { 0.0f, 20.0f, 0.0f },
				[](me::Entity e) { e.add_component(DirectionalLightComponent{ me::Color::white, 1.0f }); },
				{ 35.0f, 135.0f, 0.0f });
		}
		if (ImGui::MenuItem(ICON_FA_VIDEO "  Camera")) {
			// Takes the current editor view, so Play shows what you see now. It is
			// the active (Play) camera only if the scene has none yet.
			bool has_active = false;
			for (auto [e, c] : m_Context->view<CameraComponent>()) {
				(void)e;
				if (c.active) { has_active = true; break; }
			}
			const Vector3 target = m_ViewTarget;
			create("Camera", std::nullopt, m_ViewEye, [target, has_active](me::Entity e) {
				CameraComponent cam;
				cam.target = target;
				cam.active = !has_active;
				e.add_component(cam);
			});
		}
	}

	void SceneHierarchyPanel::draw_filtered(editor::CommandHistory& command_history) {
		const std::string needle = to_lower(m_Filter);
		int shown = 0;
		for (auto [entity, t] : m_Context->view<me::components::TransformComponent>()) {
			(void)t;
			if (to_lower(entity_name(*m_Context, entity)).find(needle) == std::string::npos) continue;
			draw_entity_node(entity, command_history, /*flat*/ true);
			++shown;
		}
		if (shown == 0) {
			ImGui::Spacing();
			ImGui::TextColored(ui::col::text_faint, "No entity matches \"%s\".", m_Filter);
		}
	}

	// Inline rename: replaces the entity's row with an InputText.
	// Enter / clicking away commits (undoable); Escape cancels.
	void SceneHierarchyPanel::draw_rename_field(me::entity::entity_id entity, editor::CommandHistory& command_history) {
		ImGui::PushID((int)entity);
		ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x);

		if (m_RenameFocusPending) {
			ImGui::SetKeyboardFocusHere();
			m_RenameFocusPending = false;
		}

		bool entered = ImGui::InputText("##rename", m_RenameBuffer, sizeof(m_RenameBuffer), ImGuiInputTextFlags_EnterReturnsTrue);
		bool done = entered || ImGui::IsItemDeactivated();

		if (done) {
			bool cancelled = ImGui::IsKeyPressed(ImGuiKey_Escape);
			if (!cancelled && m_RenameBuffer[0] != '\0') {
				auto* tag = m_Context->try_get_component<me::components::TagComponent>(entity);
				me::components::TagComponent before = tag ? *tag : me::components::TagComponent{ "" };
				me::components::TagComponent after{ std::string(m_RenameBuffer) };

				if (!tag) m_Context->add_component<me::components::TagComponent>(entity, before);
				if (after.name != before.name) {
					command_history.AddCommand(std::make_unique<editor::ModifyComponentCommand<me::components::TagComponent>>(
						m_Context->get_entity(entity), before, after));
				}
			}
			m_RenamingEntity = me::entity::null;
		}

		ImGui::PopItemWidth();
		ImGui::PopID();
	}

	void SceneHierarchyPanel::draw_entity_node(me::entity::entity_id entity, editor::CommandHistory& command_history, bool flat) {
		if (!m_Context->is_alive(entity)) return;

		auto* transform = m_Context->try_get_component<me::components::TransformComponent>(entity);
		if (!transform) return;

		m_RowOrderBuilding.push_back(entity);

		// While renaming, the row becomes a text field (children reappear after).
		if (m_RenamingEntity == entity) {
			draw_rename_field(entity, command_history);
			return;
		}

		const std::string display_name = entity_name(*m_Context, entity);
		const bool selected = is_selected(entity);

		ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth |
			ImGuiTreeNodeFlags_FramePadding;
		if (selected) flags |= ImGuiTreeNodeFlags_Selected;
		// No children (or a search result): a flat leaf without the arrow.
		if (flat || transform->children.empty()) flags |= ImGuiTreeNodeFlags_Leaf;

		// The label is drawn by hand below, so the icon can have its own color.
		bool opened = ImGui::TreeNodeEx((void*)(uint64_t)(uint32_t)entity, flags, "%s", "");
		{
			const ImVec2 rmin = ImGui::GetItemRectMin();
			const ImVec2 rmax = ImGui::GetItemRectMax();
			const ui::EntityIcon icon = ui::entity_icon(*m_Context, entity);
			const float x = rmin.x + ImGui::GetTreeNodeToLabelSpacing() - 4.0f;
			const float y = rmin.y + (rmax.y - rmin.y - ImGui::GetTextLineHeight()) * 0.5f;
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddText(ImVec2(x, y), ImGui::GetColorU32(icon.color), icon.glyph);
			dl->AddText(ImVec2(x + ImGui::GetFontSize() * 1.35f, y), ImGui::GetColorU32(ImGuiCol_Text), display_name.c_str());
		}

		// Click selects; Ctrl+click adds or removes; Shift+click selects the
		// rows between the last clicked one and this one (the arrow only folds).
		// Right-clicking a row outside the selection selects it, so the menu
		// acts on what's shown.
		if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen()) {
			const ImGuiIO& io = ImGui::GetIO();
			if (io.KeyCtrl) toggle_selected(entity);
			else if (io.KeyShift) select_range(entity);
			else if (selected && m_Selection.size() > 1) m_PendingClick = entity;
			else set_selected_entity(entity);
		}
		if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && !selected) set_selected_entity(entity);

		// Double-click the name -> rename in place
		if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
			begin_rename(entity);
		}

		// ==========================================
		// DRAG & DROP SOURCE (pick up the entity, or the whole selection)
		// ==========================================
		if (ImGui::BeginDragDropSource()) {
			m_DragStarted = true;
			ImGui::SetDragDropPayload("HIERARCHY_ENTITY", &entity, sizeof(me::entity::entity_id));
			const size_t movers = drag_movers(entity).size();
			if (movers > 1) ImGui::Text(ICON_FA_ARROWS_UP_DOWN_LEFT_RIGHT "  Move %d entities", (int)movers);
			else ImGui::Text(ICON_FA_ARROWS_UP_DOWN_LEFT_RIGHT "  Move %s", display_name.c_str());
			ImGui::EndDragDropSource();
		}

		// ==========================================
		// DRAG & DROP TARGET (drop onto another entity to parent it)
		// ==========================================
		if (ImGui::BeginDragDropTarget()) {
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("HIERARCHY_ENTITY")) {
				const me::entity::entity_id dropped = *(const me::entity::entity_id*)payload->Data;

				auto batch = std::make_unique<editor::BatchCommand>();
				for (auto mover : drag_movers(dropped)) {
					// Not onto itself or into its own subtree (a parent cycle).
					if (is_self_or_ancestor(*m_Context, mover, entity)) continue;
					auto* mover_t = m_Context->try_get_component<me::components::TransformComponent>(mover);
					if (!mover_t || mover_t->parent == entity) continue;

					// Undoable; the mover keeps its place, rotation and size in
					// the world (its local transform is recomputed under `entity`).
					batch->add(std::make_unique<editor::ReparentCommand>(*m_Context, mover, entity));
				}
				if (!batch->empty()) command_history.AddCommand(std::move(batch));
			}
			ImGui::EndDragDropTarget();
		}

		// --- Right-Click Specific Entity ---
		if (ImGui::BeginPopupContextItem()) {
			// Duplicate, Unparent and Delete act on the whole selection, which
			// includes this row (right-clicking selects it otherwise).
			const size_t count = m_Selection.size();
			const std::string several = count > 1 ? " " + std::to_string(count) + " Entities" : "";

			if (ImGui::MenuItem(ICON_FA_CIRCLE_DOT "  Create Empty Child")) {
				auto cmd = std::make_unique<editor::CreateEntityCommand>(*m_Context, "New Child Entity", entity);
				auto* raw = cmd.get();
				command_history.AddCommand(std::move(cmd));
				set_selected_entity(raw->created_id());
			}

			if (ImGui::MenuItem(ICON_FA_PEN "  Rename", "F2")) {
				begin_rename(entity);
			}

			if (ImGui::MenuItem((ICON_FA_CLONE "  Duplicate" + several).c_str(), "Ctrl+D")) duplicate_selection(command_history);

			// Unparent (undoable), when something selected has a parent.
			bool any_parented = false;
			for (auto e : selection_roots()) {
				auto* t = m_Context->try_get_component<me::components::TransformComponent>(e);
				if (t && t->parent != me::entity::null) { any_parented = true; break; }
			}
			if (any_parented && ImGui::MenuItem(ICON_FA_ARROW_TURN_UP "  Unparent (Move to Root)")) {
				unparent_selection(command_history);
			}

			ImGui::Separator();

			ImGui::PushStyleColor(ImGuiCol_Text, ui::col::danger);
			if (ImGui::MenuItem((ICON_FA_TRASH_CAN "  Delete" + several).c_str(), "Del")) delete_selection(command_history);
			ImGui::PopStyleColor();
			ImGui::EndPopup();
		}

		// ==========================================
		// RECURSIVE DRAWING
		// ==========================================
		// The menu may have created entities (Duplicate, Create Child), which
		// can reallocate the component storage `transform` points into, or
		// deleted this one (its children were orphaned to the root).
		transform = m_Context->is_alive(entity)
			? m_Context->try_get_component<me::components::TransformComponent>(entity) : nullptr;
		if (opened) {
			if (!flat && transform) {
				// Copy the vector so the iterator survives a child being deleted mid-loop
				auto children_copy = transform->children;
				for (auto child_id : children_copy) {
					draw_entity_node(child_id, command_history);
				}
			}
			ImGui::TreePop();
		}
	}
}
