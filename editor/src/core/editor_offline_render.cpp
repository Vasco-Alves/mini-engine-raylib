#include "editor/core/editor_app.hpp"
#include "editor/ui/toast.hpp"
#include "editor/ui/ui.hpp"

#include <imgui.h>
#include <nlohmann/json.hpp>

#include <mini-engine-raylib/core/engine.hpp>
#include <mini-engine-raylib/core/file_system.hpp>
#include <mini-engine-raylib/core/logger.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>

// Offline rendering: the PNG export and the animation render. Both flows own
// the raytracer while they run (m_IsExporting pauses the viewport pass and the
// viewport-size tracker), render at their own export resolution/samples, and
// restore the viewport configuration when they finish or get cancelled.

namespace editor {

	// "game://scenes/foo.json" -> "game://scenes/foo.anim.json"
	std::string EditorApp::anim_sidecar_path() const {
		std::string path = m_CurrentScenePath;
		if (auto pos = path.rfind(".json"); pos != std::string::npos) path.erase(pos);
		return path + ".anim.json";
	}

	void EditorApp::save_animation_sidecar() {
		if (m_CurrentScenePath.empty()) return;

		// Refresh each track's saved name from the live Tag (entities are
		// referenced by name in the sidecar, so renames must carry over).
		auto& reg = me::get_registry();
		for (auto& tr : m_Animation.entity_tracks) {
			if (tr.entity == me::entity::null || !reg.is_alive(tr.entity)) continue;
			if (auto* tag = reg.try_get_component<me::components::TagComponent>(tr.entity))
				if (!tag->name.empty()) tr.entity_name = tag->name;
		}

		auto physical = me::fs::resolve_if_virtual(anim_sidecar_path());

		if (m_Animation.empty()) {
			// No track: don't leave a stale sidecar behind.
			std::error_code ec;
			std::filesystem::remove(physical, ec);
			return;
		}
		std::ofstream ofs(physical);
		if (ofs) ofs << m_Animation.to_json().dump(2);
	}

	void EditorApp::load_animation_sidecar() {
		m_Animation = {};
		m_AnimationPanel.stop_preview();
		if (m_CurrentScenePath.empty()) return;

		std::ifstream ifs(me::fs::resolve_if_virtual(anim_sidecar_path()));
		if (!ifs) return;
		try {
			nlohmann::json j;
			ifs >> j;
			m_Animation.from_json(j);
			// Entity ids change on every scene load — re-bind tracks by name.
			m_Animation.resolve_entities(me::get_registry());
		} catch (...) {
			me::logger::warn("Could not parse animation sidecar: " + anim_sidecar_path());
		}
	}

	// Switches the raytracer to the export configuration and hands rendering to
	// the "Rendering Animation" popup, which renders frame 0..N-1 back to back.
	void EditorApp::start_animation_render() {
		// Output folder: renders/anim_<timestamp>/frame_0001.png ...
		std::string renders_dir = (m_ProjectPath / "renders").string();
		if (!me::fs::exists(renders_dir)) me::fs::create_directory(renders_dir);

		auto now = std::time(nullptr);
		char time_str[64];
		std::tm tm_buf{};
#ifdef _WIN32
		localtime_s(&tm_buf, &now);
#else
		localtime_r(&now, &tm_buf);
#endif
		std::strftime(time_str, sizeof(time_str), "%Y%m%d_%H%M%S", &tm_buf);
		m_AnimOutDir = (m_ProjectPath / "renders" / (std::string("anim_") + time_str)).string();
		if (!me::fs::exists(m_AnimOutDir)) me::fs::create_directory(m_AnimOutDir);

		// Sanitize the settings (shared with the PNG export).
		if (m_Raytracer.export_width < 1)  m_Raytracer.export_width = 1;
		if (m_Raytracer.export_height < 1) m_Raytracer.export_height = 1;
		if (m_Raytracer.export_samples < 1) m_Raytracer.export_samples = 1;
		if (m_Raytracer.export_bounces < 1)  m_Raytracer.export_bounces = 1;
		if (m_Raytracer.export_bounces > 16) m_Raytracer.export_bounces = 16;
		if (m_AnimFps < 1)   m_AnimFps = 1;
		if (m_AnimFps > 240) m_AnimFps = 240;

		// Save the viewport state the render overrides (same fields as the PNG
		// export — the two offline flows are mutually exclusive).
		m_PreviewW = m_Raytracer.get_width();
		m_PreviewH = m_Raytracer.get_height();
		m_ExportSavedPreviewSamples = m_Raytracer.preview_samples;
		m_ExportSavedAccumulate = m_Raytracer.accumulate;
		m_ExportSavedBounces = m_Raytracer.max_bounces;

		m_Raytracer.resize(m_Raytracer.export_width, m_Raytracer.export_height);
		m_Raytracer.accumulate = true;
		m_Raytracer.preview_samples = m_Raytracer.export_samples;
		m_Raytracer.max_bounces = m_Raytracer.export_bounces;

		float dur = m_Animation.duration();
		m_AnimTotalFrames = dur > 0.0f ? (int)std::ceil(dur * (float)m_AnimFps) + 1 : 1;
		m_AnimRenderFrame = 0;

		// Put the playhead on frame 0 and start accumulating.
		apply_animation_at(0.0f);

		m_IsExporting = true;     // pauses the viewport pass + resolution tracker
		m_IsRenderingAnim = true; // routes progress UI to the animation popup
	}

