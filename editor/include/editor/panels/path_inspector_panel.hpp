#pragma once

#include <imgui.h>

#include <mini-engine-raylib/render/path_record.hpp>

namespace me::components {
	struct CameraComponent;
	struct TransformComponent;
}
namespace me::systems {
	class RaytracerSystem;
}

namespace editor {

	// The path inspector (Render mode): pick a pixel of the path-traced image
	// and see one of its paths drawn over the view, with what happened at each
	// vertex: the surface, the light samples and their shadow rays, the bounce
	// and what each step added to the pixel. The CPU tracer re-traces the path
	// every frame, so it follows the scene and the settings as they change; the
	// GPU renders with the same algorithm.
	class PathInspectorPanel {
	public:
		void on_imgui_render(me::systems::RaytracerSystem& raytracer,
			const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform);

		// While picking, a click in the viewport picks a pixel (instead of
		// setting the depth-of-field focus).
		bool picking() const { return m_Picking; }
		// A pixel picked in the viewport, as a fraction of the image (0..1).
		void pick(float u, float v);

		// The path over the viewport image (origin and size: the image on screen).
		void draw_overlay(ImDrawList* draw_list, ImVec2 origin, ImVec2 size,
			const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform) const;

		// Forgets the pixel (Render mode ended).
		void clear();

	private:
		void draw_vertex(const me::raytracing::PathVertex& v, int index, bool last);

		bool m_Picking = false;
		bool m_HasPick = false;
		float m_U = 0.0f, m_V = 0.0f;  // the picked pixel, as a fraction of the image
		int m_Sample = 0;
		me::raytracing::PathRecord m_Record;
		int m_Hovered = -1;            // vertex under the mouse in the list (-1: none)
	};

} // namespace editor
