#include "editor/panels/inspector_panel.hpp"
#include "editor/core/entity_commands.hpp"
#include "editor/ui/entity_icon.hpp"
#include "editor/ui/toast.hpp"
#include "editor/ui/ui.hpp"

#include <mini-engine-raylib/core/engine.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/ecs/physics_components.hpp>
#include <mini-engine-raylib/ecs/audio_components.hpp>
#include <mini-engine-raylib/ecs/script_component.hpp>
#include <mini-engine-raylib/assets/assets.hpp>
#include <mini-engine-raylib/audio/audio.hpp>
#include <mini-engine-raylib/core/logger.hpp>
#include <mini-engine-raylib/render/color.hpp>
#include <imgui.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <filesystem>

namespace editor {

	namespace {

		// --- Color conversion between me::Color (0-255) and ImGui's float[4] (0-1) ---
		inline void color_to_floats(const me::Color& c, float out[4]) {
			out[0] = c.r / 255.0f;
			out[1] = c.g / 255.0f;
			out[2] = c.b / 255.0f;
			out[3] = c.a / 255.0f;
		}

		inline me::Color color_from_floats(const float in[4]) {
			return me::Color{
				static_cast<std::uint8_t>(in[0] * 255.0f),
				static_cast<std::uint8_t>(in[1] * 255.0f),
				static_cast<std::uint8_t>(in[2] * 255.0f),
				static_cast<std::uint8_t>(in[3] * 255.0f)
			};
		}

		std::string file_name(const std::string& path) {
			return std::filesystem::path(path).filename().string();
		}

		// =================================================================
		// COMPONENT CLIPBOARD — Copy / Paste Values in a component's menu
		// =================================================================

		struct ComponentClipboard {
			std::string meta;    // registry name ("" = empty)
			std::string label;   // for menus and notices
			me::ecs::json data;  // the component, as the registry saves it
			// Transform pastes position, rotation and scale only: replacing the
			// whole component would drop its hierarchy links.
			me::components::TransformComponent transform;
		};
		ComponentClipboard s_Clipboard;

		// The selection while the Inspector draws: paste targets.
		const std::vector<me::entity::entity_id>* s_Selection = nullptr;

		// A paste a menu asked for, run once the panel has drawn: replacing a
		// component mid-draw would move the storage the widgets below still
		// point into.
		struct PendingPaste {
			std::vector<me::entity::entity_id> targets;
			bool only_missing = false; // add where absent, leave the rest
		};
		std::optional<PendingPaste> s_PendingPaste;

		// Every selected entity when `entity` is part of a multi-selection,
		// otherwise just `entity`.
		std::vector<me::entity::entity_id> paste_targets(me::Entity entity) {
			auto& reg = me::get_registry();
			const auto id = entity.get_id();
			if (s_Selection && s_Selection->size() > 1 &&
				std::find(s_Selection->begin(), s_Selection->end(), id) != s_Selection->end()) {
				std::vector<me::entity::entity_id> targets;
				for (auto e : *s_Selection)
					if (reg.is_alive(e)) targets.push_back(e);
				return targets;
			}
			return { id };
		}

		void copy_component(me::Entity entity, const char* meta_name, const char* label) {
			auto& reg = me::get_registry();
			const auto* meta = me::ecs::find(meta_name);
			if (!meta || !meta->has(reg, entity.get_id())) return;
			s_Clipboard.meta = meta_name;
			s_Clipboard.label = label;
			s_Clipboard.data = meta->save(reg, entity.get_id());
			if (auto* t = entity.try_get_component<me::components::TransformComponent>()) s_Clipboard.transform = *t;
			ui::toast(ui::ToastKind::Info, std::string("Copied ") + label);
		}

		// One undo step for all targets: added where missing, replaced where
		// present (unless `only_missing`).
		void run_pending_paste(editor::CommandHistory& history) {
			if (!s_PendingPaste) return;
			const PendingPaste request = std::move(*s_PendingPaste);
			s_PendingPaste.reset();

			auto& reg = me::get_registry();
			const auto* meta = me::ecs::find(s_Clipboard.meta);
			if (!meta) return;

			auto batch = std::make_unique<editor::BatchCommand>();
			for (auto id : request.targets) {
				if (!reg.is_alive(id)) continue;
				if (request.only_missing && meta->has(reg, id)) continue;
				if (s_Clipboard.meta == "Transform") {
					auto* t = reg.try_get_component<me::components::TransformComponent>(id);
					if (!t) continue;
					me::components::TransformComponent after = *t;
					after.position = s_Clipboard.transform.position;
					after.rotation = s_Clipboard.transform.rotation;
					after.rotation_quat = s_Clipboard.transform.rotation_quat;
					after.scale = s_Clipboard.transform.scale;
					batch->add(std::make_unique<editor::ModifyComponentCommand<me::components::TransformComponent>>(
						reg.get_entity(id), *t, after));
				} else {
					batch->add(std::make_unique<editor::ReplaceComponentCommand>(reg, id, s_Clipboard.meta, s_Clipboard.data));
				}
			}
			if (batch->empty()) return;
			const size_t n = batch->size();
			history.AddCommand(std::move(batch));
			ui::toast(ui::ToastKind::Success, n == 1 ? "Pasted " + s_Clipboard.label
				: "Pasted " + s_Clipboard.label + " to " + std::to_string(n) + " entities");
		}