	void EditorApp::apply_animation_at(float t) {
		if (!m_Animation.keys.empty())
			apply_keyframe(m_Animation.evaluate(t), m_EditorCameraTransform, m_EditorCamera, m_Raytracer);
		if (!m_Animation.env_keys.empty())
			apply_environment(m_Animation.evaluate_env(t), m_Raytracer);

		if (m_Animation.entity_tracks.empty()) {
			m_Raytracer.reset_accumulation();
		} else {
			apply_entity_tracks(m_Animation, t, me::get_registry());
			me::world_update(0.0f); // rebuild model matrices before the BVH
			m_Raytracer.reset_accumulation(&me::get_registry());
		}
	}

	// All offline-render popups: the export/animation settings dialogs and the
	// two progress dialogs that actually drive the renders chunk by chunk.
	void EditorApp::draw_offline_render_modals() {
		using namespace ui;
		const float s = ui_scale();
		const ImVec2 button_size(150.0f * s, 0.0f);

		// Output size row shared by both dialogs: width x height plus the
		// common presets, so nobody has to remember 3840 x 2160.
		auto resolution_rows = [&]() {
			property("Resolution");
			const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
			ImGui::SetNextItemWidth(half);
			ImGui::InputInt("##Width", &m_Raytracer.export_width, 0);
			ImGui::SameLine();
			ImGui::SetNextItemWidth(half);
			ImGui::InputInt("##Height", &m_Raytracer.export_height, 0);

			property("Presets");
			struct Preset { const char* label; int w, h; };
			static const Preset presets[] = { { "HD", 1280, 720 }, { "Full HD", 1920, 1080 }, { "QHD", 2560, 1440 }, { "4K", 3840, 2160 } };
			const float pw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 3.0f) / 4.0f;
			for (int i = 0; i < IM_ARRAYSIZE(presets); ++i) {
				if (i > 0) ImGui::SameLine();
				const bool current = m_Raytracer.export_width == presets[i].w && m_Raytracer.export_height == presets[i].h;
				if (button(presets[i].label, current ? Kind::Primary : Kind::Secondary, ImVec2(pw, 0.0f))) {
					m_Raytracer.export_width = presets[i].w;
					m_Raytracer.export_height = presets[i].h;
				}
				char tip[32];
				snprintf(tip, sizeof(tip), "%d x %d", presets[i].w, presets[i].h);
				tooltip(tip);
			}
		};

