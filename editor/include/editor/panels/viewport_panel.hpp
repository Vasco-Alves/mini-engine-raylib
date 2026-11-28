#pragma once

#include <raylib.h>
#include <string>
#include <vector>
#include <mini-ecs/registry.hpp>
#include <mini-ecs/entity.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include "editor/core/icommands.hpp"

namespace me::systems { class RaytracerSystem; }
namespace editor { class PathInspectorPanel; }

namespace editor {

	class ViewportPanel {
	public:
		void on_start();
		void on_shutdown() const;

		void begin_render();
		void end_render();

		void on_imgui_render(
			me::components::TransformComponent& cam_transform,
			me::components::CameraComponent& camera,
			me::Entity selected_entity,      // the active entity: carries the gizmo
			// What a gizmo drag moves: the selected entities with no selected
			// ancestor (SceneHierarchyPanel::selection_roots).
			const std::vector<me::entity::entity_id>& selection_roots,
			int gizmo_type,
			editor::CommandHistory& command_history,
			Texture2D* raytraced_texture,
			bool is_render_mode,
			bool is_play_mode,
			me::systems::RaytracerSystem* raytracer,
			// Render mode: picks pixels and draws their path over the image.
			PathInspectorPanel* path_inspector = nullptr
		);

		bool is_focused() const { return m_IsFocused; }
		bool is_hovered() const { return m_IsHovered; }

		Vector2 get_bounds() const { return m_Bounds; }

	private:
		// The ray under the mouse, from the editor camera through the viewport
		// whose top-left corner is `viewport_pos` (screen space).
		Ray mouse_ray(Vector2 viewport_pos, const me::components::TransformComponent& cam_transform,
			const me::components::CameraComponent& camera) const;
		// A Content Browser item dropped on the viewport (Edit mode): models are
		// placed where the mouse points, scripts attach to the object under it.
		void handle_asset_drop(const std::string& vfs_path, const Ray& ray, editor::CommandHistory& command_history);

	private:
		RenderTexture2D m_Texture;
		Vector2 m_Bounds = { 1080.0f, 720.0f };

		bool m_IsFocused = false;
		bool m_IsHovered = false;
	};

}