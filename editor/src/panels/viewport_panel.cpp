#include "editor/panels/viewport_panel.hpp"
#include "editor/panels/path_inspector_panel.hpp"
#include "editor/core/spawn.hpp"
#include "editor/ui/toast.hpp"
#include "editor/ui/ui.hpp"
#include <imgui.h>
#include <rlImGui.h>
#include <ImGuizmo.h>
#include <raymath.h>
#include "editor/core/editor_app.hpp"
#include <mini-engine-raylib/core/events.hpp>
#include <mini-engine-raylib/core/engine.hpp>
#include <mini-engine-raylib/render/bvh.hpp>
#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <filesystem>
#include <utility>
#include <vector>

namespace editor {

	namespace {

		// Writes a gizmo result (an entity's new LOCAL matrix) into its transform,
		// only the parts the tool changes. `follow_pivot` is for the other
		// selected entities, which turn and scale around the active entity's
		// pivot, so rotating or scaling moves them too.
		void apply_gizmo(me::components::TransformComponent& t, const Matrix& local, int gizmo_type, bool follow_pivot) {
			const Vector3 position = { local.m12, local.m13, local.m14 };

			if (gizmo_type == ImGuizmo::TRANSLATE) {
				t.position = position;
			} else if (gizmo_type == ImGuizmo::ROTATE) {
				Vector3 right = { local.m0, local.m4, local.m8 };
				Vector3 up = { local.m1, local.m5, local.m9 };
				Vector3 forward = { local.m2, local.m6, local.m10 };

				float sx = Vector3Length(right);
				float sy = Vector3Length(up);
				float sz = Vector3Length(forward);

				Matrix rotMat = local;
				if (sx > 0) { rotMat.m0 /= sx; rotMat.m4 /= sx; rotMat.m8 /= sx; }
				if (sy > 0) { rotMat.m1 /= sy; rotMat.m5 /= sy; rotMat.m9 /= sy; }
				if (sz > 0) { rotMat.m2 /= sz; rotMat.m6 /= sz; rotMat.m10 /= sz; }

				t.rotation_quat = QuaternionNormalize(QuaternionFromMatrix(rotMat));
				Vector3 euler = QuaternionToEuler(t.rotation_quat);
				t.rotation = { euler.x * RAD2DEG, euler.y * RAD2DEG, euler.z * RAD2DEG };
				if (follow_pivot) t.position = position;
			} else if (gizmo_type == ImGuizmo::SCALE) {
				Vector3 right = { local.m0, local.m4, local.m8 };
				Vector3 up = { local.m1, local.m5, local.m9 };
				Vector3 forward = { local.m2, local.m6, local.m10 };

				float lx = Vector3Length(right);
				float ly = Vector3Length(up);
				float lz = Vector3Length(forward);

				t.scale = {
					lx > 0.0001f ? lx : t.scale.x,
					ly > 0.0001f ? ly : t.scale.y,
					lz > 0.0001f ? lz : t.scale.z
				};
				t.position = position;
			}
		}

	} // namespace

	void ViewportPanel::on_start() {
		m_Texture = LoadRenderTexture((int)m_Bounds.x, (int)m_Bounds.y);
	}

	void ViewportPanel::on_shutdown() const {
		UnloadRenderTexture(m_Texture);
	}

	void ViewportPanel::begin_render() {
		if (m_Texture.texture.width != (int)m_Bounds.x || m_Texture.texture.height != (int)m_Bounds.y) {
			if (m_Bounds.x > 0 && m_Bounds.y > 0) {
				UnloadRenderTexture(m_Texture);
				m_Texture = LoadRenderTexture((int)m_Bounds.x, (int)m_Bounds.y);
			}
		}
		BeginTextureMode(m_Texture);
	}

	void ViewportPanel::end_render() {
		EndTextureMode();
	}

	Ray ViewportPanel::mouse_ray(Vector2 viewport_pos, const me::components::TransformComponent& cam_transform,
		const me::components::CameraComponent& camera) const {
		const ImVec2 mouse_pos = ImGui::GetMousePos();
		const Vector2 rel_mouse = { mouse_pos.x - viewport_pos.x, mouse_pos.y - viewport_pos.y };
		const float nx = (2.0f * rel_mouse.x) / m_Bounds.x - 1.0f;
		const float ny = 1.0f - (2.0f * rel_mouse.y) / m_Bounds.y;

		const Matrix view = MatrixLookAt(cam_transform.position, camera.target, camera.up);
		const Matrix proj = MatrixPerspective(camera.fov * DEG2RAD, m_Bounds.x / m_Bounds.y, 0.01f, 1000.0f);
		const Matrix inv = MatrixInvert(MatrixMultiply(view, proj));

		const float wx = inv.m0 * nx + inv.m4 * ny + inv.m8 + inv.m12;
		const float wy = inv.m1 * nx + inv.m5 * ny + inv.m9 + inv.m13;
		const float wz = inv.m2 * nx + inv.m6 * ny + inv.m10 + inv.m14;
		const float ww = inv.m3 * nx + inv.m7 * ny + inv.m11 + inv.m15;

		Ray ray;
		ray.position = cam_transform.position;
		ray.direction = Vector3Normalize(Vector3Subtract({ wx / ww, wy / ww, wz / ww }, ray.position));
		return ray;
	}

