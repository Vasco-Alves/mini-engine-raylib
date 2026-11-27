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

	} // namespace

	void SceneHierarchyPanel::set_context(me::Registry* context) {
		m_Context = context;
		m_SelectionContext = me::entity::null;
		m_RenamingEntity = me::entity::null;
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

		// Deselect when clicking empty space.
		if (ImGui::IsMouseDown(0) && ImGui::IsWindowHovered()) {
			m_SelectionContext = me::entity::null;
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
				me::entity::entity_id dropped_entity = *(const me::entity::entity_id*)payload->Data;
				auto* dropped_transform = m_Context->try_get_component<me::components::TransformComponent>(dropped_entity);

				if (dropped_transform && dropped_transform->parent != me::entity::null) {
					// Keep the world position: the world translation becomes the
					// new root-local position. Undoable.
					Vector3 world_pos = {
						dropped_transform->model_matrix.m12,
						dropped_transform->model_matrix.m13,
						dropped_transform->model_matrix.m14
					};
					command_history.AddCommand(std::make_unique<editor::ReparentCommand>(
						*m_Context, dropped_entity, me::entity::null, world_pos));
				}
			}
			ImGui::EndDragDropTarget();
		}

		ImGui::EndChild();
		ImGui::End();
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
			m_SelectionContext = raw->created_id(); // auto-select the new entity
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

		// While renaming, the row becomes a text field (children reappear after).
		if (m_RenamingEntity == entity) {
			draw_rename_field(entity, command_history);
			return;
		}

		const std::string display_name = entity_name(*m_Context, entity);
		const bool selected = (m_SelectionContext == entity);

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
			dl->AddText(ImVec2(x + ImGui::GetFontSize() * 1.35f, y),
				ImGui::GetColorU32(selected ? ImGuiCol_Text : ImGuiCol_Text), display_name.c_str());
		}

		if (ImGui::IsItemClicked()) {
			m_SelectionContext = entity;
		}

		// Double-click the name -> rename in place
		if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
			begin_rename(entity);
		}

		// ==========================================
		// DRAG & DROP SOURCE (Pick up the entity)
		// ==========================================
		if (ImGui::BeginDragDropSource()) {
			ImGui::SetDragDropPayload("HIERARCHY_ENTITY", &entity, sizeof(me::entity::entity_id));
			ImGui::Text(ICON_FA_ARROWS_UP_DOWN_LEFT_RIGHT "  Move %s", display_name.c_str());
			ImGui::EndDragDropSource();
		}

		// ==========================================
		// DRAG & DROP TARGET (Drop onto another entity to parent it)
		// ==========================================
		if (ImGui::BeginDragDropTarget()) {
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("HIERARCHY_ENTITY")) {
				me::entity::entity_id dropped_entity = *(const me::entity::entity_id*)payload->Data;

				// Make sure we aren't dropping it onto itself
				if (dropped_entity != entity) {
					auto* dropped_transform = m_Context->try_get_component<me::components::TransformComponent>(dropped_entity);

					// SAFETY CHECK: Prevent Cyclic Dependencies!
					bool is_cyclic = false;
					me::entity::entity_id curr = entity;
					while (curr != me::entity::null) {
						if (curr == dropped_entity) {
							is_cyclic = true;
							break;
						}
						auto* curr_t = m_Context->try_get_component<me::components::TransformComponent>(curr);
						curr = curr_t ? curr_t->parent : me::entity::null;
					}

					if (!is_cyclic && dropped_transform) {
						Vector3 trueWorldPos = {
							dropped_transform->model_matrix.m12,
							dropped_transform->model_matrix.m13,
							dropped_transform->model_matrix.m14
						};

						// Convert World -> Local relative to the new parent,
						// then reparent through the undo history.
						Matrix invParent = MatrixInvert(transform->model_matrix);
						Vector3 localPos = Vector3Transform(trueWorldPos, invParent);

						command_history.AddCommand(std::make_unique<editor::ReparentCommand>(
							*m_Context, dropped_entity, entity, localPos));
					}
				}
			}
			ImGui::EndDragDropTarget();
		}

		// --- Right-Click Specific Entity ---
		if (ImGui::BeginPopupContextItem()) {

			if (ImGui::MenuItem(ICON_FA_CIRCLE_DOT "  Create Empty Child")) {
				auto cmd = std::make_unique<editor::CreateEntityCommand>(*m_Context, "New Child Entity", entity);
				auto* raw = cmd.get();
				command_history.AddCommand(std::move(cmd));
				m_SelectionContext = raw->created_id();
			}

			if (ImGui::MenuItem(ICON_FA_PEN "  Rename", "F2")) {
				begin_rename(entity);
			}

			if (ImGui::MenuItem(ICON_FA_CLONE "  Duplicate", "Ctrl+D")) {
				auto cmd = std::make_unique<editor::DuplicateEntityCommand>(*m_Context, entity);
				auto* raw = cmd.get();
				command_history.AddCommand(std::move(cmd));
				m_SelectionContext = raw->clone_id();
			}

			// Unparent Option (undoable)
			if (transform->parent != me::entity::null) {
				if (ImGui::MenuItem(ICON_FA_ARROW_TURN_UP "  Unparent (Move to Root)")) {
					Vector3 world_pos = {
						transform->model_matrix.m12,
						transform->model_matrix.m13,
						transform->model_matrix.m14
					};
					command_history.AddCommand(std::make_unique<editor::ReparentCommand>(
						*m_Context, entity, me::entity::null, world_pos));
				}
			}

			ImGui::Separator();

			ImGui::PushStyleColor(ImGuiCol_Text, ui::col::danger);
			if (ImGui::MenuItem(ICON_FA_TRASH_CAN "  Delete", "Del")) {
				// Undoable: snapshots the whole entity (components + hierarchy).
				// Children are orphaned to root, exactly like the Delete key.
				command_history.AddCommand(std::make_unique<editor::DeleteEntityCommand>(*m_Context, entity));

				if (m_SelectionContext == entity) {
					m_SelectionContext = me::entity::null;
				}
			}
			ImGui::PopStyleColor();
			ImGui::EndPopup();
		}

		// ==========================================
		// RECURSIVE DRAWING
		// ==========================================
		if (opened) {
			if (!flat) {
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