		// RAII collapsible component section: a neutral header with an icon, a
		// trash button and a menu (the "..." button or a right-click: Copy,
		// Paste Values, Remove). The destructor always balances the ID stack,
		// so removing a component mid-draw can't leave it unbalanced.
		class ComponentSection {
		public:
			// `meta` is the component's registry name (copy, paste, ImGui id).
			ComponentSection(me::Entity entity, const char* meta, const char* icon, const char* label, bool removable = true) {
				ImGui::PushID(meta);
				m_Opened = ui::section_header("##Header", icon, label);
				const ImVec2 hmin = ImGui::GetItemRectMin();
				const ImVec2 hmax = ImGui::GetItemRectMax();
				const bool right_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);

				int slot = 0;
				if (removable) m_Remove = ui::header_button(ICON_FA_TRASH_CAN, "Remove component", true, hmin, hmax, slot++);
				if (ui::header_button(ICON_FA_ELLIPSIS_VERTICAL, "Copy, paste", false, hmin, hmax, slot) || right_clicked)
					ImGui::OpenPopup("##ComponentMenu");

				if (ImGui::BeginPopup("##ComponentMenu")) {
					if (ImGui::MenuItem((std::string(ICON_FA_COPY "  Copy ") + label).c_str()))
						copy_component(entity, meta, label);

					const auto targets = paste_targets(entity);
					std::string paste = ICON_FA_PASTE "  Paste Values";
					if (targets.size() > 1) paste += " to " + std::to_string(targets.size()) + " Entities";
					if (ImGui::MenuItem(paste.c_str(), nullptr, false, s_Clipboard.meta == meta))
						s_PendingPaste = PendingPaste{ targets, false };

					if (removable) {
						ImGui::Separator();
						ImGui::PushStyleColor(ImGuiCol_Text, ui::col::danger);
						if (ImGui::MenuItem(ICON_FA_TRASH_CAN "  Remove Component")) m_Remove = true;
						ImGui::PopStyleColor();
					}
					ImGui::EndPopup();
				}
			}

			~ComponentSection() {
				if (body_visible()) ImGui::Dummy(ImVec2(0.0f, 2.0f));
				ImGui::PopID();
			}

			ComponentSection(const ComponentSection&) = delete;
			ComponentSection& operator=(const ComponentSection&) = delete;

			bool remove_clicked() const { return m_Remove; }
			// True when the section's body should be drawn (open and not being removed).
			bool body_visible() const { return m_Opened && !m_Remove; }

		private:
			bool m_Opened = false;
			bool m_Remove = false;
		};

		// Drag-widget speed: hold Alt for 10x finer control. (ImGui also supports
		// Ctrl+Click on any drag/slider to type an exact value.)
		inline float fine(float v_speed) {
			return ImGui::GetIO().KeyAlt ? v_speed * 0.1f : v_speed;
		}

		// Removes a component through the undo history. The command snapshots the
		// component (asset paths included), so Ctrl+Z restores it intact, and the
		// registry releases any native handle the component owns.
		void remove_via_history(me::Entity entity, const char* meta_name, editor::CommandHistory& history) {
			history.AddCommand(std::make_unique<editor::RemoveComponentCommand>(
				me::get_registry(), entity.get_id(), meta_name));
		}

		// Records an Undo command when an edit on the preceding widget completes.
		// Call immediately after the widget. One shared snapshot per component type
		// is sufficient: only a single widget can be active at any moment.
		template <typename T>
		void track_edit(me::Entity entity, T* comp, editor::CommandHistory& history) {
			static T s_start{};
			if (ImGui::IsItemActivated()) s_start = *comp;
			if (ImGui::IsItemDeactivatedAfterEdit()) {
				history.AddCommand(std::make_unique<editor::ModifyComponentCommand<T>>(entity, s_start, *comp));
			}
		}

		// Same, for a widget made of several items (vector fields, checkbox rows).
		template <typename T>
		void track_edit(me::Entity entity, T* comp, editor::CommandHistory& history, const ui::EditResult& edit) {
			static T s_start{};
			if (edit.activated) s_start = *comp;
			if (edit.deactivated_after_edit) {
				history.AddCommand(std::make_unique<editor::ModifyComponentCommand<T>>(entity, s_start, *comp));
			}
		}

		// Checkbox that reports its activation/edit into `edit` (for rows of them).
		bool tracked_checkbox(const char* label, bool* v, ui::EditResult& edit) {
			bool changed = ImGui::Checkbox(label, v);
			edit.changed |= changed;
			edit.activated |= ImGui::IsItemActivated();
			edit.deactivated_after_edit |= ImGui::IsItemDeactivatedAfterEdit();
			return changed;
		}

		// =================================================================
		// HEADER: entity icon + name
		// =================================================================

