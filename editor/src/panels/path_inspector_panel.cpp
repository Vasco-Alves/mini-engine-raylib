#include "editor/panels/path_inspector_panel.hpp"
#include "editor/ui/ui.hpp"

#include <imgui_internal.h> // FindWindowByName: open next to the Raytracer Settings

#include <mini-engine-raylib/core/engine.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/systems/raytracer_system.hpp>
#include <mini-ecs/registry.hpp>

#include <raymath.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>

namespace editor {

	namespace {

		using me::raytracing::PathRecord;
		using me::raytracing::PathVertex;
		using me::raytracing::ShadowSample;

		// Colours of the rays, by how each one was made.
		constexpr ImU32 kCameraRay = IM_COL32(242, 242, 242, 255);
		constexpr ImU32 kDiffuseRay = IM_COL32(255, 156, 64, 255);
		constexpr ImU32 kSpecularRay = IM_COL32(80, 210, 255, 255);
		constexpr ImU32 kGlassRay = IM_COL32(110, 240, 140, 255);
		constexpr ImU32 kShadowLit = IM_COL32(255, 226, 80, 170);
		constexpr ImU32 kShadowBlocked = IM_COL32(240, 80, 80, 170);
		constexpr ImU32 kShadowGlass = IM_COL32(255, 170, 60, 170);

		// How far to draw rays that leave the scene (to the sky, toward the sun).
		constexpr float kOpenRayLength = 200.0f;

		ImU32 ray_colour(PathVertex::Next how) {
			switch (how) {
			case PathVertex::Next::Diffuse: return kDiffuseRay;
			case PathVertex::Next::Specular:
			case PathVertex::Next::Mirror: return kSpecularRay;
			case PathVertex::Next::Reflect:
			case PathVertex::Next::Refract: return kGlassRay;
			default: return kCameraRay;
			}
		}

		ImU32 shadow_colour(const ShadowSample& s) {
			const float v = std::max({ s.visibility.x, s.visibility.y, s.visibility.z });
			if (v <= 0.0f) return kShadowBlocked;
			if (v < 0.999f) return kShadowGlass;
			return kShadowLit;
		}

		// The path tracer's pinhole camera (RaytracerSystem::generate_camera_ray),
		// run backwards: world points to the image on screen.
		struct Projector {
			Vector3 eye{}, fwd{}, right{}, up{};
			float scale_x = 1.0f, scale_y = 1.0f;
			ImVec2 origin{}, size{};
			static constexpr float kNear = 0.01f;

			Projector(const me::components::CameraComponent& camera, const me::components::TransformComponent& t,
				ImVec2 o, ImVec2 s) : origin(o), size(s) {
				eye = t.world_position();
				fwd = Vector3Normalize(Vector3Subtract({ camera.target.x, camera.target.y, camera.target.z }, eye));
				right = Vector3Normalize(Vector3CrossProduct(fwd, Vector3Normalize({ camera.up.x, camera.up.y, camera.up.z })));
				up = Vector3CrossProduct(right, fwd);
				const float tan_half = std::tan(camera.fov * 0.5f * DEG2RAD);
				scale_y = tan_half;
				scale_x = tan_half * (size.y > 0.0f ? size.x / size.y : 1.0f);
			}

			float depth(const Vector3& p) const { return Vector3DotProduct(Vector3Subtract(p, eye), fwd); }

			ImVec2 screen(const Vector3& p) const {
				const Vector3 d = Vector3Subtract(p, eye);
				const float z = std::max(Vector3DotProduct(d, fwd), kNear);
				const float nx = Vector3DotProduct(d, right) / (z * scale_x);
				const float ny = Vector3DotProduct(d, up) / (z * scale_y);
				return { origin.x + (nx + 1.0f) * 0.5f * size.x, origin.y + (1.0f - ny) * 0.5f * size.y };
			}

			// A segment, cut where it passes behind the eye. False if all of it is behind.
			bool segment(Vector3 a, Vector3 b, ImVec2& sa, ImVec2& sb) const {
				const float za = depth(a), zb = depth(b);
				if (za < kNear && zb < kNear) return false;
				if (za < kNear) a = Vector3Lerp(a, b, (kNear - za) / (zb - za));
				else if (zb < kNear) b = Vector3Lerp(b, a, (kNear - zb) / (za - zb));
				sa = screen(a);
				sb = screen(b);
				return true;
			}
		};

		std::string entity_name(uint32_t id) {
			auto& reg = me::get_registry();
			if (id != 0 && reg.is_alive(id)) {
				if (const auto* tag = reg.try_get_component<me::components::TagComponent>(id)) {
					if (!tag->name.empty()) return tag->name;
				}
			}
			return "Entity #" + std::to_string(id);
		}