	void ViewportPanel::handle_asset_drop(const std::string& vfs_path, const Ray& ray, editor::CommandHistory& command_history) {
		std::string ext = std::filesystem::path(vfs_path).extension().string();
		std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		const std::string file = std::filesystem::path(vfs_path).filename().string();
		auto& reg = me::get_registry();

		// The exact surface under the mouse: the path tracer's CPU BVH, built for
		// this one drop (model BVHs are cached, so it's only the top level).
		me::raytracing::BVH bvh;
		bvh.build(reg);
		const Vector3 d = ray.direction;
		const Vector3 inv_dir = {
			1.0f / (std::abs(d.x) > 1e-8f ? d.x : 1e-8f),
			1.0f / (std::abs(d.y) > 1e-8f ? d.y : 1e-8f),
			1.0f / (std::abs(d.z) > 1e-8f ? d.z : 1e-8f) };
		const auto hit = bvh.traverse(ray.position, d, inv_dir, FLT_MAX);

		if (ext == ".glb" || ext == ".obj") {
			// On the surface under the mouse; over empty space, on the ground plane
			// (or a few units ahead when the mouse points above the horizon).
			Vector3 at;
			if (hit) at = hit->hit_point;
			else if (d.y < -1e-4f) at = Vector3Add(ray.position, Vector3Scale(d, -ray.position.y / d.y));
			else at = Vector3Add(ray.position, Vector3Scale(d, 8.0f));
			const auto id = spawn_model(reg, command_history, vfs_path, at);
			me::get_event_bus().publish<me::events::EntitySelectedEvent>(id);
		} else if (ext == ".lua") {
			if (!hit || hit->entity == me::entity::null) {
				ui::toast(ui::ToastKind::Warning, "Drop " + file + " onto an object to attach it.");
				return;
			}
			std::string name = "the object";
			if (auto* tag = reg.try_get_component<me::components::TagComponent>(hit->entity))
				if (!tag->name.empty()) name = tag->name;
			if (attach_script(reg, command_history, hit->entity, vfs_path))
				ui::toast(ui::ToastKind::Success, "Attached " + file + " to " + name + ".");
			else
				ui::toast(ui::ToastKind::Info, name + " already runs " + file + ".");
			me::get_event_bus().publish<me::events::EntitySelectedEvent>(hit->entity);
		} else {
			ui::toast(ui::ToastKind::Info, "Drop models (.glb, .obj) here to place them, or .lua scripts onto an object.");
		}
	}

	void ViewportPanel::on_imgui_render(me::components::TransformComponent& cam_transform, me::components::CameraComponent& camera, me::Entity selected_entity, const std::vector<me::entity::entity_id>& selection_roots, int gizmo_type, editor::CommandHistory& command_history, Texture2D* raytraced_texture, bool is_render_mode, bool is_play_mode, me::systems::RaytracerSystem* raytracer, PathInspectorPanel* path_inspector) {
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{ 0, 0 });
		ImGui::Begin("Scene View");

		m_IsFocused = ImGui::IsWindowFocused();
		m_IsHovered = ImGui::IsWindowHovered();

		ImVec2 viewportPanelSize = ImGui::GetContentRegionAvail();
		m_Bounds = { viewportPanelSize.x, viewportPanelSize.y };
		ImVec2 viewportPos = ImGui::GetCursorScreenPos();

		// ==========================================
		// RENDER OUTPUT TOGGLE
		// ==========================================
		// The caller passes the raytraced texture only when it should replace the raster view (Render mode, or Play mode with the RT toggle on).
		if (raytraced_texture && raytraced_texture->id != 0) {
			// Draw the Raytracer texture, stretched to perfectly fit the viewport bounds
			rlImGuiImageSize(raytraced_texture, (int)m_Bounds.x, (int)m_Bounds.y);
		} else {
			// Standard OpenGL Real-Time Viewport
			rlImGuiImageRenderTexture(&m_Texture);
		}