		void draw_header(me::Entity entity, editor::CommandHistory& command_history) {
			const ui::EntityIcon icon = ui::entity_icon(me::get_registry(), entity.get_id());
			const float h = ImGui::GetFrameHeight();

			// Icon tile.
			const ImVec2 p = ImGui::GetCursorScreenPos();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(p, ImVec2(p.x + h, p.y + h), ImGui::GetColorU32(ui::col::raised), ImGui::GetStyle().FrameRounding);
			const ImVec2 ts = ImGui::CalcTextSize(icon.glyph);
			dl->AddText(ImVec2(p.x + (h - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f), ImGui::GetColorU32(icon.color), icon.glyph);
			ImGui::Dummy(ImVec2(h, h));
			ImGui::SameLine();

			auto* tag = entity.try_get_component<me::components::TagComponent>();
			if (tag) {
				char buffer[256];
				snprintf(buffer, sizeof(buffer), "%s", tag->name.c_str());
				ImGui::SetNextItemWidth(-FLT_MIN);
				if (ImGui::InputTextWithHint("##Tag", "Name", buffer, sizeof(buffer))) {
					tag->name = std::string(buffer);
				}
				track_edit(entity, tag, command_history);
			} else {
				ImGui::AlignTextToFramePadding();
				ImGui::TextColored(ui::col::text_dim, "Entity %u", (unsigned)entity.get_id());
			}
			ImGui::Spacing();
		}

		// =================================================================
		// PER-COMPONENT PANELS
		// =================================================================

		void draw_transform(me::Entity entity, editor::CommandHistory& command_history) {
			auto* transform = entity.try_get_component<me::components::TransformComponent>();
			if (!transform) return;

			// Every entity has a transform, so it has no remove button.
			ComponentSection section(entity, "Transform", ICON_FA_ARROWS_UP_DOWN_LEFT_RIGHT, "Transform", /*removable*/ false);
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Position");
				track_edit(entity, transform, command_history, ui::drag_float3("##Position", &transform->position.x, fine(0.1f)));
				ui::property("Rotation", "Degrees around X, Y and Z.");
				track_edit(entity, transform, command_history, ui::drag_float3("##Rotation", &transform->rotation.x, fine(1.0f), 0.0f, 0.0f, "%.1f"));
				ui::property("Scale");
				track_edit(entity, transform, command_history, ui::drag_float3("##Scale", &transform->scale.x, fine(0.1f)));
				ui::end_properties();
			}
		}