		std::string rgb(const Vector3& c) {
			char buf[64];
			std::snprintf(buf, sizeof(buf), "%.3f  %.3f  %.3f", c.x, c.y, c.z);
			return buf;
		}

		Vector3 mul(const Vector3& a, const Vector3& b) { return { a.x * b.x, a.y * b.y, a.z * b.z }; }

		// A colour swatch for a linear colour, through the image's tonemap
		// (exposure, ACES, gamma) so it looks as it does on screen.
		void swatch(const char* id, const Vector3& linear, float exposure) {
			const auto aces = [&](float x) {
				x *= exposure;
				const float y = (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
				return std::sqrt(std::clamp(y, 0.0f, 1.0f));
			};
			ImGui::ColorButton(id, ImVec4(aces(linear.x), aces(linear.y), aces(linear.z), 1.0f),
				ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoAlpha, ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight()));
		}

		const char* light_name(ShadowSample::Light light) {
			switch (light) {
			case ShadowSample::Light::Point: return "Point light";
			case ShadowSample::Light::Directional: return "Directional light";
			default: return "Emitter";
			}
		}

	}

	void PathInspectorPanel::pick(float u, float v) {
		m_U = std::clamp(u, 0.0f, 1.0f);
		m_V = std::clamp(v, 0.0f, 1.0f);
		m_HasPick = true;
		m_Hovered = -1;
	}

	void PathInspectorPanel::clear() {
		m_HasPick = false;
		m_Picking = false;
		m_Record = PathRecord{};
		m_Hovered = -1;
	}

	void PathInspectorPanel::on_imgui_render(me::systems::RaytracerSystem& raytracer,
		const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform) {
		// Open as a tab next to the Raytracer Settings the first time.
		if (ImGuiWindow* settings = ImGui::FindWindowByName("Raytracer Settings"); settings && settings->DockId)
			ImGui::SetNextWindowDockID(settings->DockId, ImGuiCond_FirstUseEver);
		if (!ImGui::Begin("Path Inspector")) {
			ImGui::End();
			return;
		}

		// Re-traced every frame (one path costs next to nothing), so the path
		// follows edits, the settings and the image's resolution.
		const int w = raytracer.get_width(), h = raytracer.get_height();
		m_Record = PathRecord{};
		if (m_HasPick && w > 0 && h > 0) {
			const int x = std::min(static_cast<int>(m_U * w), w - 1);
			const int y = std::min(static_cast<int>(m_V * h), h - 1);
			m_Record = raytracer.inspect_pixel(camera, cam_transform, x, y, w, h, m_Sample);
		}

		if (ui::button(m_Picking ? ICON_FA_CROSSHAIRS "  Picking: click a pixel" : ICON_FA_CROSSHAIRS "  Pick a pixel",
			m_Picking ? ui::Kind::Primary : ui::Kind::Secondary, ImVec2(-FLT_MIN, 0.0f)))
			m_Picking = !m_Picking;
		ui::tooltip(m_Picking ? "Clicks in the view trace a pixel. Click here to go back to click-to-focus."
			: "Clicks in the view will trace a pixel's path instead of setting the focus.");

		if (m_Record.empty()) {
			ui::empty_state(ICON_FA_ROUTE, "No path yet",
				"Pick a pixel to see how the path tracer made it: every ray, what each surface did, "
				"the lights it checked and what each step added.");
			ImGui::End();
			return;
		}

		ImGui::Spacing();
		ImGui::AlignTextToFramePadding();
		ImGui::Text("Pixel %d, %d", m_Record.x, m_Record.y);
		ImGui::SameLine();
		ui::dim_text("sample");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ImGui::GetFrameHeight() * 4.0f);
		if (ImGui::InputInt("##sample", &m_Sample)) m_Sample = std::max(0, m_Sample);
		ui::tooltip("Each sample of a pixel takes its own random path; step through them.");

		if (ui::begin_properties("##path_summary")) {
			ui::property("Sample value", "What this path adds to the pixel: the sum of what each vertex adds.");
			swatch("##value", m_Record.clamped, raytracer.exposure);
			ImGui::SameLine();
			ImGui::TextUnformatted(rgb(m_Record.radiance).c_str());
			if (m_Record.clamped.x != m_Record.radiance.x || m_Record.clamped.y != m_Record.radiance.y
				|| m_Record.clamped.z != m_Record.radiance.z) {
				ui::property("After the clamp", "Firefly clamp (Raytracer Settings): a sample brighter than this is scaled down.");
				ImGui::TextUnformatted(rgb(m_Record.clamped).c_str());
			}
			ui::property("Vertices");
			ImGui::Text("%d", static_cast<int>(m_Record.vertices.size()));
			ui::end_properties();
		}