		// ==========================================
		// 2. EXPORT RENDER MODAL (Settings)
		// ==========================================
		if (m_ShowExportModal) ImGui::OpenPopup("Export Image");
		ImGui::SetNextWindowSize(ImVec2(480.0f * s, 0.0f));
		if (ImGui::BeginPopupModal("Export Image", &m_ShowExportModal, ImGuiWindowFlags_NoResize)) {
			ImGui::PushTextWrapPos(0.0f);
			dim_text("Path-traces the current view at high resolution and saves a PNG in the project's renders/ folder.");
			// A debug view exports as it is shown (Raytracer Settings > View).
			if (m_Raytracer.debug_view != me::systems::DebugView::Image)
				ImGui::TextColored(col::info, ICON_FA_CIRCLE_INFO "  The View is a debug view: it is what gets saved, not the image.");
			ImGui::PopTextWrapPos();
			ImGui::Spacing();

			// These apply ONLY to the export: the viewport keeps its own
			// resolution / samples / bounces and gets them back afterwards.
			if (begin_properties("##ExportProps")) {
				resolution_rows();
				property("Samples", "Rays per pixel. Noise falls with the square root:\n4x the samples = half the noise.");
				ImGui::InputInt("##Samples", &m_Raytracer.export_samples);
				property("Max Bounces");
				ImGui::InputInt("##Bounces", &m_Raytracer.export_bounces);
				end_properties();
			}

			// Workload estimate: helps pick a backend before committing. GPU
			// work is dispatched in short row bands (so a heavy frame can't trip
			// the OS GPU watchdog), but very large exports still tax the UI.
			{
				double mpx = (double)m_Raytracer.export_width * (double)m_Raytracer.export_height / 1e6;
				double work = mpx * (double)std::max(1, m_Raytracer.export_bounces);
				int vram_mb = (int)(mpx * 24.0) + 1; // output image + float accumulation + readback staging

				ImGui::Spacing();
				ImGui::PushFont(nullptr, kFontSizeSmall);
				ImGui::TextColored(col::text_faint, "%.1f MP per sample   ~%d MB VRAM   %d samples   %s backend",
					mpx, vram_mb, m_Raytracer.export_samples,
					m_Raytracer.current_backend == me::systems::RenderBackend::GPU ? "GPU" : "CPU");
				ImGui::PopFont();

				const char* warning = nullptr;
				if (m_Raytracer.current_backend == me::systems::RenderBackend::GPU) {
					if (work > 120.0) warning = "Very heavy GPU export: the UI will be sluggish while it runs. "
						"If your GPU driver still resets, switch the Backend to CPU.";
					else if (work > 40.0) warning = "Heavy GPU export: rendered in bands; the UI may stutter.";
				} else if (work > 8.0) {
					warning = "The CPU will be slow at this size. The GPU backend renders in watchdog-safe "
						"bands and is usually the faster, safe choice.";
				}
				if (warning) {
					ImGui::TextColored(col::warning, ICON_FA_TRIANGLE_EXCLAMATION);
					ImGui::SameLine();
					ImGui::PushTextWrapPos(0.0f);
					ImGui::TextColored(col::warning, "%s", warning);
					ImGui::PopTextWrapPos();
				}
			}

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();

			if (button(ICON_FA_IMAGE "  Render & Save", Kind::Primary, button_size)) {

				// 1. Create directory and filename
				std::string renders_dir = (m_ProjectPath / "renders").string();
				if (!me::fs::exists(renders_dir)) me::fs::create_directory(renders_dir);

				auto now = std::time(nullptr);
				char time_str[64];
				std::tm tm_buf{};
#ifdef _WIN32
				localtime_s(&tm_buf, &now);
#else
				localtime_r(&now, &tm_buf);
#endif
				std::strftime(time_str, sizeof(time_str), "%Y%m%d_%H%M%S", &tm_buf);
				m_ExportPath = (m_ProjectPath / "renders" / (std::string("render_") + time_str + ".png")).string();

				// 2. Sanitize the export settings (InputInt allows anything).
				if (m_Raytracer.export_width < 1)  m_Raytracer.export_width = 1;
				if (m_Raytracer.export_height < 1) m_Raytracer.export_height = 1;
				if (m_Raytracer.export_samples < 1) m_Raytracer.export_samples = 1;
				if (m_Raytracer.export_bounces < 1)  m_Raytracer.export_bounces = 1;
				if (m_Raytracer.export_bounces > 16) m_Raytracer.export_bounces = 16;

				// 3. Save the viewport state the export overrides.
				m_PreviewW = m_Raytracer.get_width();
				m_PreviewH = m_Raytracer.get_height();
				m_ExportSavedPreviewSamples = m_Raytracer.preview_samples;
				m_ExportSavedAccumulate = m_Raytracer.accumulate;
				m_ExportSavedBounces = m_Raytracer.max_bounces;

				// 4. Switch the raytracer to the export configuration. resize()
				// preserves the shader + SSBOs and restarts accumulation; the
				// viewport pass and the viewport-size tracker pause while
				// m_IsExporting is set, so the export owns every render.
				m_Raytracer.resize(m_Raytracer.export_width, m_Raytracer.export_height);
				m_Raytracer.accumulate = true;
				m_Raytracer.preview_samples = m_Raytracer.export_samples;
				m_Raytracer.max_bounces = m_Raytracer.export_bounces;

				// 5. Hand rendering over to the progress modal.
				m_IsExporting = true;

				m_ShowExportModal = false;
				ImGui::CloseCurrentPopup();
			}

			ImGui::SameLine();
			if (button("Cancel", Kind::Secondary, ImVec2(110.0f * s, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				m_ShowExportModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		// ==========================================
		// RENDER ANIMATION MODAL (Settings)
		// ==========================================
		if (m_ShowAnimRenderModal) ImGui::OpenPopup("Render Animation");
		ImGui::SetNextWindowSize(ImVec2(480.0f * s, 0.0f));
		if (ImGui::BeginPopupModal("Render Animation", &m_ShowAnimRenderModal, ImGuiWindowFlags_NoResize)) {
			ImGui::PushTextWrapPos(0.0f);
			dim_text("Renders every frame of the timeline with the path tracer, as numbered PNGs.");
			ImGui::PopTextWrapPos();
			ImGui::Spacing();

			if (begin_properties("##AnimProps")) {
				resolution_rows();
				property("Samples / Frame");
				ImGui::InputInt("##Samples", &m_Raytracer.export_samples);
				property("Max Bounces");
				ImGui::InputInt("##Bounces", &m_Raytracer.export_bounces);
				property("Frame Rate");
				ImGui::InputInt("##Fps", &m_AnimFps);
				end_properties();
			}

			int show_fps = std::max(1, m_AnimFps);
			int frames = (int)std::ceil(m_Animation.duration() * (float)show_fps) + 1;
			ImGui::Spacing();
			ImGui::PushFont(nullptr, kFontSizeSmall);
			ImGui::TextColored(col::text_dim, "%.2f s  ->  %d frames at %d fps", m_Animation.duration(), frames, show_fps);
			ImGui::TextColored(col::text_faint, "Output: renders/anim_<timestamp>/frame_0001.png ...");
			ImGui::TextColored(col::text_faint, "Join: ffmpeg -framerate %d -i frame_%%04d.png -c:v libx264 -pix_fmt yuv420p out.mp4", show_fps);
			ImGui::PopFont();

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();
			if (button(ICON_FA_FILM "  Start Render", Kind::Primary, button_size)) {
				start_animation_render();
				m_ShowAnimRenderModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (button("Cancel", Kind::Secondary, ImVec2(110.0f * s, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				m_ShowAnimRenderModal = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		// ==========================================
		// EXPORTING PROGRESS BAR (The Render Loop)
		// ==========================================
		if (m_IsExporting && !m_IsRenderingAnim) ImGui::OpenPopup("Rendering...");

		if (ImGui::BeginPopupModal("Rendering...", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {

			// Restores everything the export overrode. resize() back to the
			// viewport resolution also restarts the viewport accumulation.
			auto finish_export = [&]() {
				m_Raytracer.resize(m_PreviewW, m_PreviewH);
				m_Raytracer.preview_samples = m_ExportSavedPreviewSamples;
				m_Raytracer.accumulate = m_ExportSavedAccumulate;
				m_Raytracer.max_bounces = m_ExportSavedBounces;
				m_IsExporting = false;
			};

			ImGui::TextColored(ui::col::accent_text, ICON_FA_IMAGE);
			ImGui::SameLine();
			ImGui::Text("Rendering %d x %d", m_Raytracer.export_width, m_Raytracer.export_height);
			ImGui::Spacing();

			// Progress reads the raytracer's own accumulation counter, so the
			// bar can never drift from what was actually rendered.
			int done = m_Raytracer.get_sample_count();
			float progress = (float)done / (float)m_Raytracer.export_samples;
			if (progress > 1.0f) progress = 1.0f;
			char overlay[64];
			snprintf(overlay, sizeof(overlay), "%d / %d samples", done, m_Raytracer.export_samples);
			ImGui::ProgressBar(progress, ImVec2(340.0f * ui::ui_scale(), 0.0f), overlay);

			// Render a chunk of samples per UI frame, sized so each UI frame does
			// roughly constant work: small exports batch up to 10 samples, huge
			// ones take 1 per frame so the Cancel button stays responsive.
			long long px = (long long)m_Raytracer.export_width * (long long)m_Raytracer.export_height;
			int samples_per_frame = (int)std::clamp(4'000'000LL / std::max(1LL, px), 1LL, 10LL);
			for (int i = 0; i < samples_per_frame
				&& m_Raytracer.get_sample_count() < m_Raytracer.export_samples; ++i) {
				m_Raytracer.on_update(me::get_registry(), m_EditorCamera, m_EditorCameraTransform);
			}

			if (m_Raytracer.get_sample_count() >= m_Raytracer.export_samples) {
				if (m_Raytracer.export_to_png(m_ExportPath))
					ui::toast(ui::ToastKind::Success, "Render saved: " + std::filesystem::path(m_ExportPath).filename().string());
				finish_export();
				ImGui::CloseCurrentPopup();
			}

			ImGui::Spacing();
			if (ui::button("Cancel", ui::Kind::Secondary, ImVec2(340.0f * ui::ui_scale(), 0.0f))) {
				finish_export(); // no PNG written
				ImGui::CloseCurrentPopup();
			}

			ImGui::EndPopup();
		}

		// ==========================================
		// ANIMATION RENDER PROGRESS (frame-by-frame loop)
		// ==========================================
		if (m_IsRenderingAnim) ImGui::OpenPopup("Rendering Animation");
		if (ImGui::BeginPopupModal("Rendering Animation", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {

			auto finish_anim = [&]() {
				m_Raytracer.resize(m_PreviewW, m_PreviewH);
				m_Raytracer.preview_samples = m_ExportSavedPreviewSamples;
				m_Raytracer.accumulate = m_ExportSavedAccumulate;
				m_Raytracer.max_bounces = m_ExportSavedBounces;
				m_IsRenderingAnim = false;
				m_IsExporting = false;
			};

			float fps = (float)std::max(1, m_AnimFps);
			ImGui::TextColored(ui::col::accent_text, ICON_FA_FILM);
			ImGui::SameLine();
			ImGui::Text("Rendering %d frames at %d x %d", m_AnimTotalFrames, m_Raytracer.export_width, m_Raytracer.export_height);
			ImGui::Spacing();

			float frame_prog = m_AnimTotalFrames > 0 ? (float)m_AnimRenderFrame / (float)m_AnimTotalFrames : 0.0f;
			char frame_overlay[64];
			snprintf(frame_overlay, sizeof(frame_overlay), "Frame %d / %d  (t = %.2f s)", m_AnimRenderFrame + 1, m_AnimTotalFrames,
				std::min((float)m_AnimRenderFrame / fps, m_Animation.duration()));
			ImGui::ProgressBar(frame_prog, ImVec2(360.0f * ui::ui_scale(), 0.0f), frame_overlay);

			int done_samples = m_Raytracer.get_sample_count();
			float sample_prog = (float)done_samples / (float)m_Raytracer.export_samples;
			if (sample_prog > 1.0f) sample_prog = 1.0f;
			char sample_overlay[64];
			snprintf(sample_overlay, sizeof(sample_overlay), "%d / %d samples", done_samples, m_Raytracer.export_samples);
			ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ui::col::alpha(ui::col::accent, 0.55f));
			ImGui::ProgressBar(sample_prog, ImVec2(360.0f * ui::ui_scale(), 0.0f), sample_overlay);
			ImGui::PopStyleColor();

			// Same adaptive pacing as the PNG export: constant work per UI frame.
			long long px = (long long)m_Raytracer.export_width * (long long)m_Raytracer.export_height;
			int spf = (int)std::clamp(4'000'000LL / std::max(1LL, px), 1LL, 10LL);
			for (int i = 0; i < spf
				&& m_Raytracer.get_sample_count() < m_Raytracer.export_samples; ++i) {
				m_Raytracer.on_update(me::get_registry(), m_EditorCamera, m_EditorCameraTransform);
			}

			// Frame converged -> save it, move the playhead to the next frame.
			if (m_Raytracer.get_sample_count() >= m_Raytracer.export_samples) {
				char frame_name[64];
				snprintf(frame_name, sizeof(frame_name), "frame_%04d.png", m_AnimRenderFrame + 1);
				if (!m_Raytracer.export_to_png((std::filesystem::path(m_AnimOutDir) / frame_name).string())) {
					// Frames can't be written (folder gone, disk full): stop rather
					// than render the rest for nothing.
					me::logger::error("Animation render stopped: frame " + std::to_string(m_AnimRenderFrame + 1)
						+ " could not be saved.");
					finish_anim();
					ImGui::CloseCurrentPopup();
				} else if (++m_AnimRenderFrame >= m_AnimTotalFrames) {
					me::logger::info("Animation rendered to: " + m_AnimOutDir);
					me::logger::info("Join it with: ffmpeg -framerate " + std::to_string(m_AnimFps)
						+ " -i frame_%04d.png -c:v libx264 -pix_fmt yuv420p out.mp4");
					ui::toast(ui::ToastKind::Success, "Animation rendered: " + std::to_string(m_AnimTotalFrames)
						+ " frames in " + m_AnimOutDir);
					finish_anim();
					ImGui::CloseCurrentPopup();
				} else {
					float t = std::min((float)m_AnimRenderFrame / fps, m_Animation.duration());
					apply_animation_at(t);
				}
			}

			ImGui::Spacing();
			if (ui::button("Cancel", ui::Kind::Secondary, ImVec2(360.0f * ui::ui_scale(), 0.0f))) {
				me::logger::info("Animation render cancelled. Finished frames kept in: " + m_AnimOutDir);
				finish_anim();
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
	}

} // namespace editor