		void draw_shape3d(me::Entity entity, editor::CommandHistory& command_history) {
			auto* shape = entity.try_get_component<me::components::Shape3DComponent>();
			if (!shape) return;

			ComponentSection section(entity, "MeshRenderer", ICON_FA_SHAPES, "Shape 3D");
			if (section.remove_clicked()) { remove_via_history(entity, "MeshRenderer", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Primitive");
				const char* types[] = { "Cube", "Sphere", "Plane" };
				int current_type = static_cast<int>(shape->type);
				if (ImGui::Combo("##Primitive", &current_type, types, 3)) {
					shape->type = static_cast<me::components::Shape3DComponent::Type>(current_type);
				}
				track_edit(entity, shape, command_history);

				ui::property("Color");
				float color[4];
				color_to_floats(shape->color, color);
				if (ImGui::ColorEdit4("##Color", color)) shape->color = color_from_floats(color);
				track_edit(entity, shape, command_history);

				ui::property("Wireframe");
				ImGui::Checkbox("##Wireframe", &shape->wireframe);
				track_edit(entity, shape, command_history);
				ui::end_properties();
			}
		}

		void draw_material(me::Entity entity, editor::CommandHistory& command_history) {
			auto* mat = entity.try_get_component<me::components::MaterialComponent>();
			if (!mat) return;

			ComponentSection section(entity, "Material", ICON_FA_PALETTE, "Material");
			if (section.remove_clicked()) { remove_via_history(entity, "Material", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Albedo", "Base color (and the tint of glass).");
				float color[4];
				color_to_floats(mat->albedo, color);
				if (ImGui::ColorEdit4("##Albedo", color)) mat->albedo = color_from_floats(color);
				track_edit(entity, mat, command_history);

				ui::property("Roughness", "0 = perfect mirror, 1 = matte.");
				ImGui::SliderFloat("##Roughness", &mat->roughness, 0.0f, 1.0f);
				track_edit(entity, mat, command_history);

				ui::property("Metallic", "0 = plastic, wood, stone; 1 = metal.");
				ImGui::SliderFloat("##Metallic", &mat->metallic, 0.0f, 1.0f);
				track_edit(entity, mat, command_history);

				ui::property("Emission", "Makes the surface glow and light the scene (path tracer).");
				ImGui::DragFloat("##Emission", &mat->emission_power, fine(0.1f), 0.0f, 100.0f);
				track_edit(entity, mat, command_history);

				ui::property("Transmission", "0 = opaque, 1 = fully transparent glass.");
				ImGui::SliderFloat("##Transmission", &mat->transmission, 0.0f, 1.0f);
				track_edit(entity, mat, command_history);

				ui::property("IOR", "Index of refraction: 1.0 air, 1.33 water, 1.5 glass, 2.4 diamond.");
				ImGui::DragFloat("##IOR", &mat->ior, fine(0.01f), 1.0f, 3.0f, "%.2f");
				track_edit(entity, mat, command_history);

				// How strongly the glass interior absorbs toward the albedo:
				// 0 = always clear, 1 = physical Beer–Lambert, higher = denser tint.
				ui::property("Tint Strength", "How strongly glass absorbs toward its albedo:\n0 = always clear, 1 = physical, higher = denser tint.");
				ImGui::SliderFloat("##TintStrength", &mat->tint_strength, 0.0f, 10.0f, "%.2f");
				track_edit(entity, mat, command_history);
				ui::end_properties();
			}
		}

		void draw_model3d(me::Entity entity, editor::CommandHistory& command_history) {
			auto* modelComp = entity.try_get_component<me::components::Model3DComponent>();
			if (!modelComp) return;

			ComponentSection section(entity, "Model", ICON_FA_CUBES, "3D Model");
			if (section.remove_clicked()) { remove_via_history(entity, "Model", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Model", "Drop a .obj or .glb from the Content Browser to swap it.");
				const std::string uri = me::assets::model_uri(modelComp->model);
				const bool empty = uri.empty();
				ui::asset_slot("##Model", ICON_FA_CUBES, empty ? "None (drop a .obj / .glb)" : file_name(uri).c_str(), empty);
				if (!empty) ui::tooltip(uri.c_str());

				if (ImGui::BeginDragDropTarget()) {
					if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CONTENT_BROWSER_ITEM")) {
						const char* dropped_path = (const char*)payload->Data;
						std::filesystem::path fp = dropped_path;
						if (fp.extension() == ".glb" || fp.extension() == ".obj") {
							if (modelComp->model.handle != 0) me::assets::release(modelComp->model);
							modelComp->model = me::assets::load_model(dropped_path);
							me::logger::info(std::string("Successfully swapped model to: ") + dropped_path);
						} else {
							me::logger::warn("You can only drop .obj or .glb files onto a Model3DComponent.");
						}
					}
					ImGui::EndDragDropTarget();
				}
				ui::end_properties();
			}
		}

		void draw_light(me::Entity entity, editor::CommandHistory& command_history) {
			auto* light = entity.try_get_component<me::components::LightComponent>();
			if (!light) return;

			ComponentSection section(entity, "Light", ICON_FA_LIGHTBULB, "Light");
			if (section.remove_clicked()) { remove_via_history(entity, "Light", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Color");
				float color[4];
				color_to_floats(light->color, color);
				if (ImGui::ColorEdit3("##Color", color)) light->color = color_from_floats(color);
				track_edit(entity, light, command_history);

				ui::property("Intensity");
				ImGui::DragFloat("##Intensity", &light->intensity, fine(0.1f), 0.0f, 100.0f);
				track_edit(entity, light, command_history);

				ui::property("Radius", "Size of the light: larger = softer shadows.");
				ImGui::DragFloat("##Radius", &light->radius, fine(0.01f), 0.0f, 20.0f);
				track_edit(entity, light, command_history);
				ui::end_properties();
			}
		}

		void draw_directional_light(me::Entity entity, editor::CommandHistory& command_history) {
			auto* light = entity.try_get_component<me::components::DirectionalLightComponent>();
			if (!light) return;

			ComponentSection section(entity, "DirectionalLight", ICON_FA_SUN, "Directional Light");
			if (section.remove_clicked()) { remove_via_history(entity, "DirectionalLight", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Color");
				float color[4];
				color_to_floats(light->color, color);
				if (ImGui::ColorEdit3("##Color", color)) light->color = color_from_floats(color);
				track_edit(entity, light, command_history);

				ui::property("Intensity");
				ImGui::DragFloat("##Intensity", &light->intensity, fine(0.1f), 0.0f, 100.0f);
				track_edit(entity, light, command_history);

				ui::property("Angular Radius", "Apparent size of the light in degrees: larger = softer shadows.");
				ImGui::DragFloat("##AngularRadius", &light->angular_radius, fine(0.05f), 0.0f, 30.0f, "%.2f deg");
				track_edit(entity, light, command_history);

				ui::property("Cast Shadows", "Real-time shadow map in the viewport and exported games.\nThe path tracer computes its own shadows regardless.");
				ImGui::Checkbox("##CastShadows", &light->cast_shadows);
				track_edit(entity, light, command_history);

				if (light->cast_shadows) {
					ui::property("Shadow Extent", "World-unit width of the shadowed area around the camera.\nSmaller = sharper shadows that end closer; larger = softer but reach further.");
					ImGui::DragFloat("##ShadowExtent", &light->shadow_extent, fine(1.0f), 5.0f, 500.0f);
					track_edit(entity, light, command_history);

					ui::property("Shadow Resolution");
					const char* resolutions[] = { "512", "1024", "2048", "4096" };
					const int res_values[] = { 512, 1024, 2048, 4096 };
					int res_index = 2; // default 2048
					for (int i = 0; i < 4; i++)
						if (light->shadow_resolution == res_values[i]) { res_index = i; break; }
					if (ImGui::Combo("##ShadowResolution", &res_index, resolutions, 4))
						light->shadow_resolution = res_values[res_index];
					track_edit(entity, light, command_history);
				}
				ui::end_properties();
			}
		}

		void draw_camera(me::Entity entity, editor::CommandHistory& command_history) {
			auto* cam = entity.try_get_component<me::components::CameraComponent>();
			if (!cam) return;

			ComponentSection section(entity, "Camera", ICON_FA_VIDEO, "Camera");
			if (section.remove_clicked()) { remove_via_history(entity, "Camera", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Active", "The primary camera: Play views the scene through it.");
				ImGui::Checkbox("##Active", &cam->active);
				track_edit(entity, cam, command_history);

				ui::property("Projection");
				const char* projections[] = { "Perspective", "Orthographic" };
				int proj = cam->projection;
				if (ImGui::Combo("##Projection", &proj, projections, 2)) cam->projection = proj;
				track_edit(entity, cam, command_history);

				ui::property("Field of View");
				ImGui::DragFloat("##FieldOfView", &cam->fov, fine(0.5f), 1.0f, 179.0f, "%.1f deg");
				track_edit(entity, cam, command_history);

				ui::property("Look-at Target");
				track_edit(entity, cam, command_history, ui::drag_float3("##Target", &cam->target.x, fine(0.1f)));

				ui::property("Up");
				track_edit(entity, cam, command_history, ui::drag_float3("##Up", &cam->up.x, fine(0.05f)));
				ui::end_properties();
			}
		}

		void draw_rigidbody(me::Entity entity, editor::CommandHistory& command_history) {
			auto* rb = entity.try_get_component<me::components::RigidBodyComponent>();
			if (!rb) return;

			ComponentSection section(entity, "RigidBody", ICON_FA_WEIGHT_HANGING, "Rigid Body");
			if (section.remove_clicked()) { remove_via_history(entity, "RigidBody", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Body Type", "Static: never moves. Dynamic: simulated.\nKinematic: moved by scripts, pushes dynamic bodies.");
				const char* body_types[] = { "Static", "Dynamic", "Kinematic" };
				int current_type = static_cast<int>(rb->type);
				if (ImGui::Combo("##BodyType", &current_type, body_types, 3)) {
					rb->type = static_cast<me::components::RigidBodyType>(current_type);
				}
				track_edit(entity, rb, command_history);

				if (rb->type == me::components::RigidBodyType::Dynamic) {
					ui::property("Mass");
					ImGui::DragFloat("##Mass", &rb->mass, fine(0.1f), 0.001f, 1000.0f);
					track_edit(entity, rb, command_history);
				}

				ui::property("Bounciness");
				ImGui::DragFloat("##Bounciness", &rb->bounciness, fine(0.05f), 0.0f, 1.0f);
				track_edit(entity, rb, command_history);

				ui::property("Friction");
				ImGui::DragFloat("##Friction", &rb->friction, fine(0.05f), 0.0f, 10.0f);
				track_edit(entity, rb, command_history);

				ui::property("Is Trigger", "Overlaps fire script collision callbacks but don't physically collide\n(pickups, damage zones, level exits).");
				ImGui::Checkbox("##IsTrigger", &rb->is_trigger);
				track_edit(entity, rb, command_history);

				// Per-axis rotation lock. For an upright character, freeze X and Z
				// so it can't tip over while walking.
				ui::property("Freeze Rotation", "Locks rotation about each world axis (Dynamic bodies).\nFreeze X and Z to keep a character upright while it walks.");
				ui::EditResult freeze;
				tracked_checkbox("X##FreezeX", &rb->freeze_rot_x, freeze);
				ImGui::SameLine();
				tracked_checkbox("Y##FreezeY", &rb->freeze_rot_y, freeze);
				ImGui::SameLine();
				tracked_checkbox("Z##FreezeZ", &rb->freeze_rot_z, freeze);
				track_edit(entity, rb, command_history, freeze);
				ui::end_properties();
			}
		}

		void draw_box_collider(me::Entity entity, editor::CommandHistory& command_history) {
			auto* col = entity.try_get_component<me::components::BoxColliderComponent>();
			if (!col) return;

			ComponentSection section(entity, "BoxCollider", ICON_FA_BOX, "Box Collider");
			if (section.remove_clicked()) { remove_via_history(entity, "BoxCollider", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Half Extents", "Half the box's size along X, Y and Z.");
				track_edit(entity, col, command_history, ui::drag_float3("##HalfExtents", &col->half_extents.x, fine(0.1f), 0.01f, 100.0f));

				ui::property("Show Wireframe", "Draw the collider in the viewport.");
				ImGui::Checkbox("##ShowDebug", &col->show_debug);
				track_edit(entity, col, command_history);
				ui::end_properties();
			}
		}

		void draw_sphere_collider(me::Entity entity, editor::CommandHistory& command_history) {
			auto* col = entity.try_get_component<me::components::SphereColliderComponent>();
			if (!col) return;

			ComponentSection section(entity, "SphereCollider", ICON_FA_GLOBE, "Sphere Collider");
			if (section.remove_clicked()) { remove_via_history(entity, "SphereCollider", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Radius");
				ImGui::DragFloat("##Radius", &col->radius, fine(0.1f), 0.01f, 100.0f);
				track_edit(entity, col, command_history);

				ui::property("Show Wireframe", "Draw the collider in the viewport.");
				ImGui::Checkbox("##ShowDebug", &col->show_debug);
				track_edit(entity, col, command_history);
				ui::end_properties();
			}
		}

		// Accepts a dropped .wav/.ogg/.mp3 path from the Content Browser.
		bool accept_audio_drop(std::string& out_path) {
			bool accepted = false;
			if (ImGui::BeginDragDropTarget()) {
				if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CONTENT_BROWSER_ITEM")) {
					const char* dropped_path = (const char*)payload->Data;
					std::filesystem::path fp = dropped_path;
					if (fp.extension() == ".wav" || fp.extension() == ".ogg" || fp.extension() == ".mp3") {
						out_path = dropped_path;
						accepted = true;
					}
				}
				ImGui::EndDragDropTarget();
			}
			return accepted;
		}

		void draw_audio_source(me::Entity entity, editor::CommandHistory& command_history) {
			auto* audio = entity.try_get_component<me::components::AudioSourceComponent>();
			if (!audio) return;

			ComponentSection section(entity, "AudioSource", ICON_FA_VOLUME_HIGH, "Audio Source");
			if (section.remove_clicked()) { remove_via_history(entity, "AudioSource", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Clip", "Drop a .wav, .ogg or .mp3 from the Content Browser.");
				const bool empty = audio->filepath.empty();
				ui::asset_slot("##Clip", ICON_FA_FILE_AUDIO, empty ? "None (drop a sound)" : file_name(audio->filepath).c_str(), empty);
				std::string dropped;
				if (accept_audio_drop(dropped)) {
					if (audio->clip.handle != 0) me::audio::release(audio->clip);
					audio->filepath = dropped;
					audio->clip = me::audio::load(dropped.c_str());
				}

				ui::property("Volume");
				ImGui::DragFloat("##Volume", &audio->volume, fine(0.05f), 0.0f, 10.0f);
				track_edit(entity, audio, command_history);

				ui::property("Pitch");
				ImGui::DragFloat("##Pitch", &audio->pitch, fine(0.05f), 0.1f, 3.0f);
				track_edit(entity, audio, command_history);

				ui::property("Play on Awake");
				ImGui::Checkbox("##PlayOnAwake", &audio->play_on_awake);
				track_edit(entity, audio, command_history);

				ui::property("3D Spatial", "Volume and panning follow the distance and direction to the listener.");
				ImGui::Checkbox("##Spatial", &audio->spatial);
				track_edit(entity, audio, command_history);

				if (audio->spatial) {
					ui::property("Max Distance");
					ImGui::DragFloat("##MaxDistance", &audio->max_distance, fine(1.0f), 0.1f, 1000.0f);
					track_edit(entity, audio, command_history);
				}

				ui::property("Preview");
				if (ui::button(ICON_FA_PLAY "  Test Play", ui::Kind::Secondary, ImVec2(-FLT_MIN, 0.0f))) {
					audio->trigger_play = true;
				}
				ui::end_properties();
			}
		}

		void draw_audio_listener(me::Entity entity, editor::CommandHistory& command_history) {
			auto* listener = entity.try_get_component<me::components::AudioListenerComponent>();
			if (!listener) return;

			ComponentSection section(entity, "AudioListener", ICON_FA_HEADPHONES, "Audio Listener");
			if (section.remove_clicked()) { remove_via_history(entity, "AudioListener", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Active", "3D sounds are heard from this entity's position.");
				ImGui::Checkbox("##Active", &listener->active);
				track_edit(entity, listener, command_history);
				ui::end_properties();
			}
		}

		void draw_background_music(me::Entity entity, editor::CommandHistory& command_history) {
			auto* bgm = entity.try_get_component<me::components::BackgroundMusicComponent>();
			if (!bgm) return;

			ComponentSection section(entity, "BackgroundMusic", ICON_FA_MUSIC, "Background Music");
			if (section.remove_clicked()) { remove_via_history(entity, "BackgroundMusic", command_history); return; }
			if (!section.body_visible()) return;

			if (ui::begin_properties("##Props")) {
				ui::property("Track", "Drop a .wav, .ogg or .mp3 from the Content Browser.");
				const bool empty = bgm->filepath.empty();
				ui::asset_slot("##Track", ICON_FA_FILE_AUDIO, empty ? "None (drop a track)" : file_name(bgm->filepath).c_str(), empty);
				std::string dropped;
				if (accept_audio_drop(dropped)) {
					if (bgm->stream.handle != 0) me::audio::release(bgm->stream);
					bgm->filepath = dropped;
					bgm->stream = me::audio::load_music(dropped.c_str());
				}

				ui::property("Volume");
				ImGui::DragFloat("##Volume", &bgm->volume, fine(0.05f), 0.0f, 10.0f);
				track_edit(entity, bgm, command_history);

				ui::property("Loop");
				ImGui::Checkbox("##Loop", &bgm->loop);
				track_edit(entity, bgm, command_history);

				ui::property("Play on Awake");
				ImGui::Checkbox("##PlayOnAwake", &bgm->play_on_awake);
				track_edit(entity, bgm, command_history);

				ui::property("Preview");
				const float w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 3.0f) / 4.0f;
				if (ui::button(ICON_FA_PLAY "##Play", ui::Kind::Secondary, ImVec2(w, 0.0f))) bgm->trigger_play = true;
				ui::tooltip("Play");
				ImGui::SameLine();
				if (ui::button(ICON_FA_PAUSE "##Pause", ui::Kind::Secondary, ImVec2(w, 0.0f))) bgm->trigger_pause = true;
				ui::tooltip("Pause");
				ImGui::SameLine();
				if (ui::button(ICON_FA_FORWARD "##Resume", ui::Kind::Secondary, ImVec2(w, 0.0f))) bgm->trigger_resume = true;
				ui::tooltip("Resume");
				ImGui::SameLine();
				if (ui::button(ICON_FA_STOP "##Stop", ui::Kind::Secondary, ImVec2(w, 0.0f))) bgm->trigger_stop = true;
				ui::tooltip("Stop");
				ui::end_properties();
			}
		}

		void draw_script(me::Entity entity, editor::CommandHistory& command_history) {
			auto* script_comp = entity.try_get_component<me::components::ScriptComponent>();

			// Script attach/detach goes through the undo history as a whole-
			// component snapshot; the registry re-creates instances from paths.
			auto current_paths = [&]() {
				std::vector<std::string> p;
				if (auto* sc = entity.try_get_component<me::components::ScriptComponent>())
					for (const auto& inst : sc->scripts) p.push_back(inst.path);
				return p;
				};
			auto commit_scripts = [&](const std::vector<std::string>& paths) {
				me::ecs::json state = nullptr;
				if (!paths.empty()) {
					me::ecs::json arr = me::ecs::json::array();
					for (const auto& p : paths) arr.push_back({ {"path", p} });
					state = me::ecs::json{ {"scripts", arr} };
				}
				command_history.AddCommand(std::make_unique<editor::ReplaceComponentCommand>(
					me::get_registry(), entity.get_id(), "Script", std::move(state)));
				};

			if (script_comp) {
				// Scripts are detached one by one below, not as a whole component.
				ComponentSection section(entity, "Script", ICON_FA_CODE, "Lua Scripts", /*removable*/ false);
				if (section.body_visible()) {
					size_t script_to_delete = (size_t)-1;
					const float button_size = ImGui::GetFrameHeight();

					for (size_t i = 0; i < script_comp->scripts.size(); ++i) {
						ImGui::PushID((int)i);
						const std::string& path = script_comp->scripts[i].path;
						const float right_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - button_size;
						ImGui::AlignTextToFramePadding();
						ImGui::TextColored(ui::col::success, ICON_FA_FILE_CODE);
						ImGui::SameLine();
						ImGui::TextUnformatted(file_name(path).c_str());
						ui::tooltip(path.c_str());
						ImGui::SameLine(right_x);
						if (ui::icon_button(ICON_FA_TRASH_CAN, false, button_size)) script_to_delete = i;
						ui::tooltip("Detach script");
						ImGui::PopID();
					}

					if (script_to_delete != (size_t)-1) {
						auto paths = current_paths();
						if (script_to_delete < paths.size()) {
							paths.erase(paths.begin() + script_to_delete);
							commit_scripts(paths); // empty list removes the component
						}
						script_comp = entity.try_get_component<me::components::ScriptComponent>();
					}
				}
			}

			ImGui::Spacing();
			ui::drop_zone("##ScriptDrop", ICON_FA_FILE_CODE, "Drop a .lua script here", "CONTENT_BROWSER_ITEM");
			if (ImGui::BeginDragDropTarget()) {
				if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CONTENT_BROWSER_ITEM")) {
					const char* dropped_path = (const char*)payload->Data;
					std::string path_str(dropped_path);

					if (path_str.find(".lua") != std::string::npos) {
						auto paths = current_paths();
						bool already_attached = std::find(paths.begin(), paths.end(), path_str) != paths.end();
						if (!already_attached) {
							paths.push_back(path_str);
							commit_scripts(paths);
						}
					}
				}
				ImGui::EndDragDropTarget();
			}
		}

		// =================================================================
		// COMPONENT TABLE — single source of truth for the per-component panels
		// (driven by on_imgui_render) and the Add-Component menu.
		// =================================================================

		template <typename T> bool insp_has(me::Entity e) { return e.has_component<T>(); }

		enum class AddGroup { Rendering, Physics, Audio };

		struct InspectorComponent {
			const char* label;                                   // Add-menu text
			const char* icon;                                    // Add-menu icon
			AddGroup group;                                      // Add-menu sections
			bool (*has)(me::Entity);
			void (*draw)(me::Entity, editor::CommandHistory&);   // nullptr => addable but no panel yet
			const char* meta_name;                               // me::ecs registry key (drives undoable add)
		};

		const std::vector<InspectorComponent>& inspector_components() {
			using namespace me::components;
			static const std::vector<InspectorComponent> table = {
				{ "3D Primitive Shape", ICON_FA_SHAPES,         AddGroup::Rendering, insp_has<Shape3DComponent>,          draw_shape3d,           "MeshRenderer" },
				{ "3D Model",           ICON_FA_CUBES,          AddGroup::Rendering, insp_has<Model3DComponent>,          draw_model3d,           "Model" },
				{ "Material",           ICON_FA_PALETTE,        AddGroup::Rendering, insp_has<MaterialComponent>,         draw_material,          "Material" },
				{ "Camera",             ICON_FA_VIDEO,          AddGroup::Rendering, insp_has<CameraComponent>,           draw_camera,            "Camera" },
				{ "Light",              ICON_FA_LIGHTBULB,      AddGroup::Rendering, insp_has<LightComponent>,            draw_light,             "Light" },
				{ "Directional Light",  ICON_FA_SUN,            AddGroup::Rendering, insp_has<DirectionalLightComponent>, draw_directional_light, "DirectionalLight" },
				{ "Rigid Body",         ICON_FA_WEIGHT_HANGING, AddGroup::Physics,   insp_has<RigidBodyComponent>,        draw_rigidbody,         "RigidBody" },
				{ "Box Collider",       ICON_FA_BOX,            AddGroup::Physics,   insp_has<BoxColliderComponent>,      draw_box_collider,      "BoxCollider" },
				{ "Sphere Collider",    ICON_FA_GLOBE,          AddGroup::Physics,   insp_has<SphereColliderComponent>,   draw_sphere_collider,   "SphereCollider" },
				{ "Audio Source",       ICON_FA_VOLUME_HIGH,    AddGroup::Audio,     insp_has<AudioSourceComponent>,      draw_audio_source,      "AudioSource" },
				{ "Audio Listener",     ICON_FA_HEADPHONES,     AddGroup::Audio,     insp_has<AudioListenerComponent>,    draw_audio_listener,    "AudioListener" },
				{ "Background Music",   ICON_FA_MUSIC,          AddGroup::Audio,     insp_has<BackgroundMusicComponent>,  draw_background_music,  "BackgroundMusic" },
			};
			return table;
		}

		const char* group_name(AddGroup group) {
			switch (group) {
			case AddGroup::Physics: return "Physics";
			case AddGroup::Audio:   return "Audio";
			default:                return "Rendering";
			}
		}

		void draw_add_component_menu(me::Entity entity, editor::CommandHistory& command_history) {
			ImGui::Spacing();
			if (ui::button(ICON_FA_PLUS "  Add Component", ui::Kind::Primary, ImVec2(-FLT_MIN, ImGui::GetFrameHeight() + 6.0f))) {
				ImGui::OpenPopup("AddComponentPopup");
			}

			if (ImGui::BeginPopup("AddComponentPopup")) {
				// A copied component (other than Transform, which every entity
				// has) can go onto the entities that don't have it yet.
				if (!s_Clipboard.meta.empty() && s_Clipboard.meta != "Transform") {
					auto& reg = me::get_registry();
					const auto* meta = me::ecs::find(s_Clipboard.meta);
					std::vector<me::entity::entity_id> missing;
					for (auto id : paste_targets(entity))
						if (meta && !meta->has(reg, id)) missing.push_back(id);

					ImGui::SeparatorText("Clipboard");
					std::string paste = ICON_FA_PASTE "  Paste " + s_Clipboard.label;
					if (missing.size() > 1) paste += " to " + std::to_string(missing.size()) + " Entities";
					if (ImGui::MenuItem(paste.c_str(), nullptr, false, !missing.empty()))
						s_PendingPaste = PendingPaste{ missing, true };
				}

				bool first = true;
				AddGroup prev = AddGroup::Rendering;
				for (const auto& c : inspector_components()) {
					if (first || c.group != prev) ImGui::SeparatorText(group_name(c.group));
					first = false;
					prev = c.group;

					// Components the entity already has stay listed, greyed out,
					// so the menu always shows the full set.
					char label[96];
					snprintf(label, sizeof(label), "%s  %s", c.icon, c.label);
					const bool present = c.has(entity);
					if (ImGui::MenuItem(label, nullptr, false, !present)) {
						command_history.AddCommand(std::make_unique<editor::AddComponentCommand>(
							me::get_registry(), entity.get_id(), c.meta_name));
					}
				}
				ImGui::EndPopup();
			}
		}

	} // namespace

	void InspectorPanel::on_imgui_render(me::Entity selected_entity, const std::vector<me::entity::entity_id>& selection,
		editor::CommandHistory& command_history) {
		ImGui::Begin("Inspector");
		s_Selection = &selection;

		if (selected_entity.is_valid()) {
			// The header, Transform and Scripts are special (no remove button /
			// bespoke UI), so they're drawn explicitly; everything else comes
			// from the table.
			draw_header(selected_entity, command_history);

			// With several selected, the fields edit the active entity only.
			int selected_count = 0;
			for (auto e : selection)
				if (me::get_registry().is_alive(e)) ++selected_count;
			if (selected_count > 1) {
				ImGui::TextColored(ui::col::text_dim, ICON_FA_LAYER_GROUP "  %d selected", selected_count);
				ImGui::SameLine();
				ImGui::TextColored(ui::col::text_faint, "- the fields edit this one");
				ui::tooltip("Delete, Duplicate, the gizmo and Paste Values (in a component's menu) "
					"apply to every selected entity; the fields below edit this one.");
				ImGui::Spacing();
			}

			draw_transform(selected_entity, command_history);

			for (const auto& c : inspector_components()) {
				if (c.draw) c.draw(selected_entity, command_history);
			}

			draw_script(selected_entity, command_history);
			draw_add_component_menu(selected_entity, command_history);
		} else {
			ui::empty_state(ICON_FA_ARROW_POINTER, "Nothing selected",
				"Select an entity in the Scene Hierarchy, or click one in the viewport, to edit its properties.");
		}

		ImGui::End();
		s_Selection = nullptr;
		run_pending_paste(command_history); // after the widgets: see PendingPaste
	}

}