		ImGui::Spacing();
		ImGui::Separator();
		// draw_vertex sets m_Hovered for the vertex whose header is under the mouse.
		m_Hovered = -1;
		for (size_t i = 0; i < m_Record.vertices.size(); ++i) {
			ImGui::PushID(static_cast<int>(i));
			draw_vertex(m_Record.vertices[i], static_cast<int>(i), i + 1 == m_Record.vertices.size());
			ImGui::PopID();
		}

		ImGui::Spacing();
		ui::dim_text("Rays: white from the camera, orange diffuse, blue specular, green through glass; "
			"shadow rays yellow when they reach the light, red when blocked.");
		ImGui::End();
	}

	void PathInspectorPanel::draw_vertex(const PathVertex& v, int index, bool last) {
		std::string title;
		switch (v.hit) {
		case PathVertex::Hit::Sky: title = "Sky"; break;
		case PathVertex::Hit::Emitter: title = "Emitter: " + entity_name(v.entity); break;
		case PathVertex::Hit::Glass: title = "Glass: " + entity_name(v.entity); break;
		default: title = entity_name(v.entity); break;
		}
		char label[160];
		std::snprintf(label, sizeof(label), "%d  %s", index + 1, title.c_str());
		const bool open = ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth | (index == 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0));
		const bool header_hovered = ImGui::IsItemHovered();
		if (!open) {
			if (header_hovered) m_Hovered = index;
			return;
		}

		const Vector3 added = mul(v.throughput, v.emitted);
		if (ui::begin_properties("##vertex")) {
			if (v.hit != PathVertex::Hit::Sky) {
				ui::property("Surface");
				swatch("##base", v.base_color, 1.0f);
				ImGui::SameLine();
				ImGui::Text("rough %.2f  metal %.2f%s", v.roughness, v.metallic, v.transmission > 0.0f ? "  glass" : "");
				ui::property("Distance", "How far the ray travelled to get here.");
				ImGui::Text("%.3f", v.distance);
			}
			ui::property("Path weight", "What the path carries here: the product of the weights of the bounces before.");
			ImGui::TextUnformatted(rgb(v.throughput).c_str());

			switch (v.hit) {
			case PathVertex::Hit::Sky:
				ui::property("Sky light", "The sky's radiance in the ray's direction.");
				break;
			case PathVertex::Hit::Emitter:
				ui::property("Emitted", v.counted ? "The emitter's radiance, seen directly or in a reflection."
					: "Not counted: the vertex before already took this emitter's light by sampling it.");
				break;
			case PathVertex::Hit::Glass:
				ui::property("Light here", "Glass adds no light of its own: it only passes the path on.");
				break;
			default:
				ui::property("Light here", "Direct light from the lights it sampled, plus the ambient fill.");
				break;
			}
			ImGui::TextUnformatted(v.hit == PathVertex::Hit::Emitter && !v.counted ? "already counted" : rgb(v.emitted).c_str());
			ui::property("Adds to pixel", "Path weight x light here.");
			ImGui::TextUnformatted(rgb(added).c_str());

			// How the path went on, or why it stopped.
			ui::property("Then");
			char then[160] = "";
			switch (v.next) {
			case PathVertex::Next::Diffuse:
				std::snprintf(then, sizeof(then), "diffuse bounce (chance %.0f%%), pdf %.3f", (1.0f - v.p_spec) * 100.0f, v.pdf);
				break;
			case PathVertex::Next::Specular:
				std::snprintf(then, sizeof(then), "specular bounce, GGX (chance %.0f%%), pdf %.3f", v.p_spec * 100.0f, v.pdf);
				break;
			case PathVertex::Next::Mirror: std::snprintf(then, sizeof(then), "mirror reflection (GI off)"); break;
			case PathVertex::Next::Reflect: std::snprintf(then, sizeof(then), "reflection off the glass"); break;
			case PathVertex::Next::Refract: std::snprintf(then, sizeof(then), "refraction into the glass"); break;
			default:
				if (v.hit == PathVertex::Hit::Sky) std::snprintf(then, sizeof(then), "the path left the scene");
				else if (v.hit == PathVertex::Hit::Emitter) std::snprintf(then, sizeof(then), "the path ends on the light");
				else if (v.below_surface) std::snprintf(then, sizeof(then), "the bounce drawn pointed into the surface: end");
				else std::snprintf(then, sizeof(then), "no bounce (GI and reflections off)");
				break;
			}
			ImGui::TextWrapped("%s", then);
			if (v.next != PathVertex::Next::None) {
				ui::property("Bounce weight", "f x cos / pdf: how much of the light found further along this surface passes on.");
				ImGui::TextUnformatted(rgb(v.weight).c_str());
				if (v.roulette_stop) {
					ui::property("Roulette", "Russian roulette: a path that carries little light is stopped at random, "
						"and the survivors are weighted up so the average stays right.");
					ImGui::TextUnformatted("stopped the path here");
				} else if (v.survival < 1.0f) {
					ui::property("Roulette", "Russian roulette: the chance the path survived, and its weight was divided by it.");
					ImGui::Text("survived (chance %.0f%%)", v.survival * 100.0f);
				} else if (last) {
					ui::property("Max Bounces", "The next ray would have gone past Max Bounces (Raytracer Settings).");
					ImGui::TextUnformatted("the path stops here");
				}
			}
			ui::end_properties();
		}

		if (!v.shadows.empty()) {
			ui::dim_text("Lights sampled (shadow rays)");
			if (ui::begin_properties("##lights")) {
				for (size_t k = 0; k < v.shadows.size(); ++k) {
					const ShadowSample& s = v.shadows[k];
					char name[64];
					std::snprintf(name, sizeof(name), "%s %d", light_name(s.light), s.index + 1);
					ui::property(name);
					const float vis = std::max({ s.visibility.x, s.visibility.y, s.visibility.z });
					if (vis <= 0.0f) ImGui::TextColored(ui::col::danger, "blocked");
					else ImGui::Text("%s  +%s", vis < 0.999f ? "through glass" : "reaches it", rgb(s.radiance).c_str());
				}
				ui::end_properties();
			}
		}
		ImGui::TreePop();
		if (header_hovered) m_Hovered = index;
	}

	void PathInspectorPanel::draw_overlay(ImDrawList* dl, ImVec2 origin, ImVec2 size,
		const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform) const {
		if (m_Record.empty() || size.x <= 0.0f || size.y <= 0.0f) return;
		const Projector proj(camera, cam_transform, origin, size);
		const float scale = ui::ui_scale();
		dl->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);

		// The picked pixel.
		const ImVec2 px(origin.x + m_U * size.x, origin.y + m_V * size.y);
		dl->AddRect(ImVec2(px.x - 5.0f * scale, px.y - 5.0f * scale), ImVec2(px.x + 5.0f * scale, px.y + 5.0f * scale),
			IM_COL32(255, 255, 255, 230), 0.0f, 0, 1.5f * scale);

		PathVertex::Next how = PathVertex::Next::None; // how the incoming ray was made
		for (size_t i = 0; i < m_Record.vertices.size(); ++i) {
			const PathVertex& v = m_Record.vertices[i];
			const bool hot = static_cast<int>(i) == m_Hovered;
			const float thick = (hot ? 4.0f : 2.0f) * scale;

			// Shadow rays first, so the path is drawn over them.
			for (const ShadowSample& s : v.shadows) {
				const float len = s.length < 1e30f ? s.length : kOpenRayLength;
				ImVec2 a, b;
				if (proj.segment(s.origin, Vector3Add(s.origin, Vector3Scale(s.direction, len)), a, b))
					dl->AddLine(a, b, shadow_colour(s), (hot ? 2.5f : 1.25f) * scale);
			}

			// The ray that arrived here.
			const Vector3 end = v.hit == PathVertex::Hit::Sky
				? Vector3Add(v.ray_origin, Vector3Scale(v.ray_direction, kOpenRayLength)) : v.position;
			ImVec2 a, b;
			if (proj.segment(v.ray_origin, end, a, b))
				dl->AddLine(a, b, i == 0 ? kCameraRay : ray_colour(how), thick);
			how = v.next;
		}

		// The vertices, numbered.
		for (size_t i = 0; i < m_Record.vertices.size(); ++i) {
			const PathVertex& v = m_Record.vertices[i];
			if (v.hit == PathVertex::Hit::Sky || proj.depth(v.position) < Projector::kNear) continue;
			const ImVec2 p = proj.screen(v.position);
			const bool hot = static_cast<int>(i) == m_Hovered;
			dl->AddCircleFilled(p, (hot ? 6.0f : 4.5f) * scale, IM_COL32(20, 20, 24, 230));
			dl->AddCircle(p, (hot ? 6.0f : 4.5f) * scale, IM_COL32(255, 255, 255, 255), 0, 1.5f * scale);
			char num[16];
			std::snprintf(num, sizeof(num), "%d", static_cast<int>(i) + 1);
			const ImVec2 at(p.x + 7.0f * scale, p.y - 16.0f * scale);
			const ImVec2 ts = ImGui::CalcTextSize(num);
			dl->AddRectFilled(ImVec2(at.x - 2.0f, at.y - 1.0f), ImVec2(at.x + ts.x + 2.0f, at.y + ts.y + 1.0f), IM_COL32(20, 20, 24, 200), 3.0f);
			dl->AddText(at, IM_COL32(255, 255, 255, 255), num);
		}
		dl->PopClipRect();
	}

} // namespace editor
