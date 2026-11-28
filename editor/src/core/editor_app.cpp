#include "editor/core/editor_app.hpp"
#include "editor/core/entity_commands.hpp"
#include "editor/core/spawn.hpp"
#include "editor/ui/toast.hpp"
#include "editor/ui/ui.hpp"
#include "editor/utils/file_dialogs.hpp"

#include <imgui.h>
#include <imgui_internal.h> // BeginViewportSideBar (toolbar + status bar)
#include <rlImGui.h>
#include <ImGuizmo.h>
#include <raymath.h>
#include <nlohmann/json.hpp>
#include <fstream>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <cstdio>

#include <mini-engine-raylib/core/engine.hpp>
#include <mini-engine-raylib/core/version.hpp>
#include <mini-engine-raylib/core/vfs.hpp>
#include <mini-engine-raylib/core/file_system.hpp>
#include <mini-engine-raylib/core/events.hpp>
#include <mini-engine-raylib/core/logger.hpp>
#include <mini-engine-raylib/input/input.hpp>
#include <mini-engine-raylib/audio/audio.hpp>
#include <mini-engine-raylib/render/renderer.hpp>
#include <mini-engine-raylib/scene/scene_manager.hpp>
#include <mini-engine-raylib/ecs/script_component.hpp>
#include <mini-engine-raylib/ecs/audio_components.hpp>
#include <mini-engine-raylib/ecs/physics_components.hpp>
#include <mini-engine-raylib/ecs/component_registry.hpp>
#include <mini-engine-raylib/systems/camera_system.hpp>
#include <mini-engine-raylib/systems/physics_system.hpp>
#include <mini-engine-raylib/systems/audio_system.hpp>
#include <mini-engine-raylib/render/bvh.hpp> // a model's local bounds (selection outline)

namespace editor {

	namespace {

		// The 12 edges of the box [lo, hi] through `m`, drawn as corner brackets
		// (a quarter of each edge from both ends): marks the object without
		// hiding it.
		void draw_box_corners(Vector3 lo, Vector3 hi, const Matrix& m, ::Color c) {
			Vector3 p[8];
			for (int i = 0; i < 8; ++i)
				p[i] = Vector3Transform({ (i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z }, m);
			for (int i = 0; i < 8; ++i) {
				for (int bit = 1; bit < 8; bit <<= 1) {
					if (i & bit) continue; // each edge once, from its lower corner
					const Vector3 a = p[i], b = p[i | bit];
					const Vector3 d = Vector3Scale(Vector3Subtract(b, a), 0.25f);
					DrawLine3D(a, Vector3Add(a, d), c);
					DrawLine3D(b, Vector3Subtract(b, d), c);
				}
			}
		}

		// Selected entities in the viewport: brackets on each one's oriented
		// bounds (primitive, or the model's mesh bounds), or a small box for
		// things with no geometry (lights, cameras, empties). The active
		// entity, which has the gizmo and fills the Inspector, is brighter.
		void draw_selection_outlines(me::Registry& reg, const std::vector<me::entity::entity_id>& selection,
			me::entity::entity_id active) {
			using namespace me::components;
			for (auto e : selection) {
				if (!reg.is_alive(e)) continue;
				auto* t = reg.try_get_component<TransformComponent>(e);
				if (!t) continue;

				Matrix m = t->model_matrix;
				Vector3 lo = { -1.0f, -1.0f, -1.0f }, hi = { 1.0f, 1.0f, 1.0f }; // unit primitives span -1..1
				const auto* model = reg.try_get_component<Model3DComponent>(e);
				const auto* blas = model ? me::assets::internal_get_model_bvh(model->model) : nullptr;
				if (auto* shape = reg.try_get_component<Shape3DComponent>(e)) {
					if (shape->type == Shape3DComponent::Plane) lo.y = hi.y = 0.0f;
				} else if (blas && blas->local_bounds.valid()) {
					lo = blas->local_bounds.min;
					hi = blas->local_bounds.max;
				} else {
					m = MatrixTranslate(t->model_matrix.m12, t->model_matrix.m13, t->model_matrix.m14);
					lo = { -0.35f, -0.35f, -0.35f };
					hi = { 0.35f, 0.35f, 0.35f };
				}

				// ui::col::accent_text (active) and ui::col::accent.
				const ::Color c = (e == active) ? ::Color{ 187, 163, 255, 255 } : ::Color{ 139, 92, 246, 255 };
				draw_box_corners(lo, hi, m, c);
			}
		}

	} // namespace

	void EditorApp::on_start() {
		me::input::bind_digital_axis("MoveY", me::input::Key::Q, me::input::Key::E, 1.0f);

		// Mount the root folder (where the executable lives)
		me::vfs::mount("root", ".");

		// Mount the engine assets folder
		me::vfs::mount("engine", "assets");

		// Window/taskbar icon (the .exe file icon is baked in via resources/app.rc).
		{
			Image icon = LoadImage("assets/icon.png");
			if (icon.data) {
				ImageFormat(&icon, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
				SetWindowIcon(icon);
				UnloadImage(icon);
			}
		}

		rlImGuiSetup(true);
		ui::load_fonts();
		ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
		// A plain click (no drag) on a numeric field starts typing, as in Blender,
		// instead of requiring a double-click; dragging still scrubs the value.
		ImGui::GetIO().ConfigDragClickToInputText = true;

		// Explicit-save layout model: disable ImGui's continuous imgui.ini
		// autosave. The layout you see on startup is the last one you SAVED
		// (layout_edit.ini), falling back to the default shipped with the app —
		// so a fresh install looks the same as the author's setup.
		ImGui::GetIO().IniFilename = nullptr;
		{
			auto user_file = me::vfs::resolve("root://layout_edit.ini");
			if (std::filesystem::exists(user_file)) m_PendingLayoutLoad = "root://layout_edit.ini";
			else m_PendingLayoutLoad = "root://assets/layouts/layout_edit.ini"; // skipped if absent
		}

		ui::apply_theme();

		subcribe_events();

		// Wire up the Project Hub Callbacks
		m_HubPanel.on_project_open = [this](const std::filesystem::path& p) { load_project(p); };
		m_HubPanel.on_project_create = [this](const std::filesystem::path& p) { create_project(p); };
		m_HubPanel.on_recent_remove = [this](const std::string& p) {
			m_RecentProjects.erase(std::remove(m_RecentProjects.begin(), m_RecentProjects.end(), p), m_RecentProjects.end());
			m_HubPanel.set_recent_projects(m_RecentProjects);
			save_engine_config();
			};

		// Content Browser double-click on a model: add it where the editor view
		// looks (dragging it into the viewport places it under the mouse).
		m_BrowserPanel.on_spawn_model = [this](const std::string& vfs_path) {
			if (m_SceneState == SceneState::Play) {
				// Play runs on a copy of the scene that Stop throws away.
				ui::toast(ui::ToastKind::Info, "Stop playing to add models to the scene.");
				return;
			}
			const auto id = spawn_model(me::get_registry(), m_CommandHistory, vfs_path,
				view_spawn_point(m_EditorCameraTransform.position, m_EditorCamera.target));
			me::get_event_bus().publish<me::events::EntitySelectedEvent>(id);
			};

		load_engine_config();
		m_ViewportPanel.on_start();
		apply_frame_pacing();

		me::render::init();
		me::physics::init();

		// Any edit, undo or redo marks the scene dirty (window-title "*") and, in
		// Render mode, restarts the raytracer accumulation.
		m_CommandHistory.on_scene_changed = [this]() {
			m_SceneDirty = true;
			if (m_SceneState == SceneState::Render) {
				m_Raytracer.reset_accumulation(&me::get_registry());
			}
			};
	}

	void EditorApp::on_shutdown() {
		me::physics::shutdown();
		me::render::shutdown();
		m_ViewportPanel.on_shutdown();
		rlImGuiShutdown();
	}

	void EditorApp::subcribe_events() {
		auto& bus = me::get_event_bus();
		bus.subscribe<me::events::LogEvent>([](auto* e) {
			ConsolePanel::add_log(e->message, e->level);
			if (e->level == me::logger::LogLevel::Info) return;

			// Warnings and errors also show as a notice, so they're seen with
			// the Console closed: the first line (details stay in the Console),
			// one notice per level so a burst updates it instead of stacking.
			std::string line = e->message.substr(0, e->message.find('\n'));
			if (line.size() != e->message.size()) {
				while (!line.empty() && (line.back() == ':' || line.back() == ' ')) line.pop_back();
				line += " (details in the Console)";
			}
			if (line.size() > 180) {
				size_t cut = 177; // don't split a UTF-8 character
				while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;
				line = line.substr(0, cut) + "...";
			}
			const bool error = (e->level == me::logger::LogLevel::Error);
			ui::toast(error ? ui::ToastKind::Error : ui::ToastKind::Warning, std::move(line),
				error ? "log.error" : "log.warning");
			});
		bus.subscribe<me::events::SceneLoadedEvent>([this](auto* e) {
			// Every load rebuilds all entities under new ids, so the undo
			// history (and the selection) can't survive the swap.
			m_CommandHistory.Clear();
			m_HierarchyPanel.set_selected_entity(me::entity::null);
			// A load during play is a runtime transition (Lua's Scene.load), not
			// an editing operation: leave the current-scene path, the dirty flag
			// and the animation sidecar alone — otherwise Ctrl+S after stopping
			// would write the restored edit scene over the script-loaded file.
			if (me::is_playing()) return;
			if (e->filepath.find(".temp_play.json") == std::string::npos) {
				m_CurrentScenePath = e->filepath;
				m_SceneDirty = false; // freshly loaded == on-disk state
				load_animation_sidecar();
				remember_last_scene(); // reopen this scene next time the project loads
			}
			});
		bus.subscribe<me::events::SceneOpenRequestEvent>([this](auto* e) {
			request_open_scene(e->filepath);
			});
		bus.subscribe<me::events::EntitySelectedEvent>([this](auto* e) {
			if (e->toggle) m_HierarchyPanel.toggle_selected(e->entity_id);
			else m_HierarchyPanel.set_selected_entity(e->entity_id);

			// Orbit around the active entity.
			auto& reg = me::get_registry();
			const auto active = m_HierarchyPanel.get_selected_entity().get_id();
			if (auto* t = reg.try_get_component<me::components::TransformComponent>(active)) {
				m_OrbitTarget = { t->position.x, t->position.y, t->position.z };
			}
			});

		bus.subscribe<me::events::PlayStateChangedEvent>([](auto* e) {});
		bus.subscribe<me::events::PauseStateChangedEvent>([](auto* e) {});

		// Lua's Engine.quit(): in the editor that means "leave play mode" — but it
		// fires mid-script-update, and stopping reloads the scene (destroying the
		// script pool being iterated). Park it; on_update honors it after the frame.
		bus.subscribe<me::events::QuitRequestedEvent>([this](auto*) {
			if (me::is_playing()) m_QuitToEditorRequested = true;
			});
	}

	void EditorApp::on_resize(int width, int height) {}

	void EditorApp::on_update(float dt) {
		if (me::input::action_pressed("Quit") && !ImGui::GetIO().WantCaptureKeyboard) {
			request_exit(); // prompts about unsaved changes instead of dropping them
		}

		if (!m_IsProjectLoaded) return;

		// Before anything this frame can create an entity (and reuse the id of
		// one destroyed last frame), forget the destroyed ones.
		m_HierarchyPanel.prune_selection();

		// A script's Engine.quit() arrived during world_update; stop play now,
		// at a safe point outside the script iteration.
		if (m_QuitToEditorRequested) {
			m_QuitToEditorRequested = false;
			if (m_SceneState == SceneState::Play) on_stop();
		}

		// During Play, the *game* owns the view + mouse only when the scene has
		// an active camera. With no scene camera the play view falls back to the
		// editor fly-cam (see on_render), so that camera must stay drivable.
		const bool game_owns_view = (m_SceneState == SceneState::Play) && has_active_scene_camera();

		// Playtest focus: click the viewport to hand input + cursor to the game;
		// press Escape to take them back for the editor. The gate suppresses the
		// game's input and frees the cursor while unfocused (ImGui/raylib calls
		// here are editor-level, never gated). Done before poll_shortcuts so the
		// Escape that unfocuses doesn't also reach anything else.
		if (game_owns_view) {
			if (!m_PlaytestFocused) {
				if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && m_ViewportPanel.is_hovered()) {
					m_PlaytestFocused = true;
					me::input::set_input_gate(true); // game gets input; its lock intent applies
				}
			} else if (IsKeyPressed(KEY_ESCAPE)) {
				m_PlaytestFocused = false;
				me::input::set_input_gate(false); // free the mouse for the editor
			}
		} else if (m_SceneState == SceneState::Play) {
			// Play with no scene camera: the editor fly-cam is the view, so keep
			// input flowing to it (gate open) and skip the focus handover.
			m_PlaytestFocused = false;
			if (!me::input::is_input_gate_open()) me::input::set_input_gate(true);
		}

		if (m_FlySpeedToastTimer > 0.0f) m_FlySpeedToastTimer -= dt;

		// Animation preview playback (moves the editor camera along the track).
		// Paused while an offline render owns the raytracer.
		if (!m_IsExporting) {
			m_AnimationPanel.update_preview(dt, m_Animation,
				m_EditorCameraTransform, m_EditorCamera, m_Raytracer,
				m_SceneState == SceneState::Render);
		}

		// OS-Level File Dropping
		if (IsFileDropped()) {
			FilePathList dropped_files = LoadDroppedFiles();
			std::filesystem::path target_dir = m_BrowserPanel.get_current_directory();

			for (unsigned int i = 0; i < dropped_files.count; i++) {
				try {
					std::filesystem::copy(dropped_files.paths[i], target_dir / std::filesystem::path(dropped_files.paths[i]).filename(),
						std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing);
					me::logger::info("Imported: " + std::filesystem::path(dropped_files.paths[i]).filename().string());
				} catch (const std::exception& e) {
					me::logger::error("Failed to import file: " + std::string(e.what()));
				}
			}
			UnloadDroppedFiles(dropped_files);
			m_BrowserPanel.refresh(); // show the imported files right away
		}

		// Editor Camera Flying. Runs whenever the editor fly-cam owns the view:
		// always in Edit/Render, and in Play only when the scene has no active
		// camera (game_owns_view is false). When the game owns the view its scene
		// camera is in charge and the mouse belongs to the game, so the RMB-to-fly
		// grab must not run here or right-clicking would steal/release the cursor.
		if (!game_owns_view) {
			if (m_ViewportPanel.is_hovered() && me::input::action_pressed("MouseRight")) {
				m_IsFlying = true;
				me::input::lock_cursor();
			}

			if (m_IsFlying) {
				// Scroll while flying tunes the base fly speed (Shift/Ctrl in the
				// camera system give a temporary sprint/precision modifier on top).
				float wheel = GetMouseWheelMove();
				if (wheel != 0.0f) {
					m_EditorCamera.move_speed = std::clamp(m_EditorCamera.move_speed * (1.0f + 0.15f * wheel), 0.5f, 100.0f);
					m_FlySpeedToastTimer = 1.25f; // show the new speed briefly
				}

				bool orbiting = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
				if (orbiting)
					me::camera::orbit_editor_camera(m_EditorCameraTransform, m_EditorCamera, m_OrbitTarget, dt);
				else
					me::camera::update_editor_camera(m_EditorCameraTransform, m_EditorCamera, dt);

				if (me::input::action_released("MouseRight")) {
					m_IsFlying = false;
					me::input::unlock_cursor();
				}
			}
		}

		// ==========================================
		// RAYTRACER UPDATE
		// ==========================================
		// While exporting, the progress modal drives the renders at the export
		// resolution — pause the viewport pass so all time goes to the export.
		if (m_SceneState == SceneState::Render && !m_IsExporting) {
			// A debug view waiting for its compile toast to show (draw_raytracer_settings).
			if (m_PendingDebugViewFrames > 0 && --m_PendingDebugViewFrames == 0) {
				m_Raytracer.debug_view = m_PendingDebugView;
				m_Raytracer.reset_accumulation();
			}
			m_Raytracer.on_update(me::get_registry(), m_EditorCamera, m_EditorCameraTransform);
		}
		update_render_pacing();

		// RT Play mode: one burst of path-traced samples per frame, rendered from
		// the scene's active camera (the same view the raster play pass would use).
		if (m_SceneState == SceneState::Play && m_RaytracePlayMode && !m_IsExporting) {
			auto& reg = me::get_registry();
			const me::components::TransformComponent* view_t = &m_EditorCameraTransform;
			const me::components::CameraComponent* view_c = &m_EditorCamera;
			for (auto [e, cam] : reg.view<me::components::CameraComponent>()) {
				if (!cam.active) continue;
				if (auto* t = reg.try_get_component<me::components::TransformComponent>(e)) {
					view_t = t;
					view_c = &cam;
					break;
				}
			}
			m_Raytracer.render_realtime_frame(reg, *view_c, *view_t);
		}

		poll_shortcuts();
		update_window_title();

		// ==========================================
		// 3D AUDIO SPATIAL UPDATE
		// ==========================================
		// Calculate the Editor Camera's forward vector
		Vector3 editor_pos = { m_EditorCameraTransform.position.x, m_EditorCameraTransform.position.y, m_EditorCameraTransform.position.z };
		Vector3 editor_target = { m_EditorCamera.target.x, m_EditorCamera.target.y, m_EditorCamera.target.z };
		Vector3 editor_forward = Vector3Normalize(Vector3Subtract(editor_target, editor_pos));
		Vector3 editor_up = { m_EditorCamera.up.x, m_EditorCamera.up.y, m_EditorCamera.up.z };

		me::systems::audio_update(me::get_registry(), editor_pos, editor_forward, editor_up);
	}