		// Content Browser drops (Edit mode): models land where the mouse points,
		// scripts attach to the object under it.
		if (!is_render_mode && !is_play_mode && ImGui::BeginDragDropTarget()) {
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CONTENT_BROWSER_ITEM")) {
				handle_asset_drop((const char*)payload->Data,
					mouse_ray({ viewportPos.x, viewportPos.y }, cam_transform, camera), command_history);
			}
			ImGui::EndDragDropTarget();
		}

		// The path inspector's path, over the path-traced image.
		if (is_render_mode && path_inspector)
			path_inspector->draw_overlay(ImGui::GetWindowDrawList(), viewportPos, ImVec2(m_Bounds.x, m_Bounds.y), camera, cam_transform);

		// Mode identity: frame the viewport in the mode's color so the editor state reads at a glance (green = playing, purple = rendering).
		if (is_render_mode || is_play_mode) {
			ImU32 frame_col = ImGui::GetColorU32(is_render_mode ? ui::col::accent : ui::col::success);
			ImGui::GetWindowDrawList()->AddRect(
				ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), frame_col, 0.0f, 0, 3.0f);
		}

		// ==========================================
		// EDITOR TOOLS (gizmos + click-picking) — Edit mode only.
		// Disabled in Render (the path tracer owns the view) and in Play (the
		// mouse belongs to the game, so a click shouldn't select or drag entities).
		// ==========================================
		if (!is_render_mode && !is_play_mode) {

			// ==========================================
			// IMGUIZMO INTEGRATION
			// ==========================================
			if (selected_entity.is_valid() && gizmo_type != -1) {
				if (auto* t = selected_entity.try_get_component<me::components::TransformComponent>()) {
					ImGuizmo::SetOrthographic(false);
					ImGuizmo::SetDrawlist();
					ImGuizmo::SetRect(viewportPos.x, viewportPos.y, m_Bounds.x, m_Bounds.y);

					Matrix view = MatrixLookAt(
						{ cam_transform.position.x, cam_transform.position.y, cam_transform.position.z },
						{ camera.target.x, camera.target.y, camera.target.z },
						{ camera.up.x, camera.up.y, camera.up.z }
					);
					Matrix proj = MatrixPerspective(camera.fov * DEG2RAD, m_Bounds.x / m_Bounds.y, 0.01f, 1000.0f);

					Matrix viewGL = MatrixTranspose(view);
					Matrix projGL = MatrixTranspose(proj);

					Matrix worldGL = MatrixTranspose(t->model_matrix);
					float transform_matrix[16];
					for (int i = 0; i < 16; i++) transform_matrix[i] = ((float*)&worldGL)[i];

					bool snap_active = ImGui::GetIO().KeyCtrl;
					float snap_value = (gizmo_type == ImGuizmo::ROTATE) ? 45.0f : 0.5f;
					float snap[3] = { snap_value, snap_value, snap_value };

					// --- UNDO / REDO TRACKING ---
					// The gizmo sits on the active entity; the rest of the selection
					// (`selection_roots`: no selected ancestor, since descendants
					// follow their parents) takes the same world-space change. The
					// whole drag is one undo step.
					static bool was_using_gizmo = false;
					static std::vector<std::pair<me::Entity, me::components::TransformComponent>> start_states;

					ImGuizmo::Manipulate((float*)&viewGL, (float*)&projGL, (ImGuizmo::OPERATION)gizmo_type, ImGuizmo::LOCAL, transform_matrix, nullptr, snap_active ? snap : nullptr);

					auto& reg = me::get_registry();
					if (ImGuizmo::IsUsing()) {
						if (!was_using_gizmo) {
							// User JUST clicked the gizmo: record where everything starts.
							start_states.clear();
							for (auto e : selection_roots)
								if (auto* mt = reg.try_get_component<me::components::TransformComponent>(e))
									start_states.push_back({ reg.get_entity(e), *mt });
							was_using_gizmo = true;
						}

						Matrix modifiedWorldGL;
						for (int i = 0; i < 16; i++) ((float*)&modifiedWorldGL)[i] = transform_matrix[i];
						const Matrix modifiedWorld = MatrixTranspose(modifiedWorldGL);

						// This frame's change, applied after an entity's world matrix:
						// into the active entity's old frame, out through its new one.
						const Matrix delta = MatrixMultiply(MatrixInvert(t->model_matrix), modifiedWorld);

						for (auto e : selection_roots) {
							auto* mt = reg.try_get_component<me::components::TransformComponent>(e);
							if (!mt) continue;
							const bool is_active = (e == selected_entity.get_id());
							const Matrix world = is_active ? modifiedWorld : MatrixMultiply(mt->model_matrix, delta);

							Matrix local = world;
							if (mt->parent != me::entity::null)
								if (auto* parent_t = reg.try_get_component<me::components::TransformComponent>(mt->parent))
									local = MatrixMultiply(world, MatrixInvert(parent_t->model_matrix));
							apply_gizmo(*mt, local, gizmo_type, /*follow_pivot*/ !is_active);
						}
					} else if (was_using_gizmo) {
						// User JUST released the mouse: push what moved.
						was_using_gizmo = false;
						auto batch = std::make_unique<editor::BatchCommand>();
						for (auto& [entity, start] : start_states) {
							if (!entity.is_valid() || !entity.has_component<me::components::TransformComponent>()) continue;
							batch->add(std::make_unique<editor::ModifyComponentCommand<me::components::TransformComponent>>(
								entity, start, entity.get_component<me::components::TransformComponent>()));
						}
						if (!batch->empty()) command_history.AddCommand(std::move(batch));
						start_states.clear();
					}
				}
			}

			// ==========================================
			// 3D MOUSE PICKING (RAYCAST)
			// ==========================================
			if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsWindowHovered() && !ImGuizmo::IsOver()) {
				ImVec2 mouse_pos = ImGui::GetMousePos();
				Vector2 rel_mouse = { mouse_pos.x - viewportPos.x, mouse_pos.y - viewportPos.y };

				if (rel_mouse.x >= 0 && rel_mouse.x <= m_Bounds.x && rel_mouse.y >= 0 && rel_mouse.y <= m_Bounds.y) {
					const Ray ray = mouse_ray({ viewportPos.x, viewportPos.y }, cam_transform, camera);

					float closest_dist = FLT_MAX;
					me::entity::entity_id hit_entity = me::entity::null;
					auto& reg = me::get_registry();

					for (auto [e, t] : reg.view<me::components::TransformComponent>()) {
						bool is_clickable = reg.try_get_component<me::components::Shape3DComponent>(e) ||
							reg.try_get_component<me::components::Model3DComponent>(e) ||
							reg.try_get_component<me::components::LightComponent>(e) ||
							reg.try_get_component<me::components::DirectionalLightComponent>(e) ||
							reg.try_get_component<me::components::CameraComponent>(e);

						if (is_clickable) {
							Vector3 world_pos = { t.model_matrix.m12, t.model_matrix.m13, t.model_matrix.m14 };

							float world_scale_x = Vector3Length({ t.model_matrix.m0, t.model_matrix.m4, t.model_matrix.m8 });
							float world_scale_y = Vector3Length({ t.model_matrix.m1, t.model_matrix.m5, t.model_matrix.m9 });
							float world_scale_z = Vector3Length({ t.model_matrix.m2, t.model_matrix.m6, t.model_matrix.m10 });

							BoundingBox box = {
								{ world_pos.x - (world_scale_x * 0.75f), world_pos.y - (world_scale_y * 0.75f), world_pos.z - (world_scale_z * 0.75f) },
								{ world_pos.x + (world_scale_x * 0.75f), world_pos.y + (world_scale_y * 0.75f), world_pos.z + (world_scale_z * 0.75f) }
							};

							RayCollision col = GetRayCollisionBox(ray, box);
							if (col.hit && col.distance < closest_dist) {
								closest_dist = col.distance;
								hit_entity = e;
							}
						}
					}
					// Ctrl or Shift+click adds the object to the selection or
					// removes it (clicking empty space then keeps the selection).
					const ImGuiIO& io = ImGui::GetIO();
					if (io.KeyCtrl || io.KeyShift) {
						if (hit_entity != me::entity::null)
							me::get_event_bus().publish<me::events::EntitySelectedEvent>(hit_entity, true);
					} else {
						me::get_event_bus().publish<me::events::EntitySelectedEvent>(hit_entity);
					}
				}
			}

		} // <-- End of !is_render_mode block

		// ==========================================
		// CLICK-TO-FOCUS (Render mode → set the DoF focal plane from the clicked point)
		// ==========================================
		if (is_render_mode && raytracer && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsWindowHovered()) {
			ImVec2 mouse_pos = ImGui::GetMousePos();
			Vector2 rel_mouse = { mouse_pos.x - viewportPos.x, mouse_pos.y - viewportPos.y };

			if (rel_mouse.x >= 0 && rel_mouse.x <= m_Bounds.x && rel_mouse.y >= 0 && rel_mouse.y <= m_Bounds.y) {
				if (path_inspector && path_inspector->picking()) {
					// The path inspector is picking: this pixel's path, not the focus.
					path_inspector->pick(rel_mouse.x / m_Bounds.x, rel_mouse.y / m_Bounds.y);
				} else {
					const Ray ray = mouse_ray({ viewportPos.x, viewportPos.y }, cam_transform, camera);
					raytracer->focus_on_ray(me::get_registry(), ray.position, ray.direction);
				}
			}
		}

		ImGui::End();
		ImGui::PopStyleVar();
	}
}