	void EditorApp::on_render() {
		if (!m_IsProjectLoaded) {
			m_HubPanel.on_imgui_render();
			return;
		}

		// Choose the viewport camera: the editor fly-cam while editing; the active
		// scene CameraComponent while playing (falling back to the editor cam if the
		// scene has none, so the view never goes black).
		const me::components::TransformComponent* view_t = &m_EditorCameraTransform;
		const me::components::CameraComponent* view_c = &m_EditorCamera;
		if (m_SceneState == SceneState::Play) {
			auto& reg = me::get_registry();
			for (auto [e, cam] : reg.view<me::components::CameraComponent>()) {
				if (!cam.active) continue;
				if (auto* t = reg.try_get_component<me::components::TransformComponent>(e)) {
					view_t = t;
					view_c = &cam;
					break;
				}
			}
		}

		// The path tracer's image replaces the raster view in Render mode and in
		// RT Play: drawing the scene (and its shadow map) there would be thrown away.
		const bool rt_view = (m_SceneState == SceneState::Render) ||
			(m_SceneState == SceneState::Play && m_RaytracePlayMode);
		if (!rt_view) draw_raster_view(view_t, view_c);

		// 2. Render the UI
		ClearBackground(BLACK);
		rlImGuiBegin();
		ImGuizmo::BeginFrame();

		// ==========================================
		// DEFERRED UI LAYOUT LOADING & SAVING
		// ==========================================
		// Layout files are saved/loaded by name so the same machinery serves the
		// user's custom layout AND the automatic per-mode (Edit/Render) layouts.
		if (!m_PendingLayoutSave.empty()) {
			std::string path = me::vfs::resolve(m_PendingLayoutSave);
			ImGui::SaveIniSettingsToDisk(path.c_str());
			me::logger::info("Saved layout to: " + path);
			ui::toast(ui::ToastKind::Success, "Layout saved");
			m_PendingLayoutSave.clear();
		}

		if (!m_PendingLayoutLoad.empty()) {
			std::string path = me::vfs::resolve(m_PendingLayoutLoad);
			// A mode layout that was never saved simply keeps the current layout.
			if (std::filesystem::exists(path)) {
				ImGui::LoadIniSettingsFromDisk(path.c_str());
				me::logger::info("Loaded layout from: " + path);
			}
			m_PendingLayoutLoad.clear();
		}

		if (!m_PendingLayoutLoadMem.empty()) {
			// In-session stash from the mode we're returning to.
			ImGui::LoadIniSettingsFromMemory(m_PendingLayoutLoadMem.c_str(), m_PendingLayoutLoadMem.size());
			m_PendingLayoutLoadMem.clear();
		}

		ImGui::DockSpaceOverViewport(0, ImGui::GetMainViewport());

		draw_menu_bar();
		draw_toolbar();
		draw_status_bar();

		// --- Draw Panels (per-mode visibility; toggled in View > Panels) ---
		PanelSet& panels = active_panels();

		// The Hierarchy's "+" menu places new entities where the editor view looks.
		m_HierarchyPanel.set_view(m_EditorCameraTransform.position, m_EditorCamera.target);
		if (panels.hierarchy) m_HierarchyPanel.on_imgui_render(m_CommandHistory);
		me::Entity selected_entity = m_HierarchyPanel.get_selected_entity();

		// Keep orbit target in sync with whatever is selected
		if (selected_entity.is_valid()) {
			auto* t = selected_entity.try_get_component<me::components::TransformComponent>();
			if (t) m_OrbitTarget = { t->position.x, t->position.y, t->position.z };
		}

		if (panels.inspector) m_InspectorPanel.on_imgui_render(selected_entity, m_HierarchyPanel.get_selection(), m_CommandHistory);
		if (panels.browser) m_BrowserPanel.on_imgui_render();
		if (panels.console) m_ConsolePanel.on_imgui_render();
		if (panels.animation) {
			m_AnimationPanel.on_imgui_render(m_Animation,
				m_EditorCameraTransform, m_EditorCamera, m_Raytracer,
				selected_entity,
				m_SceneState == SceneState::Render,
				m_CommandHistory,
				[this]() { m_ShowAnimRenderModal = true; });
		}

		int active_gizmo = (m_SceneState == SceneState::Edit) ? m_GizmoType : -1;
		bool is_rendering = (m_SceneState == SceneState::Render);
		// The raytracer's output replaces the raster view in Render mode and in
		// RT Play; passing nullptr shows the regular viewport texture.
		bool show_rt_view = is_rendering || (m_SceneState == SceneState::Play && m_RaytracePlayMode);

		if (is_rendering && panels.path_inspector)
			m_PathInspectorPanel.on_imgui_render(m_Raytracer, m_EditorCamera, m_EditorCameraTransform);

		m_ViewportPanel.on_imgui_render(
			m_EditorCameraTransform,
			m_EditorCamera,
			selected_entity,
			m_HierarchyPanel.selection_roots(),   // what a gizmo drag moves
			active_gizmo,
			m_CommandHistory,
			show_rt_view ? m_Raytracer.get_texture() : nullptr,
			is_rendering,                         // Pass the state boolean
			m_SceneState == SceneState::Play,     // For the mode-colored frame
			&m_Raytracer,                         // For click-to-focus (DoF)
			is_rendering && panels.path_inspector ? &m_PathInspectorPanel : nullptr
		);

		// ==========================================
		// RAYTRACER SETTINGS WINDOW
		// ==========================================
		// Keep the raytracer sized to the viewport in Render mode (and RT Play) —
		// independent of whether the settings window itself is visible. Skipped
		// while exporting: the offline render owns the resolution then, and this
		// tracker would stomp it back to viewport size (resetting accumulation
		// and silently exporting at viewport resolution).
		const bool rt_play_active = (m_SceneState == SceneState::Play && m_RaytracePlayMode);
		if ((m_SceneState == SceneState::Render || rt_play_active) && !m_IsExporting) {
			int new_w = (int)(m_ViewportPanel.get_bounds().x * m_Raytracer.resolution_scale);
			int new_h = (int)(m_ViewportPanel.get_bounds().y * m_Raytracer.resolution_scale);
			if (new_w < 1) new_w = 1;
			if (new_h < 1) new_h = 1;
			if (new_w != m_Raytracer.get_width() || new_h != m_Raytracer.get_height()) {
				m_Raytracer.resize(new_w, new_h);
			}
		}

		if ((m_SceneState == SceneState::Render || rt_play_active) && panels.raytracer_settings)
			draw_raytracer_settings();

		draw_overlays();
		draw_modals();
		ui::draw_toasts();

		rlImGuiEnd();
	}

	// The rasterized viewport (Edit, and Play with the rasterizer): shadow map,
	// scene, grid, editor gizmos and selection, into the viewport texture.
	void EditorApp::draw_raster_view(const me::components::TransformComponent* view_t,
		const me::components::CameraComponent* view_c) {
		// 1. Shadow pass — binds its own depth framebuffer, so it must run BEFORE the viewport texture is bound.
		me::render::render_shadows({ view_t->position.x, view_t->position.y, view_t->position.z });

		// 2. Render the 3D World to the Viewport Texture
		m_ViewportPanel.begin_render();

		me::render::clear_world(me::Color{ 30, 30, 30, 255 });
		me::render::render_world(view_t, view_c);

		// --- Pack ECS data into a raw Raylib struct to draw the grid & gizmos ---
		Camera3D gridCam = { 0 };
		gridCam.position = view_t->world_position();
		gridCam.target = { view_c->target.x, view_c->target.y, view_c->target.z };
		gridCam.up = { view_c->up.x, view_c->up.y, view_c->up.z };
		gridCam.fovy = view_c->fov;
		gridCam.projection = (view_c->projection == 1) ? CAMERA_ORTHOGRAPHIC : CAMERA_PERSPECTIVE;

		BeginMode3D(gridCam);

		// Draw the baseline editor grid (edit mode only — keep the play view clean)
		if (m_SceneState == SceneState::Edit) DrawGrid(100, 1.0f);

		// ==========================================
		// DRAW EDITOR GIZMOS (Lights, Cameras, etc.)
		// ==========================================
		if (m_SceneState == SceneState::Edit) {
			auto& reg = me::get_registry();

			// 1. Point Light Gizmos (A simple wireframe sphere)
			for (auto [e, l, t] : reg.view<me::components::LightComponent, me::components::TransformComponent>()) {
				(void)e;
				::Color c = { l.color.r, l.color.g, l.color.b, 255 };
				DrawSphereWires(t.world_position(), 0.25f, 8, 8, c);
			}

			// 2. Directional Light Gizmo (A sphere with a directional arrow)
			for (auto [e, dl, t] : reg.view<me::components::DirectionalLightComponent, me::components::TransformComponent>()) {
				(void)e;
				::Color c = { dl.color.r, dl.color.g, dl.color.b, 255 };
				Vector3 pos = t.world_position();

				// Calculate the exact forward direction based on rotation
				float pitch = t.rotation.x * DEG2RAD;
				float yaw = t.rotation.y * DEG2RAD;
				Vector3 dir = {
					std::cos(pitch) * std::sin(yaw),
					-std::sin(pitch),
					std::cos(pitch) * std::cos(yaw)
				};
				dir = Vector3Normalize(dir);

				// Draw the Sun origin and the line pointing out
				DrawSphereWires(pos, 0.5f, 12, 12, c);

				Vector3 endPos = { pos.x + dir.x * 3.0f, pos.y + dir.y * 3.0f, pos.z + dir.z * 3.0f };
				DrawLine3D(pos, endPos, c);

				// Draw a tiny solid sphere at the end to act as an arrowhead
				DrawSphere(endPos, 0.15f, c);
			}

			// 3. Camera Gizmos (a wireframe body + the view frustum toward the target)
			for (auto [e, cam, t] : reg.view<me::components::CameraComponent, me::components::TransformComponent>()) {
				(void)e;

				// The active (rendering) camera draws warm yellow; inactive ones gray.
				::Color c = cam.active ? ::Color{ 245, 200, 70, 255 } : ::Color{ 150, 150, 150, 255 };
				Vector3 pos = t.world_position();

				// Camera body
				DrawCubeWires(pos, 0.45f, 0.35f, 0.6f, c);

				// View basis from the look-at target (what the camera actually renders).
				Vector3 fwd = Vector3Subtract({ cam.target.x, cam.target.y, cam.target.z }, pos);
				if (Vector3LengthSqr(fwd) < 1e-6f) fwd = { 0.0f, 0.0f, 1.0f };
				fwd = Vector3Normalize(fwd);
				Vector3 up_ref = Vector3Normalize({ cam.up.x, cam.up.y, cam.up.z });
				Vector3 right = Vector3CrossProduct(fwd, up_ref);
				if (Vector3LengthSqr(right) < 1e-6f) right = { 1.0f, 0.0f, 0.0f };
				right = Vector3Normalize(right);
				Vector3 up = Vector3Normalize(Vector3CrossProduct(right, fwd));

				// A short frustum pyramid sized by the camera's FOV (16:9 face).
				const float depth = 1.4f;
				float half_h = std::tan(cam.fov * 0.5f * DEG2RAD) * depth;
				float half_w = half_h * (16.0f / 9.0f);

				Vector3 center = { pos.x + fwd.x * depth, pos.y + fwd.y * depth, pos.z + fwd.z * depth };
				Vector3 corners[4];
				for (int k = 0; k < 4; ++k) {
					float sx = (k == 0 || k == 3) ? -1.0f : 1.0f;
					float sy = (k < 2) ? 1.0f : -1.0f;
					corners[k] = {
						center.x + right.x * half_w * sx + up.x * half_h * sy,
						center.y + right.y * half_w * sx + up.y * half_h * sy,
						center.z + right.z * half_w * sx + up.z * half_h * sy
					};
				}
				for (int k = 0; k < 4; ++k) {
					DrawLine3D(pos, corners[k], c);
					DrawLine3D(corners[k], corners[(k + 1) % 4], c);
				}

				// A small "up" tick on the top edge so orientation reads at a glance.
				Vector3 top_mid = {
					(corners[0].x + corners[1].x) * 0.5f,
					(corners[0].y + corners[1].y) * 0.5f,
					(corners[0].z + corners[1].z) * 0.5f
				};
				DrawLine3D(top_mid, { top_mid.x + up.x * 0.25f, top_mid.y + up.y * 0.25f, top_mid.z + up.z * 0.25f }, c);
			}

			// 4. Selection: corner brackets on each selected entity's bounds.
			draw_selection_outlines(reg, m_HierarchyPanel.get_selection(), m_HierarchyPanel.get_selected_entity().get_id());
		}

		// --- Draw Physics Hitboxes ---
		me::physics::draw_debug(me::get_registry());

		EndMode3D();
		m_ViewportPanel.end_render();
	}

	void EditorApp::poll_shortcuts() {
		bool ctrl = ImGui::GetIO().KeyCtrl;
		bool shift = ImGui::GetIO().KeyShift;
		bool wantText = ImGui::GetIO().WantTextInput;
		me::entity::entity_id selected = m_HierarchyPanel.get_selected_entity();

		// Play / Stop toggle (Ctrl + P) — the ONLY editor shortcut allowed during
		// Play. Everything below either edits the scene or competes for keys the
		// running game wants (WASD overlaps the W/S gizmo switches, Delete, etc.),
		// so while playing the game owns the keyboard and we bail right after
		// handling stop. A shipped/exported game has no editor shortcuts at all.
		// `false`: no key repeat. Held past ImGui's repeat delay (0.275 s), a
		// toggle like this fired twice — Play started and stopped at once.
		if (!wantText && !m_IsFlying && ctrl && ImGui::IsKeyPressed(ImGuiKey_P, false)) {
			if (m_SceneState == SceneState::Edit) {
				on_play();
				me::set_paused(false);
			} else if (m_SceneState == SceneState::Render) {
				exit_render_mode(); // on_stop() would restore a Play snapshot that doesn't exist
			} else {
				on_stop();
			}
			return;
		}
		if (m_SceneState == SceneState::Play) return;

		// Global shortcuts — always fire (unless typing in a text box or flying,
		// where Ctrl/Shift are the camera speed modifiers and S flies backward).
		if (!wantText && !m_IsFlying) {

			// Save Scene (Ctrl + S) / Save Scene As (Ctrl + Shift + S)
			// (No key repeat for these either: a held Ctrl+S saved again and again.)
			if (ctrl && shift && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
				open_save_as_modal();
			} else if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
				if (save_scene()) me::logger::info("Saved scene in " + m_CurrentScenePath);
			}

			// New Scene (Ctrl + N)
			if (ctrl && ImGui::IsKeyPressed(ImGuiKey_N, false)) {
				request_new_scene();
			}

			// Undo (Ctrl + Z) / Redo (Ctrl + Shift + Z or Ctrl + Y)
			if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Z)) {
				if (shift) m_CommandHistory.Redo();
				else       m_CommandHistory.Undo();
			}
			if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Y)) {
				m_CommandHistory.Redo();
			}
		}

		// Entity shortcuts — only when not flying and not typing
		if (!m_IsFlying && !wantText) {

			// 4. Escape to deselect, Ctrl + A to select everything
			if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				m_HierarchyPanel.set_selected_entity(me::entity::null);
			}
			if (ctrl && ImGui::IsKeyPressed(ImGuiKey_A)) {
				m_HierarchyPanel.select_all();
			}

			// 5. Delete the selected entities (undoable)
			if (selected != me::entity::null && ImGui::IsKeyPressed(ImGuiKey_Delete)) {
				delete_selected_entity();
			}

			// 6. Duplicate them (Ctrl + D, undoable)
			if (selected != me::entity::null && ctrl && ImGui::IsKeyPressed(ImGuiKey_D)) {
				duplicate_selected_entity();
			}

			// 7. Rename selected entity (F2)
			if (selected != me::entity::null && ImGui::IsKeyPressed(ImGuiKey_F2)) {
				m_HierarchyPanel.begin_rename(selected);
			}

			if (selected != me::entity::null && ImGui::IsKeyPressed(ImGuiKey_F)) {
				auto* transform = me::get_registry().try_get_component<me::components::TransformComponent>(selected);
				if (transform) {
					Vector3 wp = transform->world_position();
					m_OrbitTarget = { wp.x, wp.y, wp.z };
					m_EditorCamera.target = { wp.x, wp.y, wp.z };
					float distance = 10.0f;
					m_EditorCameraTransform.position.x = wp.x - std::sin(m_EditorCameraTransform.rotation.y * (PI / 180.0f)) * distance;
					m_EditorCameraTransform.position.y = wp.y + 5.0f;
					m_EditorCameraTransform.position.z = wp.z - std::cos(m_EditorCameraTransform.rotation.y * (PI / 180.0f)) * distance;
					m_EditorCameraTransform.rotation.x = -25.0f;
				}
			}
		}

		// Viewport-focused shortcuts
		//if (m_ViewportPanel.is_focused() && !m_IsFlying && !wantText) {
		// (!ctrl keeps Ctrl+S / Ctrl+Shift+S from also switching the gizmo)
		if (!m_IsFlying && !wantText && !ctrl) {

			// 8. Gizmo tool switching (Q / W / R / S)
			if (ImGui::IsKeyPressed(ImGuiKey_Q)) m_GizmoType = -1;
			if (ImGui::IsKeyPressed(ImGuiKey_W)) m_GizmoType = ImGuizmo::TRANSLATE;
			if (ImGui::IsKeyPressed(ImGuiKey_R)) m_GizmoType = ImGuizmo::ROTATE;
			if (ImGui::IsKeyPressed(ImGuiKey_S)) m_GizmoType = ImGuizmo::SCALE;
		}
	}

	// Both act on the whole selection through the command history (one undo
	// step each), shared by the shortcuts, the Edit menu and the Hierarchy's
	// context menu.
	void EditorApp::delete_selected_entity() {
		m_HierarchyPanel.delete_selection(m_CommandHistory);
	}

	void EditorApp::duplicate_selected_entity() {
		m_HierarchyPanel.duplicate_selection(m_CommandHistory);
	}

	// ====================================================================
	// PROJECT & SCENE LOGIC
	// ====================================================================

	void EditorApp::create_project(const std::filesystem::path& path) {
		// The hub offers the same folder for the next new project.
		m_LastProjectLocation = path.parent_path().generic_string();
		m_HubPanel.set_project_location(m_LastProjectLocation);

		me::vfs::mount("game", (path / "assets").string());
		me::fs::create_directory("game://scenes");
		me::fs::create_directory("game://scripts");
		me::fs::create_directory("game://models");
		me::fs::create_directory("game://textures");
		me::fs::create_directory("game://audio");

		// Seed the new project with the shipped demo (scene + model + script +
		// sound + a sample animation), so the first thing a user sees shows both
		// halves of the engine: press Play and SPACE makes the cube jump; press
		// Render and the same scene path-traces with glass, a mirror and glow.
		std::error_code ec;
		std::filesystem::path demo_dir = std::filesystem::path(GetApplicationDirectory()) / "assets" / "demo";
		if (std::filesystem::exists(demo_dir)) {
			std::filesystem::copy(demo_dir, path / "assets",
				std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing, ec);
			if (ec) me::logger::warn("Could not seed the demo project: " + ec.message());
		}

		load_project(path);
	}

	void EditorApp::load_project(const std::filesystem::path& path) {
		// Guard every entry point (hub, recents, future CLI): loading a project
		// folder that doesn't exist would crash the content browser's iterator.
		if (!std::filesystem::exists(path)) {
			me::logger::error("Project folder not found: " + path.generic_string());
			return;
		}

		m_HubPanel.unload_background(); // leaving the hub — free its texture
		add_recent_project(path.generic_string());

		m_ProjectPath = path;
		m_IsProjectLoaded = true;
		me::vfs::mount("game", (m_ProjectPath / "assets").string());

		m_HierarchyPanel.set_context(&me::get_registry());
		m_BrowserPanel.set_project_path(path);

		// Reopen the scene last edited in this project (see resolve_startup_scene).
		// If the project has no scenes at all, start an untitled one — Ctrl+S then
		// prompts for a name. Nothing here creates or assumes a "main.json".
		std::string startup_scene = resolve_startup_scene(path);
		if (!startup_scene.empty()) {
			m_CurrentScenePath = startup_scene;
			me::scene_manager::load(startup_scene); // SceneLoadedEvent does the bookkeeping
		} else {
			new_scene();
			m_CurrentScenePath.clear(); // untitled until the first Save As
		}

		m_CommandHistory.Clear();
		m_SceneDirty = false;
	}

	std::string EditorApp::resolve_startup_scene(const std::filesystem::path& path) {
		// 1. The scene last edited in this project, if it still exists on disk.
		if (auto it = m_LastScenes.find(path.generic_string()); it != m_LastScenes.end()) {
			if (me::fs::exists(it->second)) return it->second;
		}

		// 2. Otherwise the first real scene in the project's scenes folder
		//    (alphabetical; skip the play scratch file and ".anim.json" sidecars).
		std::filesystem::path scenes_dir = path / "assets" / "scenes";
		std::vector<std::string> names;
		if (std::filesystem::exists(scenes_dir)) {
			for (const auto& entry : std::filesystem::directory_iterator(scenes_dir)) {
				if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
				std::string fname = entry.path().filename().string();
				if (fname == ".temp_play.json") continue;
				if (fname.size() >= 10 && fname.compare(fname.size() - 10, 10, ".anim.json") == 0) continue;
				names.push_back(fname);
			}
		}
		std::sort(names.begin(), names.end());
		if (!names.empty()) return "game://scenes/" + names.front();

		// 3. No scenes — the caller starts a fresh untitled scene.
		return "";
	}

	void EditorApp::remember_last_scene() {
		if (m_ProjectPath.empty() || m_CurrentScenePath.empty()) return;
		if (m_CurrentScenePath.find(".temp_play.json") != std::string::npos) return;
		m_LastScenes[m_ProjectPath.generic_string()] = m_CurrentScenePath;
		save_engine_config();
	}

	void EditorApp::new_scene() {
		me::scene_manager::clear();
		m_HierarchyPanel.set_selected_entity(me::entity::null);
		// The history references entities from the old scene — they're gone now.
		m_CommandHistory.Clear();
		m_SceneDirty = true; // unsaved until the first Ctrl+S

		// Create a Directional Light Source (The Sun)
		auto sun = me::get_registry().create_entity();
		sun.add_component(me::components::TagComponent{ "Directional Light" });
		sun.add_component(me::components::TransformComponent{
			{0.0f, 20.0f, 0.0f},   // Position
			{35.0f, 135.0f, 0.0f}, // Rotation: pitch > 0 aims down; lights the default view from the front-left
			{1.0f, 1.0f, 1.0f}     // Scale
			});
		sun.add_component(me::components::DirectionalLightComponent{ me::Color::white, 1.0f });

		// Create a simple Cube
		auto cube = me::get_registry().create_entity();
		cube.add_component(me::components::TagComponent{ "Cube" });
		cube.add_component(me::components::TransformComponent{ {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f} });
		cube.add_component(me::components::Shape3DComponent{ me::components::Shape3DComponent::Cube, me::Color::white });

		// Grid of colorfull balls
		//for (int x = 0; x < 10; ++x) {
		//	for (int y = 0; y < 10; ++y) {
		//		for (int z = 0; z < 10; ++z) {
		//			auto e = me::get_registry().create_entity();

		//			me::components::TransformComponent t;
		//			t.position = { x * 2.5f - 10.0f, y * 2.5f, z * 2.5f - 10.0f };
		//			t.scale = { 1.0f, 1.0f, 1.0f };
		//			t.is_dirty = true;
		//			me::get_registry().add_component(e, t);

		//			me::components::Shape3DComponent s;
		//			s.type = me::components::Shape3DComponent::Sphere;
		//			s.color = me::Color{ (unsigned char)(x * 25), (unsigned char)(y * 25), (unsigned char)(z * 25), 255 };
		//			me::get_registry().add_component(e, s);
		//		}
		//	}
		//}
	}

	bool EditorApp::save_scene() {
		// An untitled scene (e.g. a fresh project with no scenes) has no path yet —
		// route Save to Save As so the user names the file instead of failing.
		if (m_CurrentScenePath.empty()) { open_save_as_modal(); return false; }
		// A failed write leaves the scene dirty; its error shows as a notice.
		if (!me::scene_manager::save(m_CurrentScenePath)) return false;
		save_animation_sidecar();
		m_SceneDirty = false;
		ui::toast(ui::ToastKind::Success, "Saved " + m_CurrentScenePath.substr(m_CurrentScenePath.find_last_of('/') + 1));
		return true;
	}


	void EditorApp::open_save_as_modal() {
		m_ShowSaveAsModal = true;
		// Seed the name field with the current scene's filename (minus extension).
		std::string name = m_CurrentScenePath;
		if (auto pos = name.find_last_of('/'); pos != std::string::npos) name = name.substr(pos + 1);
		if (auto pos = name.rfind(".json"); pos != std::string::npos) name = name.substr(0, pos);
		if (name.empty()) name = "my_new_scene";
		snprintf(m_NewSceneInput, sizeof(m_NewSceneInput), "%s", name.c_str());
	}

	// Edit and Render each keep their own dock layout; crossing between them
	// stashes the layout being left IN MEMORY (the session keeps your
	// arrangement, but disk only changes via Save Layout) and brings in the
	// other mode's layout: session stash first, then the user's saved file,
	// then the default shipped in assets/layouts/.
	void EditorApp::switch_mode_layout(SceneState from, SceneState to) {
		if (!m_AutoModeLayouts) return;
		bool from_render = (from == SceneState::Render);
		bool to_render = (to == SceneState::Render);
		if (from_render == to_render) return; // same layout family — nothing to swap

		size_t len = 0;
		const char* ini = ImGui::SaveIniSettingsToMemory(&len);
		(from_render ? m_LayoutMemRender : m_LayoutMemEdit).assign(ini, len);

		std::string& stash = to_render ? m_LayoutMemRender : m_LayoutMemEdit;
		if (!stash.empty()) {
			m_PendingLayoutLoadMem = stash;
			return;
		}

		const char* user_file = to_render ? "root://layout_render.ini" : "root://layout_edit.ini";
		const char* shipped = to_render ? "root://assets/layouts/layout_render.ini" : "root://assets/layouts/layout_edit.ini";
		m_PendingLayoutLoad = std::filesystem::exists(me::vfs::resolve(user_file)) ? user_file : shipped;
	}

	void EditorApp::save_current_layout() {
		m_PendingLayoutSave = (m_SceneState == SceneState::Render)
			? "root://layout_render.ini" : "root://layout_edit.ini";
	}

	void EditorApp::reset_layout_to_default() {
		bool render = (m_SceneState == SceneState::Render);
		(render ? m_LayoutMemRender : m_LayoutMemEdit).clear(); // drop the session stash
		m_PendingLayoutLoad = render
			? "root://assets/layouts/layout_render.ini" : "root://assets/layouts/layout_edit.ini";
	}

	// Exports the current arrangement as the app's shipped default (used by
	// fresh installs that have no saved layout yet). Written into the runtime
	// assets folder; copy assets/layouts/ back into editor/assets/ in the repo
	// to make it part of the source tree.
	void EditorApp::save_layout_as_default() {
		std::filesystem::path dir = me::vfs::resolve("root://assets/layouts");
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);

		bool render = (m_SceneState == SceneState::Render);
		std::filesystem::path file = dir / (render ? "layout_render.ini" : "layout_edit.ini");
		ImGui::SaveIniSettingsToDisk(file.string().c_str());

		// Ship the panel-visibility defaults along with the dock layout.
		nlohmann::json pj;
		auto write_panels = [](const PanelSet& p) {
			return nlohmann::json{
				{"hierarchy", p.hierarchy}, {"inspector", p.inspector},
				{"browser", p.browser}, {"console", p.console},
				{"animation", p.animation}, {"raytracer_settings", p.raytracer_settings},
				{"path_inspector", p.path_inspector}
			};
			};
		pj["panels_edit"] = write_panels(m_PanelsEdit);
		pj["panels_render"] = write_panels(m_PanelsRender);
		std::ofstream ofs(dir / "default_panels.json");
		if (ofs) ofs << pj.dump(4);

		me::logger::info("Saved shipped default (" + std::string(render ? "Render" : "Edit") + ") to: " + file.string());
		me::logger::info("To ship it with the app, copy assets/layouts/ into editor/assets/ in the repo.");
		ui::toast(ui::ToastKind::Success, std::string("Saved as the default ") + (render ? "Render" : "Edit") + " layout");
	}

	void EditorApp::apply_frame_pacing() {
		if (m_SceneState == SceneState::Render && !m_RenderIdle) {
			me::set_target_fps(0); // uncapped — accumulate samples as fast as possible
		} else {
			int refresh = GetMonitorRefreshRate(GetCurrentMonitor());
			me::set_target_fps(refresh > 0 ? refresh : 60);
			// me::set_target_fps(0); // Uncapped edit mode: enable only to measure raw viewport FPS (stress tests)
		}
	}

	// Render mode runs uncapped while samples accumulate. Once the preview has
	// all of them the path tracer rests, and the editor drops back to the
	// monitor's rate instead of redrawing an unchanged image as fast as it can.
	// Any change that restarts the accumulation (a camera move, an edit) lifts
	// the cap again on the next frame.
	void EditorApp::update_render_pacing() {
		const bool idle = m_SceneState == SceneState::Render && !m_IsExporting &&
			m_Raytracer.accumulate && m_Raytracer.get_sample_count() >= m_Raytracer.preview_samples;
		if (idle == m_RenderIdle) return;
		m_RenderIdle = idle;
		apply_frame_pacing();
	}

	void EditorApp::open_scene(const std::string& vfs_path) {
		// Leave play/render mode first — swapping the scene mid-simulation would
		// mix the old simulation state into the new scene.
		if (m_SceneState == SceneState::Play) {
			on_stop();
		} else if (m_SceneState == SceneState::Render) {
			exit_render_mode();
		}
		me::scene_manager::load(vfs_path); // SceneLoadedEvent does the bookkeeping
		me::logger::info("Opened scene: " + vfs_path);
	}

	void EditorApp::request_exit() {
		if (m_SceneDirty) {
			m_PendingAction = PendingAction::Exit;
			m_ShowUnsavedModal = true;
		} else {
			me::close_application();
		}
	}

	void EditorApp::request_new_scene() {
		if (m_SceneDirty) {
			m_PendingAction = PendingAction::NewScene;
			m_ShowUnsavedModal = true;
		} else {
			m_ShowNewSceneModal = true;
			snprintf(m_NewSceneInput, sizeof(m_NewSceneInput), "%s", "my_new_scene");
		}
	}

	void EditorApp::request_open_scene(const std::string& vfs_path) {
		if (m_SceneDirty) {
			m_PendingAction = PendingAction::OpenScene;
			m_PendingScenePath = vfs_path;
			m_ShowUnsavedModal = true;
		} else {
			open_scene(vfs_path);
		}
	}

	void EditorApp::perform_pending_action() {
		PendingAction action = m_PendingAction;
		m_PendingAction = PendingAction::None;

		switch (action) {
		case PendingAction::Exit:
			me::close_application();
			break;
		case PendingAction::NewScene:
			m_ShowNewSceneModal = true;
			snprintf(m_NewSceneInput, sizeof(m_NewSceneInput), "%s", "my_new_scene");
			break;
		case PendingAction::OpenScene:
			open_scene(m_PendingScenePath);
			break;
		default:
			break;
		}
	}

	// "<scene>[*] - <project> - Mini Engine" in the OS window title, like most
	// editors; the star marks unsaved changes.
	void EditorApp::update_window_title() {
		std::string title = "Mini Engine";
		if (m_IsProjectLoaded) {
			std::string scene = m_CurrentScenePath.empty() ? "Untitled" : m_CurrentScenePath;
			if (auto pos = scene.find_last_of('/'); pos != std::string::npos) scene = scene.substr(pos + 1);
			if (m_SceneDirty) scene += " *";
			title = scene + "  -  " + m_ProjectPath.filename().string() + "  -  Mini Engine";
			if (m_SceneState == SceneState::Play)        title += "  [Playing]";
			else if (m_SceneState == SceneState::Render) title += "  [Rendering]";
		}
		if (title != m_LastWindowTitle) {
			SetWindowTitle(title.c_str());
			m_LastWindowTitle = title;
		}
	}

	// Mirrors on_render's play-camera pick: an active CameraComponent that also
	// has a Transform can drive the play view. When none exists, on_render falls
	// back to the editor fly-cam, so we keep that camera drivable during Play.
	bool EditorApp::has_active_scene_camera() {
		auto& reg = me::get_registry();
		for (auto [e, cam] : reg.view<me::components::CameraComponent>()) {
			if (cam.active && reg.try_get_component<me::components::TransformComponent>(e))
				return true;
		}
		return false;
	}

	void EditorApp::on_play() {
		m_SceneState = SceneState::Play;
		me::logger::info("Mode set to: PLAYING");
		me::scene_manager::save("game://scenes/.temp_play.json");

		// Start the physics simulation and load the bodies
		me::physics::on_play(me::get_registry());

		// RT Play: bring the path tracer up at the viewport resolution (scaled),
		// exactly like entering Render mode does.
		if (m_RaytracePlayMode) {
			float raw_w = m_ViewportPanel.get_bounds().x;
			float raw_h = m_ViewportPanel.get_bounds().y;
			if (raw_w <= 0 || raw_h <= 0) { raw_w = 1280.0f; raw_h = 720.0f; }
			int w = std::max(1, (int)(raw_w * m_Raytracer.resolution_scale));
			int h = std::max(1, (int)(raw_h * m_Raytracer.resolution_scale));
			m_Raytracer.on_start(w, h);
		}

		// Play starts UNfocused: the game receives no input and the cursor stays
		// free, so you can tweak panels first. Click the viewport to engage.
		m_PlaytestFocused = false;
		m_IsFlying = false; // never carry an editor fly-grab into play
		me::input::set_input_gate(false);

		me::set_playing(true);
		me::get_event_bus().publish<me::events::PlayStateChangedEvent>(true);
	}

	void EditorApp::on_stop() {
		SceneState prev = m_SceneState;
		m_SceneState = SceneState::Edit;
		apply_frame_pacing();
		switch_mode_layout(prev, SceneState::Edit); // no-op when stopping Play
		me::logger::info("Mode set to: EDIT");
		me::set_playing(false);
		me::get_event_bus().publish<me::events::PlayStateChangedEvent>(false);

		// Returning to the editor: re-open the input gate (edit-mode camera fly
		// needs it) and release the cursor a game script may have locked.
		m_PlaytestFocused = false;
		me::input::set_input_gate(true);
		me::input::unlock_cursor();

		// Destroy all live physics bodies
		me::physics::on_stop();

		// RT Play owned the raytracer for the session — free the VRAM/buffers.
		if (m_RaytracePlayMode) m_Raytracer.on_stop();

		// ==========================================
		// SILENCE ALL ACTIVE AUDIO
		// ==========================================
		auto& registry = me::get_registry();

		// Stop any looping music streams
		for (auto [e, music] : registry.view<me::components::BackgroundMusicComponent>()) {
			(void)e;
			me::audio::stop_music(music.stream);
		}

		// Stop any long-playing sound effects
		for (auto [e, sfx] : registry.view<me::components::AudioSourceComponent>()) {
			(void)e;
			me::audio::stop(sfx.clip);
		}

		me::scene_manager::load("game://scenes/.temp_play.json");
		me::fs::remove("game://scenes/.temp_play.json");

		// Reloading the scene re-creates every entity under new ids, so the
		// pre-play history would act on dead entities — drop it.
		m_CommandHistory.Clear();
	}

	// Packaging, Godot-style: the runtime executable was compiled when the
	// engine was built; exporting only copies files. Output layout:
	//   <out>/<Name>.exe        the renamed game runtime
	//   <out>/game_config.json  window settings + boot scene
	//   <out>/assets/shaders/   engine runtime shaders   (game mounts engine://)
	//   <out>/data/             this project's content   (game mounts game://)
	void EditorApp::export_game() {
		namespace fs = std::filesystem;
		std::error_code ec;

		fs::path exe_dir = GetApplicationDirectory();
#ifdef _WIN32
		fs::path runtime = exe_dir / "game.exe";
#else
		fs::path runtime = exe_dir / "game";
#endif
		if (!fs::exists(runtime)) {
			me::logger::error("Game runtime not found next to the editor (" + runtime.string() + ").");
			me::logger::error("Packaged install: restore the missing file. Source build: build the 'game' target.");
			return;
		}

		// A raytraced export needs a runtime that knows the renderer exists. The
		// runtime embeds a capability marker string; a game.exe from an older
		// build lacks it and would silently render raster — refuse instead.
		if (m_ExportGameRaytraced) {
			std::ifstream rt_check(runtime, std::ios::binary);
			std::string runtime_bytes((std::istreambuf_iterator<char>(rt_check)), std::istreambuf_iterator<char>());
			if (runtime_bytes.find("me-runtime-cap:raytraced;") == std::string::npos) {
				me::logger::error("Export aborted: the game runtime next to the editor is from an older build "
					"without the raytraced renderer - the exported game would silently fall back to raster.");
				me::logger::error("Rebuild the 'game' target with the same build as the editor, then export again. (" + runtime.string() + ")");
				return;
			}
		}

		std::string name = m_ExportGameName[0] ? std::string(m_ExportGameName) : "game";
		fs::path out = m_ExportGameDir;
		fs::create_directories(out, ec);
		if (!fs::exists(out)) {
			me::logger::error("Could not create the export folder: " + out.string());
			return;
		}

		// 1. The runtime, renamed to the game.
#ifdef _WIN32
		fs::path game_exe = out / (name + ".exe");
#else
		fs::path game_exe = out / name;
#endif
		fs::copy_file(runtime, game_exe, fs::copy_options::overwrite_existing, ec);
		if (ec) {
			me::logger::error("Export failed copying the runtime: " + ec.message());
			return;
		}

		// 2. Engine runtime shaders.
		fs::create_directories(out / "assets" / "shaders", ec);
		fs::copy(exe_dir / "assets" / "shaders", out / "assets" / "shaders",
			fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
		if (ec) me::logger::warn("Export: copying engine shaders reported: " + ec.message());

		// 3. The project's content. Start clean so deleted assets don't linger.
		fs::remove_all(out / "data", ec);
		ec.clear();
		fs::copy(m_ProjectPath / "assets", out / "data",
			fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
		if (ec) {
			me::logger::error("Export failed copying project assets: " + ec.message());
			return;
		}
		fs::remove(out / "data" / "scenes" / ".temp_play.json", ec); // editor-only scratch

		// 4. The game's boot config.
		nlohmann::json j;
		j["name"] = name;
		j["main_scene"] = m_ExportGameScene.empty() ? m_CurrentScenePath : m_ExportGameScene;
		j["width"] = std::max(320, m_ExportGameW);
		j["height"] = std::max(240, m_ExportGameH);
		j["vsync"] = m_ExportGameVsync;
		j["renderer"] = m_ExportGameRaytraced ? "raytraced" : "raster";
		if (m_ExportGameRaytraced) {
			// Snapshot of the Raytracer Settings the game will boot with.
			nlohmann::json rt;
			rt["resolution_scale"] = m_Raytracer.resolution_scale;
			rt["samples_per_frame"] = m_Raytracer.play_samples_per_frame;
			rt["bounces"] = m_Raytracer.max_bounces;
			rt["lock_noise_pattern"] = m_Raytracer.lock_noise_pattern;
			rt["exposure"] = m_Raytracer.exposure;
			rt["firefly_clamp"] = m_Raytracer.firefly_clamp;
			rt["ambient_strength"] = m_Raytracer.ambient_strength;
			rt["sky_horizon"] = { m_Raytracer.sky_horizon_color.x, m_Raytracer.sky_horizon_color.y, m_Raytracer.sky_horizon_color.z };
			rt["sky_zenith"] = { m_Raytracer.sky_zenith_color.x, m_Raytracer.sky_zenith_color.y, m_Raytracer.sky_zenith_color.z };
			rt["sky_intensity"] = m_Raytracer.sky_intensity;
			// Feature toggles — the game ships with exactly the look you set here.
			rt["soft_shadows"] = m_Raytracer.enable_soft_shadows;
			rt["reflections"] = m_Raytracer.enable_reflections;
			rt["refraction"] = m_Raytracer.enable_refraction;
			rt["indirect"] = m_Raytracer.enable_indirect;
			j["rt"] = rt;
		}
		std::ofstream ofs(out / "game_config.json");
		if (!ofs || !(ofs << j.dump(4))) {
			me::logger::error("Export failed writing game_config.json in: " + out.string());
			return;
		}

		me::logger::info("Game exported to: " + out.string());
		ui::toast(ui::ToastKind::Success, "Exported " + name + " to " + out.string());
		editor::utils::open_folder_dialog(out.string());
	}

	void EditorApp::load_engine_config() {
		// First run (no per-user config yet): adopt the shipped panel-visibility
		// defaults so a fresh install matches the author's setup.
		if (!std::filesystem::exists("engine_config.json")) {
			std::ifstream dfs("assets/layouts/default_panels.json");
			if (dfs.is_open()) {
				try {
					nlohmann::json dj;
					dfs >> dj;
					auto read_defaults = [](PanelSet& p, const nlohmann::json& pj) {
						p.hierarchy = pj.value("hierarchy", p.hierarchy);
						p.inspector = pj.value("inspector", p.inspector);
						p.browser = pj.value("browser", p.browser);
						p.console = pj.value("console", p.console);
						p.animation = pj.value("animation", p.animation);
						p.raytracer_settings = pj.value("raytracer_settings", p.raytracer_settings);
						p.path_inspector = pj.value("path_inspector", p.path_inspector);
						};
					if (dj.contains("panels_edit"))   read_defaults(m_PanelsEdit, dj["panels_edit"]);
					if (dj.contains("panels_render")) read_defaults(m_PanelsRender, dj["panels_render"]);
				} catch (...) {}
			}
		}

		std::ifstream ifs("engine_config.json");
		if (ifs.is_open()) {
			nlohmann::json j;
			try {
				ifs >> j;
				if (j.contains("recent_projects")) {
					for (const auto& path : j["recent_projects"]) m_RecentProjects.push_back(path.get<std::string>());
					m_HubPanel.set_recent_projects(m_RecentProjects); // Pass to hub!
				}
				if (j.contains("last_scenes")) {
					for (auto& [project, scene] : j["last_scenes"].items())
						m_LastScenes[project] = scene.get<std::string>();
				}
				if (j.contains("ui_scale")) ui::set_ui_scale(j["ui_scale"].get<float>());
				if (j.contains("last_project_location")) m_LastProjectLocation = j["last_project_location"].get<std::string>();
				if (j.contains("auto_mode_layouts")) m_AutoModeLayouts = j["auto_mode_layouts"].get<bool>();

				auto read_panels = [](PanelSet& p, const nlohmann::json& pj) {
					p.hierarchy = pj.value("hierarchy", p.hierarchy);
					p.inspector = pj.value("inspector", p.inspector);
					p.browser = pj.value("browser", p.browser);
					p.console = pj.value("console", p.console);
					p.animation = pj.value("animation", p.animation);
					p.raytracer_settings = pj.value("raytracer_settings", p.raytracer_settings);
					p.path_inspector = pj.value("path_inspector", p.path_inspector);
					};
				if (j.contains("panels_edit"))   read_panels(m_PanelsEdit, j["panels_edit"]);
				if (j.contains("panels_render")) read_panels(m_PanelsRender, j["panels_render"]);
			} catch (...) {}
		}

		// New projects go where the last one was created, else next to the
		// most recent project.
		if (!m_LastProjectLocation.empty())
			m_HubPanel.set_project_location(m_LastProjectLocation);
		else if (!m_RecentProjects.empty())
			m_HubPanel.set_project_location(std::filesystem::path(m_RecentProjects.front()).parent_path().generic_string());
	}

	void EditorApp::save_engine_config() {
		nlohmann::json j;
		j["recent_projects"] = m_RecentProjects;
		j["last_scenes"] = m_LastScenes;
		j["ui_scale"] = ui::ui_scale();
		if (!m_LastProjectLocation.empty()) j["last_project_location"] = m_LastProjectLocation;
		j["auto_mode_layouts"] = m_AutoModeLayouts;

		auto write_panels = [](const PanelSet& p) {
			return nlohmann::json{
				{"hierarchy", p.hierarchy}, {"inspector", p.inspector},
				{"browser", p.browser}, {"console", p.console},
				{"animation", p.animation}, {"raytracer_settings", p.raytracer_settings},
				{"path_inspector", p.path_inspector}
			};
			};
		j["panels_edit"] = write_panels(m_PanelsEdit);
		j["panels_render"] = write_panels(m_PanelsRender);
		std::ofstream ofs("engine_config.json");
		ofs << j.dump(4);
	}

	void EditorApp::add_recent_project(const std::string& path) {
		auto it = std::remove(m_RecentProjects.begin(), m_RecentProjects.end(), path);
		m_RecentProjects.erase(it, m_RecentProjects.end());
		m_RecentProjects.insert(m_RecentProjects.begin(), path);
		if (m_RecentProjects.size() > 10) m_RecentProjects.pop_back();
		m_HubPanel.set_recent_projects(m_RecentProjects); // Update hub!
		save_engine_config();
	}

	// ====================================================================
	// UI DRAW HELPERS
	// ====================================================================

	void EditorApp::draw_menu_bar() {
		if (ImGui::BeginMainMenuBar()) {

			// --- File Menu ---
			if (ImGui::BeginMenu("File")) {
				if (ImGui::MenuItemEx("New Scene", ICON_FA_FILE, "Ctrl+N")) request_new_scene();

				// Open Scene: every .json in the project's scenes folder.
				if (ImGui::BeginMenuEx("Open Scene", ICON_FA_FOLDER_OPEN)) {
					bool any = false;
					std::filesystem::path scenes_dir = m_ProjectPath / "assets" / "scenes";
					if (std::filesystem::exists(scenes_dir)) {
						for (const auto& entry : std::filesystem::directory_iterator(scenes_dir)) {
							if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
							std::string fname = entry.path().filename().string();
							if (fname == ".temp_play.json") continue;
							any = true;
							std::string vfs_path = "game://scenes/" + fname;
							bool is_current = (vfs_path == m_CurrentScenePath);
							if (ImGui::MenuItemEx(fname.c_str(), ICON_FA_MOUNTAIN_SUN, nullptr, is_current)) {
								request_open_scene(vfs_path);
							}
						}
					}
					if (!any) ImGui::TextDisabled("(no scenes found)");
					ImGui::EndMenu();
				}

				if (ImGui::MenuItemEx("Save Scene", ICON_FA_FLOPPY_DISK, "Ctrl+S")) save_scene();
				if (ImGui::MenuItemEx("Save Scene As...", ICON_FA_FILE_PEN, "Ctrl+Shift+S")) open_save_as_modal();

				ImGui::Separator();
				if (ImGui::MenuItemEx("Export Game...", ICON_FA_FILE_EXPORT)) {
					m_ShowExportGameModal = true;
					snprintf(m_ExportGameName, sizeof(m_ExportGameName), "%s", m_ProjectPath.filename().string().c_str());
					snprintf(m_ExportGameDir, sizeof(m_ExportGameDir), "%s", (m_ProjectPath / "export").string().c_str());
					// Default the game's boot scene to the one currently open; the
					// export modal lets the user pick a different one.
					m_ExportGameScene = m_CurrentScenePath;
				}

				ImGui::Separator();
				if (ImGui::MenuItemEx("Exit", ICON_FA_RIGHT_FROM_BRACKET)) request_exit();
				ImGui::EndMenu();
			}

			// --- Edit Menu ---
			if (ImGui::BeginMenu("Edit")) {
				if (ImGui::MenuItemEx("Undo", ICON_FA_ROTATE_LEFT, "Ctrl+Z", false, m_CommandHistory.CanUndo())) m_CommandHistory.Undo();
				if (ImGui::MenuItemEx("Redo", ICON_FA_ROTATE_RIGHT, "Ctrl+Y", false, m_CommandHistory.CanRedo())) m_CommandHistory.Redo();
				ImGui::Separator();
				bool has_selection = m_HierarchyPanel.get_selected_entity().is_valid();
				if (ImGui::MenuItemEx("Select All", ICON_FA_OBJECT_GROUP, "Ctrl+A")) m_HierarchyPanel.select_all();
				if (ImGui::MenuItemEx("Duplicate", ICON_FA_CLONE, "Ctrl+D", false, has_selection)) duplicate_selected_entity();
				if (ImGui::MenuItemEx("Delete", ICON_FA_TRASH_CAN, "Del", false, has_selection)) delete_selected_entity();
				ImGui::EndMenu();
			}

			// --- Layout Menu ---
			if (ImGui::BeginMenu("Layout")) {

				// Explicit-save model: arrange freely, then save. The saved
				// layout is what comes back on the next start; unsaved changes
				// last only for this session.
				bool render_mode = (m_SceneState == SceneState::Render);
				if (ImGui::MenuItemEx(render_mode ? "Save Layout (Render)" : "Save Layout (Edit)", ICON_FA_FLOPPY_DISK)) {
					save_current_layout();
				}
				if (ImGui::MenuItemEx("Reset Layout to Default", ICON_FA_ROTATE_LEFT)) {
					reset_layout_to_default();
				}

				ImGui::Separator();
				// Edit and Render each remember their own panel arrangement and
				// swap automatically when switching modes (Play shares Edit's).
				if (ImGui::MenuItemEx("Per-Mode Layouts (Auto)", ICON_FA_TABLE_COLUMNS, nullptr, m_AutoModeLayouts)) {
					m_AutoModeLayouts = !m_AutoModeLayouts;
					save_engine_config();
				}

				ImGui::Separator();
				// Exports the current arrangement (+ panel visibility) as the
				// default a fresh install starts with.
				if (ImGui::MenuItem("Save As Shipped Default")) {
					save_layout_as_default();
				}

				ImGui::Separator();
				ImGui::TextDisabled("UI Scale");
				ImGui::Separator();

				float current_scale = ui::ui_scale();
				float scales[] = { 0.75f, 1.0f, 1.25f, 1.5f, 2.0f };
				const char* scale_labels[] = { "75%", "100% (Default)", "125%", "150%", "200%" };

				for (int i = 0; i < 5; ++i) {
					if (ImGui::MenuItem(scale_labels[i], "", current_scale == scales[i])) {
						ui::set_ui_scale(scales[i]);
						save_engine_config();
					}
				}

				ImGui::EndMenu();
			}

			// --- View Menu ---
			if (ImGui::BeginMenu("View")) {

				// Lighting Toggle Checkbox
				bool lighting = me::render::is_lighting_enabled();
				if (ImGui::MenuItemEx("Lit Mode (Lighting)", ICON_FA_LIGHTBULB, nullptr, lighting)) {
					me::render::set_lighting_enabled(!lighting);
				}

				if (ImGui::MenuItemEx("Stats Overlay", ICON_FA_CHART_SIMPLE, nullptr, m_ShowStats)) m_ShowStats = !m_ShowStats;
				if (ImGui::MenuItemEx("Controls", ICON_FA_KEYBOARD, nullptr, m_ShowControlsWindow)) m_ShowControlsWindow = !m_ShowControlsWindow;

				// Per-mode panel visibility — each mode remembers its own set, so
				// Edit can stay a scene-building workspace and Render a film one.
				ImGui::Separator();
				ImGui::TextDisabled(m_SceneState == SceneState::Render ? "Panels (Render mode)" : "Panels (Edit mode)");
				PanelSet& p = active_panels();
				bool changed = false;
				changed |= ImGui::MenuItem("Scene Hierarchy", nullptr, &p.hierarchy);
				changed |= ImGui::MenuItem("Inspector", nullptr, &p.inspector);
				changed |= ImGui::MenuItem("Content Browser", nullptr, &p.browser);
				changed |= ImGui::MenuItem("Console", nullptr, &p.console);
				changed |= ImGui::MenuItem("Animation", nullptr, &p.animation);
				if (m_SceneState == SceneState::Render) {
					changed |= ImGui::MenuItem("Raytracer Settings", nullptr, &p.raytracer_settings);
					changed |= ImGui::MenuItem("Path Inspector", nullptr, &p.path_inspector);
				}
				if (changed) save_engine_config();

				ImGui::EndMenu();
			}

			// --- Help Menu ---
			if (ImGui::BeginMenu("Help")) {
				if (ImGui::MenuItemEx("Controls", ICON_FA_KEYBOARD, nullptr, m_ShowControlsWindow)) m_ShowControlsWindow = !m_ShowControlsWindow;
				ImGui::Separator();
				if (ImGui::MenuItemEx("About Mini Engine", ICON_FA_CIRCLE_INFO)) m_ShowAboutModal = true;
				ImGui::EndMenu();
			}

			ImGui::EndMainMenuBar();
		}
	}

	// ====================================================================
	// MODE SWITCHES
	// ====================================================================

	void EditorApp::enter_render_mode() {
		m_SceneState = SceneState::Render;
		apply_frame_pacing(); // uncap: every frame is a raytrace sample
		switch_mode_layout(SceneState::Edit, SceneState::Render);

		// Size the path tracer to the viewport (with a fallback for the first
		// frames, before the viewport has a size).
		float raw_width = m_ViewportPanel.get_bounds().x;
		float raw_height = m_ViewportPanel.get_bounds().y;
		if (raw_width <= 0 || raw_height <= 0) {
			raw_width = 1280.0f;
			raw_height = 720.0f;
		}
		int scaled_width = std::max(1, (int)(raw_width * m_Raytracer.resolution_scale));
		int scaled_height = std::max(1, (int)(raw_height * m_Raytracer.resolution_scale));

		m_Raytracer.on_start(scaled_width, scaled_height);
		m_Raytracer.reset_accumulation(&me::get_registry());
	}

	void EditorApp::exit_render_mode() {
		m_PathInspectorPanel.clear();
		m_PendingDebugViewFrames = 0;
		m_Raytracer.on_stop();           // free the VRAM and vectors
		m_SceneState = SceneState::Edit;
		apply_frame_pacing();            // re-cap to the monitor refresh
		switch_mode_layout(SceneState::Render, SceneState::Edit);
	}

	// ====================================================================
	// TOOLBAR: transform tools (left), mode controls (center), mode badge
	// (right). A fixed bar under the menu, not a dockable panel.
	// ====================================================================

	void EditorApp::draw_toolbar() {
		using namespace ui;
		const float pad_y = 6.0f;
		const float bar_h = ImGui::GetFrameHeight() + pad_y * 2.0f;

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, pad_y));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, col::chrome);
		const bool open = ImGui::BeginViewportSideBar("##Toolbar", ImGui::GetMainViewport(), ImGuiDir_Up, bar_h,
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(2);

		if (open) {
			const ImGuiStyle& style = ImGui::GetStyle();
			const float frame_h = ImGui::GetFrameHeight();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			const ImVec2 wpos = ImGui::GetWindowPos();
			const ImVec2 wsize = ImGui::GetWindowSize();
			dl->AddLine(ImVec2(wpos.x, wpos.y + wsize.y - 1.0f), ImVec2(wpos.x + wsize.x, wpos.y + wsize.y - 1.0f),
				ImGui::GetColorU32(col::border));

			auto width_of = [&](const char* label) {
				return ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2.0f;
			};
			auto center_group = [&](float group_w) {
				ImGui::SameLine(std::floor((ImGui::GetWindowWidth() - group_w) * 0.5f));
			};

			// --- Transform tools (left) ---
			struct Tool { int type; const char* icon; const char* name; const char* key; };
			static const Tool tools[] = {
				{ -1,                  ICON_FA_ARROW_POINTER,                      "Select",  "Q" },
				{ ImGuizmo::TRANSLATE, ICON_FA_ARROWS_UP_DOWN_LEFT_RIGHT,          "Move",    "W" },
				{ ImGuizmo::ROTATE,    ICON_FA_ROTATE,                             "Rotate",  "R" },
				{ ImGuizmo::SCALE,     ICON_FA_UP_RIGHT_AND_DOWN_LEFT_FROM_CENTER, "Scale",   "S" },
			};
			const bool can_edit = (m_SceneState == SceneState::Edit);
			if (!can_edit) ImGui::BeginDisabled();
			for (int i = 0; i < IM_ARRAYSIZE(tools); ++i) {
				if (i > 0) ImGui::SameLine(0.0f, 2.0f);
				if (icon_button(tools[i].icon, m_GizmoType == tools[i].type)) m_GizmoType = tools[i].type;
				tooltip(tools[i].name, tools[i].key);
			}
			if (!can_edit) ImGui::EndDisabled();

			// --- Mode controls (center) ---
			if (m_SceneState == SceneState::Edit) {
				const char* play_label = m_RaytracePlayMode ? ICON_FA_PLAY "  Play  (path traced)" : ICON_FA_PLAY "  Play";
				const char* render_label = ICON_FA_CAMERA "  Render";
				const float caret_w = frame_h * 0.85f;
				center_group(width_of(play_label) + 1.0f + caret_w + 10.0f + width_of(render_label));

				if (button(play_label, Kind::Success)) {
					on_play();
					me::set_paused(false);
				}
				tooltip(m_RaytracePlayMode ? "Play the scene through the path tracer" : "Play the scene", "Ctrl+P");

				// Play options: which renderer Play uses.
				ImGui::SameLine(0.0f, 1.0f);
				if (arrow_button("##PlayOptions", ImGuiDir_Down, Kind::Success, ImVec2(caret_w, frame_h)))
					ImGui::OpenPopup("##PlayOptionsPopup");
				tooltip("Play options");
				if (ImGui::BeginPopup("##PlayOptionsPopup")) {
					ImGui::TextDisabled("Play renders with");
					if (ImGui::RadioButton("Rasterizer (real-time)", !m_RaytracePlayMode)) m_RaytracePlayMode = false;
					if (ImGui::RadioButton("Path tracer (low resolution)", m_RaytracePlayMode)) m_RaytracePlayMode = true;
					ImGui::Spacing();
					ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 260.0f);
					ImGui::TextDisabled("The path tracer uses the Raytracer Settings' resolution scale; "
						"tune samples per frame there while playing.");
					ImGui::PopTextWrapPos();
					ImGui::EndPopup();
				}

				ImGui::SameLine(0.0f, 10.0f);
				if (button(render_label, Kind::Primary)) enter_render_mode();
				tooltip("Path-trace the scene in the viewport, then export images or animations");

			} else if (m_SceneState == SceneState::Play) {
				const bool is_paused = me::is_paused();
				const char* stop_label = ICON_FA_STOP "  Stop";
				const char* pause_label = is_paused ? ICON_FA_PLAY "  Resume" : ICON_FA_PAUSE "  Pause";
				const float step_w = frame_h + 6.0f;
				center_group(width_of(stop_label) + 6.0f + width_of(pause_label) + 6.0f + step_w);

				if (button(stop_label, Kind::Danger)) on_stop();
				tooltip("Stop and restore the scene", "Ctrl+P");

				ImGui::SameLine(0.0f, 6.0f);
				if (button(pause_label, is_paused ? Kind::Success : Kind::Warning)) {
					me::set_paused(!is_paused);
					me::get_event_bus().publish<me::events::PauseStateChangedEvent>(!is_paused);
				}

				ImGui::SameLine(0.0f, 6.0f);
				if (!is_paused) ImGui::BeginDisabled();
				if (button(ICON_FA_FORWARD_STEP "##Step", Kind::Secondary, ImVec2(step_w, 0.0f))) me::step(1);
				if (!is_paused) ImGui::EndDisabled();
				tooltip("Advance one frame (while paused)");

			} else if (m_SceneState == SceneState::Render) {
				const char* stop_label = ICON_FA_STOP "  Stop Render";
				const char* export_label = ICON_FA_IMAGE "  Export Image...";
				const float progress_w = 190.0f * ui_scale();
				center_group(width_of(stop_label) + 8.0f + progress_w + 8.0f + width_of(export_label));

				if (button(stop_label, Kind::Danger)) exit_render_mode();
				tooltip("Back to editing");

				// Accumulation progress: noise falls as samples add up.
				ImGui::SameLine(0.0f, 8.0f);
				const int done = m_Raytracer.get_sample_count();
				const int target = std::max(1, m_Raytracer.preview_samples);
				char overlay[64];
				if (m_Raytracer.accumulate) snprintf(overlay, sizeof(overlay), "%d / %d samples", done, target);
				else snprintf(overlay, sizeof(overlay), "Live (accumulation off)");
				const float fraction = m_Raytracer.accumulate ? std::min(1.0f, (float)done / (float)target) : 0.0f;
				ImGui::PushStyleColor(ImGuiCol_FrameBg, col::field);
				ImGui::ProgressBar(fraction, ImVec2(progress_w, frame_h), overlay);
				ImGui::PopStyleColor();
				tooltip("Samples accumulated for the preview: it keeps refining while the view is still");

				ImGui::SameLine(0.0f, 8.0f);
				if (button(export_label, Kind::Primary)) m_ShowExportModal = true;
				tooltip("Render the current view at high resolution and save it as a PNG");
			}

			// --- Mode badge (right) ---
			const char* mode_label = "EDIT";
			ImVec4 mode_col = col::text_dim;
			const char* hint = nullptr;
			if (m_SceneState == SceneState::Play) {
				mode_label = "PLAYING";
				mode_col = col::success;
				hint = m_PlaytestFocused ? "Esc gives the mouse back to the editor" : "Click the viewport to control the game";
			} else if (m_SceneState == SceneState::Render) {
				mode_label = "RENDERING";
				mode_col = col::accent_text;
			}

			ImGui::PushFont(nullptr, kFontSizeSmall);
			const ImVec2 text_sz = ImGui::CalcTextSize(mode_label);
			const float pill_pad = 10.0f;
			const float pill_w = text_sz.x + pill_pad * 2.0f;
			const float pill_x = ImGui::GetWindowWidth() - style.WindowPadding.x - pill_w;
			if (hint) {
				const float hint_w = ImGui::CalcTextSize(hint).x;
				ImGui::SameLine(pill_x - 12.0f - hint_w);
				ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (frame_h - ImGui::GetTextLineHeight()) * 0.5f);
				ImGui::TextColored(col::text_faint, "%s", hint);
			}
			ImGui::SameLine(pill_x);
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float pill_h = std::floor(frame_h * 0.78f);
			const ImVec2 pmin(p.x, std::floor(wpos.y + (wsize.y - pill_h) * 0.5f));
			const ImVec2 pmax(p.x + pill_w, pmin.y + pill_h);
			dl->AddRectFilled(pmin, pmax, ImGui::GetColorU32(col::alpha(mode_col, 0.14f)), pill_h * 0.5f);
			dl->AddRect(pmin, pmax, ImGui::GetColorU32(col::alpha(mode_col, 0.55f)), pill_h * 0.5f);
			dl->AddText(ImVec2(pmin.x + pill_pad, pmin.y + (pill_h - text_sz.y) * 0.5f), ImGui::GetColorU32(mode_col), mode_label);
			ImGui::PopFont();
			ImGui::Dummy(ImVec2(pill_w, 1.0f));
		}
		ImGui::End();
	}

	// ====================================================================
	// STATUS BAR: scene + unsaved marker and selection (left), counters
	// (right). Fixed at the bottom of the window.
	// ====================================================================

	void EditorApp::draw_status_bar() {
		using namespace ui;
		ImGui::PushFont(nullptr, kFontSizeSmall);
		const float bar_h = ImGui::GetTextLineHeight() + 10.0f;
		ImGui::PopFont();

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 5.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, col::chrome);
		const bool open = ImGui::BeginViewportSideBar("##StatusBar", ImGui::GetMainViewport(), ImGuiDir_Down, bar_h,
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(2);

		if (open) {
			ImGui::PushFont(nullptr, kFontSizeSmall);
			const ImVec2 wpos = ImGui::GetWindowPos();
			ImGui::GetWindowDrawList()->AddLine(wpos, ImVec2(wpos.x + ImGui::GetWindowWidth(), wpos.y), ImGui::GetColorU32(col::border));

			// Scene file + unsaved marker.
			std::string scene = m_CurrentScenePath.empty() ? "Untitled scene" : m_CurrentScenePath;
			if (auto pos = scene.find_last_of('/'); pos != std::string::npos) scene = scene.substr(pos + 1);
			ImGui::TextColored(col::text_faint, ICON_FA_FILE);
			ImGui::SameLine(0.0f, 6.0f);
			ImGui::TextColored(col::text_dim, "%s", scene.c_str());
			if (m_SceneDirty) {
				ImGui::SameLine(0.0f, 10.0f);
				ImGui::TextColored(col::warning, ICON_FA_CIRCLE_DOT "  Unsaved changes");
				tooltip("Save with Ctrl+S");
			}

			// Selection: the active entity, and how many more are selected.
			me::Entity selected = m_HierarchyPanel.get_selected_entity();
			if (selected.is_valid()) {
				std::string name = "Entity";
				if (auto* tag = selected.try_get_component<me::components::TagComponent>())
					if (!tag->name.empty()) name = tag->name;
				int others = -1;
				for (auto e : m_HierarchyPanel.get_selection())
					if (me::get_registry().is_alive(e)) ++others;
				ImGui::SameLine(0.0f, 24.0f);
				ImGui::TextColored(col::text_faint, ICON_FA_ARROW_POINTER);
				ImGui::SameLine(0.0f, 6.0f);
				ImGui::TextColored(col::text_dim, "%s", name.c_str());
				if (others > 0) {
					ImGui::SameLine(0.0f, 6.0f);
					ImGui::TextColored(col::text_faint, "+%d more", others);
				}
			}

			// Counters (right-aligned).
			int entity_count = 0;
			for (auto e : me::get_registry().view<me::components::TransformComponent>()) { (void)e; ++entity_count; }
			char right[160];
			if (m_SceneState == SceneState::Render) {
				snprintf(right, sizeof(right), "%s  %dx%d     %d entities     %d FPS",
					m_Raytracer.current_backend == me::systems::RenderBackend::GPU ? "GPU" : "CPU",
					m_Raytracer.get_width(), m_Raytracer.get_height(), entity_count, GetFPS());
			} else {
				snprintf(right, sizeof(right), "%d entities     %d FPS  (%.1f ms)", entity_count, GetFPS(), GetFrameTime() * 1000.0f);
			}
			const float right_w = ImGui::CalcTextSize(right).x;
			ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - right_w);
			ImGui::TextColored(col::text_faint, "%s", right);
			ImGui::PopFont();
		}
		ImGui::End();
	}

	// ====================================================================
	// RAYTRACER SETTINGS (Render mode and path-traced Play)
	// ====================================================================

	void EditorApp::draw_raytracer_settings() {
		using namespace ui;
		ImGui::Begin("Raytracer Settings");
		const bool rt_play_active = (m_SceneState == SceneState::Play && m_RaytracePlayMode);

		// --- Path-traced Play (real-time) ---
		if (rt_play_active) {
			if (section_header("##RtPlay", ICON_FA_GAMEPAD, "Path-Traced Play")) {
				if (begin_properties("##RtPlayProps")) {
					property("Samples / Frame", "Paths traced per pixel each frame. Noise falls with the square root;\nlower the Resolution Scale to afford more.");
					ImGui::SliderInt("##SamplesPerFrame", &m_Raytracer.play_samples_per_frame, 1, 64);
					property("Lock Noise", "Reuse the same sample seeds every frame: residual noise becomes a\nstable dither pattern instead of animated static.");
					ImGui::Checkbox("##LockNoise", &m_Raytracer.lock_noise_pattern);
					end_properties();
				}
				ImGui::Spacing();
			}
		}

		// --- What the view shows: the image or a debug view (Render mode) ---
		if (!rt_play_active && section_header("##View", ICON_FA_EYE, "View")) {
			using me::systems::DebugView;
			struct ViewOption { const char* name; const char* about; };
			static const ViewOption views[] = {
				{ "Image", "The path-traced image." },
				{ "Normals", "Which way each surface faces, as a colour: the normal's x, y and z become "
					"red, green and blue, 0.5 being zero, so a floor facing up is light green. "
					"The tracer lights every point with this normal." },
				{ "Albedo", "The base colour of each surface, without any light: what the material is "
					"before the tracer works out how it is lit. Glass shows its tint." },
				{ "BVH Cost", "How much work each camera ray does to find what it hits: the BVH nodes it "
					"enters plus the shapes and triangles it tests. Rays that pass near many objects or "
					"into a detailed model cost the most; the BVH lets the rest skip most of the scene." },
				{ "Bounces", "How many times the paths of each pixel bounce before they end, on average: "
					"at the sky, at a light, by the Russian roulette or at Max Bounces. Glass and "
					"corners keep the light bouncing; open floors let it escape." },
			};
			int current = (int)m_Raytracer.debug_view;
			if (begin_properties("##ViewProps")) {
				property("Show", "The image, or a debug view of what the tracer works with\nand how hard it works.");
				const char* names[IM_ARRAYSIZE(views)];
				for (int i = 0; i < IM_ARRAYSIZE(views); ++i) names[i] = views[i].name;
				if (ImGui::Combo("##DebugView", &current, names, IM_ARRAYSIZE(names))) {
					const DebugView chosen = (DebugView)current;
					// The GPU compiles a view's shader the first time it is shown. The
					// Bounces build is the whole path tracer: compiling it before the
					// driver has it cached takes several seconds, and the window
					// freezes meanwhile. So the toast goes first and the view follows
					// a few frames later, once the toast is on screen.
					if (chosen == DebugView::Bounces && m_Raytracer.current_backend == me::systems::RenderBackend::GPU &&
						m_Raytracer.gpu_ready() && !m_Raytracer.gpu_debug_ready(chosen)) {
						ui::toast(ui::ToastKind::Info, "Compiling the GPU shader for the Bounces view: the first time can take a few seconds.");
						m_PendingDebugView = chosen;
						m_PendingDebugViewFrames = 3;
						current = (int)m_Raytracer.debug_view;
					} else {
						m_Raytracer.debug_view = chosen;
						m_PendingDebugViewFrames = 0;
						m_Raytracer.reset_accumulation();
					}
				}
				if (m_Raytracer.debug_view == DebugView::BvhCost) {
					property("Scale", "The cost shown brightest; costlier rays look the same.");
					if (ImGui::SliderInt("##CostScale", &m_Raytracer.bvh_cost_max, 10, 1000, "%d tests", ImGuiSliderFlags_Logarithmic)) {
						m_Raytracer.bvh_cost_max = std::clamp(m_Raytracer.bvh_cost_max, 1, 100000);
						m_Raytracer.reset_accumulation();
					}
				}
				end_properties();
			}
			if (current > 0 && current < IM_ARRAYSIZE(views)) {
				ImGui::PushTextWrapPos(0.0f);
				ImGui::TextColored(col::text_dim, "%s", views[current].about);
				ImGui::PopTextWrapPos();
			}
			ImGui::Spacing();
		}

		// --- Sampling ---
		if (section_header("##Sampling", ICON_FA_SLIDERS, "Sampling")) {
			if (begin_properties("##SamplingProps")) {
				property("Backend");
				const char* backend_names[] = { "CPU path tracer", "GPU compute shader" };
				int current_backend = (int)m_Raytracer.current_backend;
				if (ImGui::Combo("##Backend", &current_backend, backend_names, IM_ARRAYSIZE(backend_names))) {
					m_Raytracer.current_backend = (me::systems::RenderBackend)current_backend;
					m_Raytracer.reset_accumulation(&me::get_registry());
				}

				property("Progress");
				const int done = m_Raytracer.get_sample_count();
				const int target = std::max(1, m_Raytracer.preview_samples);
				char overlay[48];
				snprintf(overlay, sizeof(overlay), "%d / %d", done, target);
				ImGui::ProgressBar(std::min(1.0f, (float)done / (float)target), ImVec2(-FLT_MIN, 0.0f), overlay);

				property("Accumulate", "Average samples over frames while the view is still.\nOff: every frame is a fresh, noisy sample.");
				if (ImGui::Checkbox("##Accumulate", &m_Raytracer.accumulate)) {
					if (m_Raytracer.accumulate) m_Raytracer.reset_accumulation(&me::get_registry());
				}

				property("Preview Samples", "How many samples the preview accumulates before it stops refining.");
				if (ImGui::SliderInt("##PreviewSamples", &m_Raytracer.preview_samples, 1, 500)) {
					// Lowering the target below what's accumulated restarts it.
					if (m_Raytracer.get_sample_count() > m_Raytracer.preview_samples) {
						m_Raytracer.reset_accumulation();
					}
				}

				property("Resolution Scale", "Renders below the viewport resolution: faster, blockier.");
				if (ImGui::SliderFloat("##ResolutionScale", &m_Raytracer.resolution_scale, 0.1f, 1.0f, "%.2f")) {
					int new_w = std::max(1, (int)(m_ViewportPanel.get_bounds().x * m_Raytracer.resolution_scale));
					int new_h = std::max(1, (int)(m_ViewportPanel.get_bounds().y * m_Raytracer.resolution_scale));
					m_Raytracer.resize(new_w, new_h);
				}

				property("Max Bounces", "Light bounces per path. More = brighter interiors and deeper glass, slower.");
				if (ImGui::SliderInt("##MaxBounces", &m_Raytracer.max_bounces, 1, 16)) {
					m_Raytracer.reset_accumulation();
				}
				end_properties();
			}
			ImGui::Spacing();
		}

		// --- Render features (toggles + presets), CPU and GPU ---
		if (section_header("##Features", ICON_FA_WAND_MAGIC_SPARKLES, "Features")) {
			// Presets are shortcuts for the four toggles below. Noise comes from
			// random sampling, so the lighter presets are both sharper and faster.
			using Preset = me::systems::RenderQualityPreset;
			struct PresetButton { const char* label; Preset preset; const char* tip; };
			static const PresetButton presets[] = {
				{ "Full", Preset::Full, "Everything on: GI, soft shadows, reflections, glass.\nReference quality - needs accumulation to converge." },
				{ "Lite", Preset::Lite, "No GI, hard shadows; keeps reflections and glass.\nOpaque surfaces are noise-free at 1 sample; glass stays a little grainy." },
				{ "Flat", Preset::Flat, "Direct light and hard shadows only. Fastest, flattest, zero noise.\nBest for a simple game that just wants crisp lit shapes." },
			};
			const float label_w = 70.0f;
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(col::text_dim, "Preset");
			const float preset_w = (ImGui::GetContentRegionAvail().x - label_w - ImGui::GetStyle().ItemSpacing.x * 2.0f) / 3.0f;
			for (int i = 0; i < IM_ARRAYSIZE(presets); ++i) {
				if (i == 0) ImGui::SameLine(label_w);
				else ImGui::SameLine();
				if (button(presets[i].label, Kind::Secondary, ImVec2(std::max(40.0f, preset_w), 0.0f))) {
					m_Raytracer.apply_quality_preset(presets[i].preset);
					m_Raytracer.reset_accumulation();
				}
				tooltip(presets[i].tip);
			}

			if (begin_properties("##FeatureProps")) {
				bool changed = false;
				property("Global Illumination", "Bounced light. The biggest source of both realism and noise:\nturning it off gives a sharp image at 1 sample.");
				changed |= ImGui::Checkbox("##GI", &m_Raytracer.enable_indirect);
				property("Soft Shadows", "Penumbras from the light's size. Off = hard, crisp, noise-free shadows.");
				changed |= ImGui::Checkbox("##SoftShadows", &m_Raytracer.enable_soft_shadows);
				property("Reflections", "Specular bounces on opaque surfaces (mirrors).\nMirror reflections are deterministic: sharp, no noise.");
				changed |= ImGui::Checkbox("##Reflections", &m_Raytracer.enable_reflections);
				property("Refraction", "See-through glass. Off = glass renders as a solid matte object.");
				changed |= ImGui::Checkbox("##Refraction", &m_Raytracer.enable_refraction);
				if (changed) m_Raytracer.reset_accumulation();
				end_properties();
			}

			// Whether the current combination converges at once.
			const bool noise_free = !m_Raytracer.enable_indirect && !m_Raytracer.enable_soft_shadows && m_Raytracer.aperture <= 0.0f;
			if (noise_free) ImGui::TextColored(col::success, ICON_FA_CIRCLE_CHECK "  Noise-free: sharp at 1 sample");
			else ImGui::TextColored(col::text_faint, ICON_FA_CIRCLE_INFO "  Needs accumulation to clean up");
			ImGui::Spacing();
		}

		// --- Environment (sky + ambient) ---
		if (section_header("##Environment", ICON_FA_CLOUD_SUN, "Environment")) {
			if (begin_properties("##EnvironmentProps")) {
				// Ambient fill: the occlusion-free brightness floor. 0 = true black
				// where no direct or indirect light reaches.
				property("Ambient Fill", "Brightness floor where no light reaches. 0 = true black.");
				if (ImGui::SliderFloat("##AmbientFill", &m_Raytracer.ambient_strength, 0.0f, 1.0f, "%.3f")) m_Raytracer.reset_accumulation();
				// Sky gradient: also the background for rays that escape the scene.
				property("Sky Horizon");
				if (ImGui::ColorEdit3("##SkyHorizon", &m_Raytracer.sky_horizon_color.x)) m_Raytracer.reset_accumulation();
				property("Sky Zenith");
				if (ImGui::ColorEdit3("##SkyZenith", &m_Raytracer.sky_zenith_color.x)) m_Raytracer.reset_accumulation();
				property("Sky Intensity", "Sky brightness; it also lights the scene. 0 = black background.");
				if (ImGui::SliderFloat("##SkyIntensity", &m_Raytracer.sky_intensity, 0.0f, 2.0f, "%.2f")) m_Raytracer.reset_accumulation();
				end_properties();
			}
			// One-click escape hatch from a black-screen / over-tweaked state.
			if (button(ICON_FA_ROTATE_LEFT "  Reset Environment", Kind::Ghost)) {
				m_Raytracer.reset_environment();
				m_Raytracer.reset_accumulation();
			}
			ImGui::Spacing();
		}

		// --- Camera & lens ---
		if (section_header("##CameraLens", ICON_FA_CAMERA, "Camera & Lens")) {
			if (begin_properties("##CameraLensProps")) {
				property("Exposure", "Overall brightness before the tone curve.");
				if (ImGui::SliderFloat("##Exposure", &m_Raytracer.exposure, 0.0f, 3.0f, "%.2f")) m_Raytracer.reset_accumulation();
				property("Aperture", "Depth of field: 0 = pinhole (all sharp); larger = more blur.\nClick an object in the viewport to focus on it.");
				if (ImGui::SliderFloat("##Aperture", &m_Raytracer.aperture, 0.0f, 0.5f, "%.3f")) m_Raytracer.reset_accumulation();
				property("Focus Distance");
				if (ImGui::SliderFloat("##FocusDistance", &m_Raytracer.focus_distance, 0.1f, 100.0f, "%.2f")) m_Raytracer.reset_accumulation();
				// Firefly clamp: lower to suppress bright specks; raise above the
				// brightest emitter so it doesn't dim the lights. 0 turns it off.
				property("Firefly Clamp", "Caps very bright samples (fireflies). Keep it above your brightest\nemitter so lights aren't dimmed; 0 turns it off.");
				if (ImGui::SliderFloat("##FireflyClamp", &m_Raytracer.firefly_clamp, 0.0f, 50.0f, "%.1f")) m_Raytracer.reset_accumulation();
				end_properties();
			}
			ImGui::Spacing();
		}

		ImGui::Spacing();
		if (button(ICON_FA_IMAGE "  Export Image...", Kind::Primary, ImVec2(-FLT_MIN, ImGui::GetFrameHeight() + 6.0f))) {
			m_ShowExportModal = true;
		}

		ImGui::End();
	}

	void EditorApp::draw_overlays() {
		const ImGuiWindowFlags overlay_flags =
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
			ImGuiWindowFlags_NoDocking;

		const ImGuiViewport* vp = ImGui::GetMainViewport();

		// Fly-speed toast: brief feedback while scrolling to tune the camera speed.
		if (m_FlySpeedToastTimer > 0.0f) {
			ImGui::SetNextWindowPos({ vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + 48.0f }, ImGuiCond_Always, { 0.5f, 0.0f });
			ImGui::SetNextWindowBgAlpha(0.65f);
			if (ImGui::Begin("##FlySpeedToast", nullptr, overlay_flags)) {
				ImGui::Text("Fly Speed: %.1f", m_EditorCamera.move_speed);
			}
			ImGui::End();
		}

		// Stats overlay (View > Stats Overlay): frame timing + scene/raytracer info.
		if (m_ShowStats) {
			ImGui::SetNextWindowPos({ vp->WorkPos.x + vp->WorkSize.x - 12.0f, vp->WorkPos.y + 48.0f }, ImGuiCond_Always, { 1.0f, 0.0f });
			ImGui::SetNextWindowBgAlpha(0.55f);
			if (ImGui::Begin("##StatsOverlay", nullptr, overlay_flags)) {
				ImGui::Text("FPS: %d (%.2f ms)", GetFPS(), GetFrameTime() * 1000.0f);
				int entity_count = 0;
				for (auto e : me::get_registry().view<me::components::TransformComponent>()) { (void)e; ++entity_count; }
				ImGui::Text("Entities: %d", entity_count);
				if (m_SceneState == SceneState::Render) {
					ImGui::Separator();
					ImGui::Text("Raytracer: %dx%d (%s)",
						m_Raytracer.get_width(), m_Raytracer.get_height(),
						m_Raytracer.current_backend == me::systems::RenderBackend::GPU ? "GPU" : "CPU");
					ImGui::Text("Samples: %d / %d", m_Raytracer.get_sample_count(), m_Raytracer.preview_samples);
				}
			}
			ImGui::End();
		}
	}

	void EditorApp::draw_modals() {
		using namespace ui;
		const float s = ui_scale();
		const ImVec2 button_size(120.0f * s, 0.0f);

		// Center modals on the screen
		ImGui::SetNextWindowPos(ImVec2(GetScreenWidth() / 2.0f, GetScreenHeight() / 2.0f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

		// Scene-name prompt shared by New Scene and Save As: the field has focus
		// when the dialog opens, Enter confirms and Escape cancels.
		auto scene_name_field = [&](const char* id) {
			dim_text("Scene name");
			if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
			ImGui::SetNextItemWidth(300.0f * s);
			const bool entered = ImGui::InputText(id, m_NewSceneInput, sizeof(m_NewSceneInput), ImGuiInputTextFlags_EnterReturnsTrue);
			ImGui::PushFont(nullptr, kFontSizeSmall);
			ImGui::TextColored(col::text_faint, "Saved in assets/scenes/");
			ImGui::PopFont();
			ImGui::Spacing();
			return entered && m_NewSceneInput[0] != '\0';
		};

		// ==========================================
		// CREATE NEW SCENE MODAL
		// ==========================================
		if (m_ShowNewSceneModal) ImGui::OpenPopup("New Scene");
		if (ImGui::BeginPopupModal("New Scene", &m_ShowNewSceneModal, ImGuiWindowFlags_AlwaysAutoResize)) {
			const bool entered = scene_name_field("##SceneName");
			if (button("Create", Kind::Primary, button_size) || entered) {
				std::string filename = std::string(m_NewSceneInput);
				if (filename.find(".json") == std::string::npos) filename += ".json";
				m_CurrentScenePath = "game://scenes/" + filename;
				new_scene();
				if (save_scene()) remember_last_scene();
				m_ShowNewSceneModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (button("Cancel", Kind::Secondary, button_size) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				m_ShowNewSceneModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		// ==========================================
		// SAVE SCENE AS MODAL
		// ==========================================
		if (m_ShowSaveAsModal) ImGui::OpenPopup("Save Scene As");
		if (ImGui::BeginPopupModal("Save Scene As", &m_ShowSaveAsModal, ImGuiWindowFlags_AlwaysAutoResize)) {
			const bool entered = scene_name_field("##SaveAsName");
			if (button(ICON_FA_FLOPPY_DISK "  Save", Kind::Primary, button_size) || entered) {
				std::string filename = std::string(m_NewSceneInput);
				if (filename.find(".json") == std::string::npos) filename += ".json";
				const std::string previous_path = m_CurrentScenePath;
				m_CurrentScenePath = "game://scenes/" + filename;
				const bool saved = save_scene();
				if (saved) {
					remember_last_scene();
					me::logger::info("Saved scene as " + m_CurrentScenePath);
				} else {
					m_CurrentScenePath = previous_path; // nothing was written under the new name
				}
				m_ShowSaveAsModal = false;
				ImGui::CloseCurrentPopup();
				// If this Save As was the "Save" answer to an unsaved-changes prompt,
				// the queued action (exit / new / open) was waiting for a name. A
				// failed write cancels it, so the unsaved changes aren't dropped.
				if (saved && m_PendingAction != PendingAction::None) perform_pending_action();
				else m_PendingAction = PendingAction::None;
			}
			ImGui::SameLine();
			if (button("Cancel", Kind::Secondary, button_size) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				// Cancelling Save As also cancels any action that was waiting on it.
				m_PendingAction = PendingAction::None;
				m_ShowSaveAsModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		// ==========================================
		// EXPORT GAME MODAL
		// ==========================================
		if (m_ShowExportGameModal) ImGui::OpenPopup("Export Game");
		// Fixed width (the property grid needs one), height fits the content.
		ImGui::SetNextWindowSize(ImVec2(500.0f * s, 0.0f));
		if (ImGui::BeginPopupModal("Export Game", &m_ShowExportGameModal, ImGuiWindowFlags_NoResize)) {
			ImGui::PushTextWrapPos(0.0f);
			dim_text("Packages the prebuilt game runtime together with this project's assets "
				"into a standalone folder. No compilation involved.");
			ImGui::PopTextWrapPos();
			ImGui::Spacing();

			if (begin_properties("##ExportGameProps")) {
				property("Game Name");
				ImGui::InputText("##GameName", m_ExportGameName, sizeof(m_ExportGameName));

				property("Output Folder");
				const float browse_w = ImGui::GetFrameHeight();
				ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - browse_w - ImGui::GetStyle().ItemSpacing.x);
				ImGui::InputText("##OutputFolder", m_ExportGameDir, sizeof(m_ExportGameDir));
				ImGui::SameLine();
				if (button(ICON_FA_FOLDER_OPEN "##BrowseExport", Kind::Secondary, ImVec2(browse_w, browse_w))) {
					std::string picked = editor::utils::select_folder_dialog("Choose the export folder", m_ExportGameDir);
					if (!picked.empty()) snprintf(m_ExportGameDir, sizeof(m_ExportGameDir), "%s", picked.c_str());
				}
				tooltip("Browse...");

				// Which scene the game boots into.
				property("Main Scene", "The scene the game opens with.");
				if (ImGui::BeginCombo("##MainScene", m_ExportGameScene.c_str())) {
					std::filesystem::path scenes_dir = m_ProjectPath / "assets" / "scenes";
					if (std::filesystem::exists(scenes_dir)) {
						for (const auto& entry : std::filesystem::directory_iterator(scenes_dir)) {
							if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
							std::string fname = entry.path().filename().string();
							if (fname == ".temp_play.json" || fname.ends_with(".anim.json")) continue;
							std::string vfs_path = "game://scenes/" + fname;
							if (ImGui::Selectable(fname.c_str(), vfs_path == m_ExportGameScene))
								m_ExportGameScene = vfs_path;
						}
					}
					ImGui::EndCombo();
				}

				property("Window Size");
				const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
				ImGui::SetNextItemWidth(half);
				ImGui::InputInt("##WindowWidth", &m_ExportGameW, 0);
				ImGui::SameLine();
				ImGui::SetNextItemWidth(half);
				ImGui::InputInt("##WindowHeight", &m_ExportGameH, 0);

				property("VSync");
				ImGui::Checkbox("##VSync", &m_ExportGameVsync);

				property("Path-Traced", "The game renders through the real-time path tracer instead of the\n"
					"rasterizer: meant for retro, pixelated games (the low internal resolution\n"
					"buys the samples). Needs a GPU with compute shaders (OpenGL 4.3);\n"
					"falls back to the (slow) CPU tracer without one.\n\n"
					"Resolution scale, samples/frame, bounces, sky and exposure are\n"
					"captured from the current Raytracer Settings at export time.");
				ImGui::Checkbox("##Raytraced", &m_ExportGameRaytraced);
				if (m_ExportGameRaytraced) {
					ImGui::SameLine();
					ImGui::TextColored(col::text_faint, "%d x %d internal, %d samples/frame, %d bounces",
						std::max(1, (int)(m_ExportGameW * m_Raytracer.resolution_scale)),
						std::max(1, (int)(m_ExportGameH * m_Raytracer.resolution_scale)),
						m_Raytracer.play_samples_per_frame, m_Raytracer.max_bounces);
				}
				end_properties();
			}

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();
			if (button(ICON_FA_FILE_EXPORT "  Export", Kind::Primary, button_size)) {
				export_game();
				m_ShowExportGameModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (button("Cancel", Kind::Secondary, button_size) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				m_ShowExportGameModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		// ==========================================
		// ABOUT MODAL + CONTROLS WINDOW (Help menu)
		// ==========================================
		if (m_ShowAboutModal) ImGui::OpenPopup("About Mini Engine");
		if (ImGui::BeginPopupModal("About Mini Engine", &m_ShowAboutModal, ImGuiWindowFlags_AlwaysAutoResize)) {
			heading("Mini Engine");
			ImGui::SameLine();
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(col::text_faint, "v%s", ME_VERSION_STRING);
			dim_text("A small scene engine built on raylib.");
			dim_text("Build a scene once: play it as a game, or render it as film.");
			ImGui::Spacing();
			ImGui::TextUnformatted("(c) 2025-2026 Vasco Alves - MIT License");
			ImGui::PushFont(nullptr, kFontSizeSmall);
			ImGui::TextColored(col::text_faint, "Built on raylib, Dear ImGui, Jolt Physics, Lua/sol3,");
			ImGui::TextColored(col::text_faint, "nlohmann_json, ImGuizmo and mini-ecs.");
			ImGui::TextColored(col::text_faint, "Roboto font (Apache 2.0), Font Awesome icons (SIL OFL 1.1).");
			ImGui::PopFont();
			ImGui::Spacing();
			if (button("Close", Kind::Secondary, button_size) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				m_ShowAboutModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		if (m_ShowControlsWindow) {
			ImGui::SetNextWindowSize(ImVec2(460, 0), ImGuiCond_FirstUseEver);
			if (ImGui::Begin("Controls", &m_ShowControlsWindow, ImGuiWindowFlags_AlwaysAutoResize)) {
				if (ImGui::BeginTable("##controls", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
					auto row = [](const char* action, const char* input) {
						ImGui::TableNextRow();
						ImGui::TableNextColumn(); ImGui::TextUnformatted(action);
						ImGui::TableNextColumn(); ImGui::TextDisabled("%s", input);
						};
					row("Fly camera", "Hold RMB + WASD, Q/E up/down");
					row("Camera sprint / precision", "Shift / Ctrl while flying");
					row("Tune fly speed", "Scroll while flying");
					row("Orbit camera", "RMB + Alt");
					row("Focus selected", "F");
					row("Gizmo: none/move/rotate/scale", "Q / W / R / S  (Ctrl = snap)");
					row("Select object", "Left-click in viewport");
					row("Add to / remove from selection", "Ctrl+click (viewport or hierarchy)");
					row("Select a range / everything", "Shift+click in hierarchy / Ctrl+A");
					row("Rename entity", "F2 or double-click in hierarchy");
					row("Duplicate / delete", "Ctrl+D / Del (all selected)");
					row("Copy / paste a component", "Its ... button, or right-click its header");
					row("Undo / redo", "Ctrl+Z / Ctrl+Y or Ctrl+Shift+Z");
					row("Save / Save As / new scene", "Ctrl+S / Ctrl+Shift+S / Ctrl+N");
					row("Play / stop", "Ctrl+P or the toolbar");
					row("Fine-tune drag fields", "Hold Alt (10x finer), Ctrl+click to type");
					row("Timeline zoom", "Ctrl+scroll over the timeline");
					row("DoF focus (Render mode)", "Click an object in the viewport");
					ImGui::EndTable();
				}
			}
			ImGui::End();
		}

		// ==========================================
		// UNSAVED CHANGES GUARD (Exit / New Scene / Open Scene)
		// ==========================================
		if (m_ShowUnsavedModal) ImGui::OpenPopup("Unsaved Changes");
		if (ImGui::BeginPopupModal("Unsaved Changes", &m_ShowUnsavedModal, ImGuiWindowFlags_AlwaysAutoResize)) {
			std::string scene = m_CurrentScenePath.empty() ? "the scene" : m_CurrentScenePath;
			if (auto pos = scene.find_last_of('/'); pos != std::string::npos) scene = scene.substr(pos + 1);
			ImGui::TextColored(col::warning, ICON_FA_TRIANGLE_EXCLAMATION);
			ImGui::SameLine();
			ImGui::Text("Save the changes to %s?", scene.c_str());
			dim_text("If you don't, they're lost.");
			ImGui::Spacing();

			const ImVec2 bsize(110.0f * s, 0.0f);
			if (button(ICON_FA_FLOPPY_DISK "  Save", Kind::Primary, bsize)) {
				bool saved = save_scene();
				m_ShowUnsavedModal = false;
				ImGui::CloseCurrentPopup();
				// If the scene was untitled, save_scene() opened Save As instead;
				// the parked action runs once a name is chosen (see Save As modal).
				// A failed write cancels it instead, keeping the changes.
				if (saved) perform_pending_action();
				else if (!m_ShowSaveAsModal) m_PendingAction = PendingAction::None;
			}
			ImGui::SameLine();
			if (button("Don't Save", Kind::Secondary, bsize)) {
				m_ShowUnsavedModal = false;
				ImGui::CloseCurrentPopup();
				perform_pending_action();
			}
			ImGui::SameLine();
			if (button("Cancel", Kind::Secondary, bsize) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				m_PendingAction = PendingAction::None;
				m_ShowUnsavedModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		draw_offline_render_modals();
	}

} // namespace editor