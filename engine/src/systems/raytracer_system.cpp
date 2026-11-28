#include "mini-engine-raylib/systems/raytracer_system.hpp"
#include "mini-engine-raylib/render/raytracing_math.hpp"

#include <mini-engine-raylib/core/logger.hpp>
#include <mini-engine-raylib/core/file_system.hpp>

#include <rlgl.h>
#include <raymath.h>

#include <algorithm>
#include <cmath>
#include <execution>
#include <numeric>
#include <string>
#include <vector>

namespace me::systems {

	namespace {
		// Uniformly samples a direction within the cone of half-angle acos(cos_max)
		// around `dir`. cos_max == 1 returns `dir` exactly (a hard, point-like sample);
		// smaller cos_max widens the cone, which softens shadows as samples accumulate.
		Vector3 sample_cone(const Vector3& dir, float cos_max, uint32_t& seed) {
			float r1 = me::raytracing::random_float(seed);
			float r2 = me::raytracing::random_float(seed);
			float cos_t = 1.0f - r1 * (1.0f - cos_max);
			float sin_t = std::sqrt(std::max(0.0f, 1.0f - cos_t * cos_t));
			float phi = 2.0f * PI * r2;
			Vector3 a = (std::abs(dir.x) > 0.9f) ? Vector3{ 0.0f, 1.0f, 0.0f } : Vector3{ 1.0f, 0.0f, 0.0f };
			Vector3 u = Vector3Normalize(Vector3CrossProduct(dir, a));
			Vector3 v = Vector3CrossProduct(dir, u);
			Vector3 s = Vector3Add(
				Vector3Add(Vector3Scale(u, std::cos(phi) * sin_t), Vector3Scale(v, std::sin(phi) * sin_t)),
				Vector3Scale(dir, cos_t));
			return Vector3Normalize(s);
		}

		// PCG hash (same as pcg_hash in raytracer.comp). Seeds hash the frame
		// instead of adding frame * constant: with an additive seed, pixel
		// i + constant at sample f replays pixel i's sample f + 1, so pairs of
		// pixels shared all but one of their random sequences.
		uint32_t pcg_mix(uint32_t v) {
			uint32_t state = v * 747796405u + 2891336453u;
			uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
			return (word >> 22u) ^ word;
		}

		// glMemoryBarrier isn't wrapped by rlgl: load it once through rlgl's loader.
#if defined(_WIN32)
#define ME_GL_APIENTRY __stdcall
#else
#define ME_GL_APIENTRY
#endif
		using GlMemoryBarrierFn = void (ME_GL_APIENTRY*)(unsigned int);
		constexpr unsigned int kGlTextureFetchBarrierBit = 0x00000008;
		constexpr unsigned int kGlShaderImageAccessBarrierBit = 0x00000020;
		constexpr unsigned int kGlTextureUpdateBarrierBit = 0x00000100;

		// Makes the compute shader's image writes visible to what reads them
		// next: the following sample's imageLoad of the running sum, the UI
		// sampling the output texture, and exports reading it back. Without it
		// the order is undefined by the GL spec (it merely happens to work on
		// some drivers).
		void image_writes_barrier() {
			static const GlMemoryBarrierFn barrier = []() {
				auto fn = reinterpret_cast<GlMemoryBarrierFn>(rlGetProcAddress("glMemoryBarrier"));
				if (!fn) me::logger::warn("glMemoryBarrier unavailable: GPU samples may read stale data");
				return fn;
			}();
			if (barrier) barrier(kGlShaderImageAccessBarrierBit | kGlTextureFetchBarrierBit | kGlTextureUpdateBarrierBit);
		}

		// The colour a debug view shows for the average of its samples (as
		// store_debug in raytracer.comp): normals as they are, since the colour
		// encodes the direction; the base colour with the image's gamma; counts
		// on the heat scale, `heat_scale` at the top.
		::Color debug_color(DebugView view, const Vector3& avg, float heat_scale) {
			Vector3 c = avg;
			if (view == DebugView::Albedo) {
				c = { std::sqrt(std::clamp(avg.x, 0.0f, 1.0f)), std::sqrt(std::clamp(avg.y, 0.0f, 1.0f)),
					std::sqrt(std::clamp(avg.z, 0.0f, 1.0f)) };
			} else if (view != DebugView::Normals) {
				c = me::raytracing::heat_color(avg.x / std::max(heat_scale, 1e-6f));
			}
			return ::Color{
				static_cast<unsigned char>(std::clamp(c.x, 0.0f, 1.0f) * 255.0f + 0.5f),
				static_cast<unsigned char>(std::clamp(c.y, 0.0f, 1.0f) * 255.0f + 0.5f),
				static_cast<unsigned char>(std::clamp(c.z, 0.0f, 1.0f) * 255.0f + 0.5f),
				255
			};
		}
	}

	RaytracerSystem::RaytracerSystem() {
		m_OutputTexture.id = 0;
	}

	RaytracerSystem::~RaytracerSystem() {
		on_stop();
	}

	void RaytracerSystem::on_start(int width, int height) {
		m_Width = width;
		m_Height = height;

		m_AccumulationBuffer.resize(width * height, { 0.0f, 0.0f, 0.0f });
		m_PixelData.resize(width * height, ::BLANK);

		Image img = GenImageColor(width, height, ::BLANK);
		m_OutputTexture = LoadTextureFromImage(img);
		UnloadImage(img);

		// BVH is built lazily on the first on_update call because the registry may not be fully populated at start time.
		m_FrameCount = 1;

		// Force render_realtime_frame to build on its first frame (the BVH/SSBOs
		// may be stale from a previous play/render session).
		m_RealtimeBuilt = false;

		// --- LOAD COMPUTE SHADER ---
		std::string compShaderSrc = me::fs::read_text("engine://shaders/raytracer.comp");

		if (!compShaderSrc.empty()) {
			unsigned int csId = rlLoadShader(compShaderSrc.c_str(), RL_COMPUTE_SHADER);
			m_ComputeShaderProgram = rlLoadShaderProgramCompute(csId);

			if (m_ComputeShaderProgram != 0) {
				cache_gpu_uniform_locations(m_ComputeShaderProgram, m_Loc);
				recreate_accum_texture();
				create_specular_lut();
				me::logger::info("Compute Shader compiled and linked successfully!");
			} else {
				me::logger::error("Failed to link compute shader program!");
			}
		} else {
			me::logger::error("Failed to load raytracer.comp!");
		}

		me::logger::info("Raytracer initialized at " + std::to_string(width) + "x" + std::to_string(height));
	}

	void RaytracerSystem::cache_gpu_uniform_locations(unsigned int program, GpuUniformLocs& l) {
		auto loc = [&](const char* name) { return rlGetLocationUniform(program, name); };
		l.cam_pos = loc("cam_pos");
		l.cam_fwd = loc("cam_fwd");
		l.cam_up = loc("cam_up");
		l.cam_right = loc("cam_right");
		l.cam_fov_scale = loc("cam_fov_scale");
		l.frame_count = loc("frame_count");
		l.total_frames = loc("total_frames");
		l.max_bounces = loc("max_bounces");
		l.row_offset = loc("row_offset");
		l.num_point_lights = loc("num_point_lights");
		l.num_dir_lights = loc("num_dir_lights");
		l.num_emitters = loc("num_emitters");
		l.ambient_strength = loc("ambient_strength");
		l.sky_horizon = loc("sky_horizon");
		l.sky_zenith = loc("sky_zenith");
		l.sky_intensity = loc("sky_intensity");
		l.exposure = loc("exposure");
		l.aperture = loc("aperture");
		l.focus_distance = loc("focus_distance");
		l.firefly_clamp = loc("firefly_clamp");
		l.soft_shadows = loc("soft_shadows");
		l.enable_reflections = loc("enable_reflections");
		l.enable_refraction = loc("enable_refraction");
		l.enable_indirect = loc("enable_indirect");
		l.specular_albedo_lut = loc("specular_albedo_lut");
		l.debug_view = loc("debug_view");
		l.debug_scale = loc("debug_scale");
	}

	bool RaytracerSystem::ensure_debug_program(DebugView view) {
		DebugProgram& p = m_DebugPrograms[debug_program_index(view)];
		if (p.id != 0) return true;
		if (p.failed || m_ComputeShaderProgram == 0) return false;

		// The shader's own source with the build's defines after its #version
		// line (#line keeps the compiler's line numbers those of the file).
		const char* defines = view == DebugView::Bounces
			? "#define DEBUG_VIEWS\n#line 2\n"
			: "#define DEBUG_VIEWS\n#define DEBUG_CAMERA_RAY\n#line 2\n";
		std::string src = me::fs::read_text("engine://shaders/raytracer.comp");
		const size_t eol = src.find('\n');
		if (eol != std::string::npos) {
			src.insert(eol + 1, defines);
			const unsigned int cs = rlLoadShader(src.c_str(), RL_COMPUTE_SHADER);
			if (cs != 0) p.id = rlLoadShaderProgramCompute(cs);
		}
		if (p.id == 0) {
			p.failed = true;
			me::logger::error("The compute shader's debug views build failed: the debug views render on the CPU");
			return false;
		}
		cache_gpu_uniform_locations(p.id, p.loc);
		return true;
	}

	void RaytracerSystem::create_specular_lut() {
		if (m_SpecularLutTexture != 0) return;
		const int n = me::raytracing::SPECULAR_LUT_SIZE;
		const float* table = me::raytracing::specular_albedo_table();
		std::vector<float> texels(static_cast<size_t>(n) * n * 4, 0.0f);
		for (int k = 0; k < n * n; ++k) {
			texels[k * 4 + 0] = table[k * 2 + 0]; // A
			texels[k * 4 + 1] = table[k * 2 + 1]; // B
		}
		m_SpecularLutTexture = rlLoadTexture(texels.data(), n, n, RL_PIXELFORMAT_UNCOMPRESSED_R32G32B32A32, 1);
		rlTextureParameters(m_SpecularLutTexture, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_LINEAR);
		rlTextureParameters(m_SpecularLutTexture, RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_LINEAR);
		rlTextureParameters(m_SpecularLutTexture, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
		rlTextureParameters(m_SpecularLutTexture, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);
	}

	void RaytracerSystem::recreate_accum_texture() {
		if (m_AccumTextureId != 0) {
			rlUnloadTexture(m_AccumTextureId);
			m_AccumTextureId = 0;
		}
		if (m_ComputeShaderProgram == 0) return;
		m_AccumTextureId = rlLoadTexture(nullptr, m_Width, m_Height, RL_PIXELFORMAT_UNCOMPRESSED_R32G32B32A32, 1);
	}

	void RaytracerSystem::on_stop() {
		if (m_OutputTexture.id != 0) {
			UnloadTexture(m_OutputTexture);
			m_OutputTexture.id = 0;
		}
		if (m_AccumTextureId != 0) {
			rlUnloadTexture(m_AccumTextureId);
			m_AccumTextureId = 0;
		}
		if (m_SpecularLutTexture != 0) {
			rlUnloadTexture(m_SpecularLutTexture);
			m_SpecularLutTexture = 0;
		}

		// Zeroed so the destructor's on_stop() doesn't delete it a second time
		// (by then the id may name another program, or the context be gone).
		if (m_ComputeShaderProgram != 0) {
			rlUnloadShaderProgram(m_ComputeShaderProgram);
			m_ComputeShaderProgram = 0;
		}
		for (DebugProgram& p : m_DebugPrograms) {
			if (p.id != 0) rlUnloadShaderProgram(p.id);
			p = DebugProgram{}; // the next on_start may manage a failed one
		}

		// Delete SSBOs from VRAM
		if (m_ssboNodes != 0) rlUnloadShaderBuffer(m_ssboNodes);
		if (m_ssboBlasNodes != 0) rlUnloadShaderBuffer(m_ssboBlasNodes);
		if (m_ssboTriangles != 0) rlUnloadShaderBuffer(m_ssboTriangles);
		if (m_ssboMaterials != 0) rlUnloadShaderBuffer(m_ssboMaterials);
		if (m_ssboPrimitives != 0) rlUnloadShaderBuffer(m_ssboPrimitives);
		if (m_ssboPointLights != 0) rlUnloadShaderBuffer(m_ssboPointLights);
		if (m_ssboDirLights != 0) rlUnloadShaderBuffer(m_ssboDirLights);
		if (m_ssboEmitters != 0) rlUnloadShaderBuffer(m_ssboEmitters);

		m_ssboNodes = 0;
		m_ssboBlasNodes = 0;
		m_ssboTriangles = 0;
		m_ssboMaterials = 0;
		m_ssboPrimitives = 0;
		m_ssboPointLights = 0;
		m_ssboDirLights = 0;
		m_ssboEmitters = 0;

		m_capNodes = m_capBlasNodes = m_capTriangles = m_capMaterials = m_capPrimitives = 0;
		m_capPointLights = m_capDirLights = m_capEmitters = 0;
		m_RealtimeBuilt = false;

		// The model geometry left VRAM with its buffers: the next flatten
		// rebuilds and uploads it.
		m_BlasModels.clear();
		m_BlasRoots.clear();
		m_GPUBlasNodes.clear();
		m_GPUTriangles.clear();
		m_BlasDirty = true;

		m_AccumulationBuffer.clear();
		m_PixelData.clear();
		m_ActiveRegistry = nullptr;
	}

	void RaytracerSystem::resize(int width, int height) {
		if (width < 1)  width = 1;
		if (height < 1) height = 1;

		if (m_OutputTexture.id != 0) {
			UnloadTexture(m_OutputTexture);
			m_OutputTexture.id = 0;
		}

		m_Width = width;
		m_Height = height;

		m_AccumulationBuffer.assign(width * height, Vector3{ 0.0f, 0.0f, 0.0f });
		m_PixelData.assign(width * height, ::BLANK);

		Image img = GenImageColor(width, height, ::BLANK);
		m_OutputTexture = LoadTextureFromImage(img);
		UnloadImage(img);
		recreate_accum_texture();

		m_FrameCount = 1;
	}

	void RaytracerSystem::reset_accumulation(me::Registry* registry) {
		m_FrameCount = 1;
		std::fill(m_AccumulationBuffer.begin(), m_AccumulationBuffer.end(),
			Vector3{ 0.0f, 0.0f, 0.0f });

		if (registry) {
			m_BVH.build(*registry);
			flatten_scene(*registry);
			upload_to_gpu();
		}
	}

	void RaytracerSystem::render_realtime_frame(me::Registry& registry, const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform) {
		// Borrow the progressive-accumulation machinery for an in-frame burst:
		// N samples accumulate, the frame is done, and the next frame starts
		// fresh because the scene has moved.
		const bool saved_accumulate = accumulate;
		const int  saved_target = preview_samples;
		const DebugView saved_view = debug_view;
		const int  samples = std::max(1, play_samples_per_frame);
		accumulate = true;
		preview_samples = samples;
		debug_view = DebugView::Image; // a game shows its image

		// With a locked pattern the per-pixel seed salt restarts identically
		// every frame (it still varies across the N samples *within* a frame),
		// so the residual noise reads as a fixed dither, not animated static.
		if (lock_noise_pattern) m_TotalFramesRendered = 0;

		// Rebuild the BVH + GPU buffers only when the scene content changed since
		// last frame. A camera-only move (or a paused game) reuses last frame's
		// structures — the camera is uploaded fresh per dispatch, not baked into
		// them — turning the most expensive part of the frame into a no-op.
		const uint64_t hash = scene_content_hash(registry);
		if (!m_RealtimeBuilt || hash != m_LastSceneHash) {
			m_BVH.build(registry);
			flatten_scene(registry);
			upload_to_gpu();
			m_LastSceneHash = hash;
			m_RealtimeBuilt = true;
		}

		// Clear the accumulation buffer for a fresh burst (does NOT rebuild the
		// scene — that's the conditional block above).
		reset_accumulation();

		for (int i = 0; i < samples; ++i)
			on_update(registry, camera, cam_transform);

		accumulate = saved_accumulate;
		preview_samples = saved_target;
		debug_view = saved_view;
	}

	bool RaytracerSystem::focus_on_ray(me::Registry& /*registry*/, const Vector3& origin, const Vector3& dir) {
		if (m_BVH.empty()) return false;

		Vector3 inv = {
			1.0f / (std::abs(dir.x) > 1e-8f ? dir.x : 1e-8f),
			1.0f / (std::abs(dir.y) > 1e-8f ? dir.y : 1e-8f),
			1.0f / (std::abs(dir.z) > 1e-8f ? dir.z : 1e-8f)
		};
		auto hit = m_BVH.traverse(origin, dir, inv, FLT_MAX);
		if (!hit) return false;

		focus_distance = hit->hit_distance;
		reset_accumulation(); // re-accumulate against the new focal plane
		me::logger::info("Focus distance set to " + std::to_string(focus_distance));
		return true;
	}

	me::raytracing::PathRecord RaytracerSystem::inspect_pixel(const me::components::CameraComponent& camera,
		const me::components::TransformComponent& cam_transform, int x, int y, int width, int height, int sample) {
		me::raytracing::PathRecord record;
		record.x = x;
		record.y = y;
		record.sample = std::max(0, sample);
		if (m_BVH.empty() || width < 1 || height < 1 || x < 0 || y < 0 || x >= width || y >= height) return record;

		// The seed and sub-pixel jitter of sample k in an accumulation that
		// starts from scratch, as on_update draws them.
		const uint32_t k = static_cast<uint32_t>(record.sample);
		const uint32_t frame_hash = pcg_mix(k + seed_salt * 1000003u);
		uint32_t seed = static_cast<uint32_t>(y * width + x) ^ frame_hash;
		const me::raytracing::Ray ray = generate_camera_ray(x, y, width, height, camera, cam_transform, k + 1, seed);
		record.radiance = trace_ray(ray, 0, seed, true, Vector3{ 1.0f, 1.0f, 1.0f }, &record);

		// The firefly clamp, as on_update applies it to every sample.
		record.clamped = record.radiance;
		if (firefly_clamp > 0.0f) {
			const float lum = 0.2126f * record.radiance.x + 0.7152f * record.radiance.y + 0.0722f * record.radiance.z;
			if (lum > firefly_clamp) record.clamped = Vector3Scale(record.radiance, firefly_clamp / lum);
		}
		return record;
	}

	RaytracerSystem::PixelProbe RaytracerSystem::probe_pixel(const me::components::CameraComponent& camera,
		const me::components::TransformComponent& cam_transform, int x, int y, int width, int height, int paths) {
		PixelProbe probe;
		if (m_BVH.empty() || width < 1 || height < 1 || x < 0 || y < 0 || x >= width || y >= height) return probe;

		// Sample k's camera ray in a fresh accumulation, as inspect_pixel draws it.
		const auto camera_ray = [&](int k, uint32_t& seed) {
			seed = static_cast<uint32_t>(y * width + x) ^ pcg_mix(static_cast<uint32_t>(k) + seed_salt * 1000003u);
			return generate_camera_ray(x, y, width, height, camera, cam_transform, static_cast<uint32_t>(k) + 1, seed);
		};

		// The first sample's camera ray: what it hits, and what that cost.
		uint32_t seed = 0;
		const me::raytracing::Ray ray = camera_ray(0, seed);
		const Vector3 inv_dir = {
			1.0f / (std::abs(ray.direction.x) > 1e-8f ? ray.direction.x : 1e-8f),
			1.0f / (std::abs(ray.direction.y) > 1e-8f ? ray.direction.y : 1e-8f),
			1.0f / (std::abs(ray.direction.z) > 1e-8f ? ray.direction.z : 1e-8f)
		};
		if (const auto hit = m_BVH.traverse(ray.origin, ray.direction, inv_dir, FLT_MAX, probe.cost)) {
			probe.hit = true;
			probe.entity = hit->entity;
			probe.distance = hit->hit_distance;
			probe.normal = hit->normal;
			probe.base_color = hit->base_color;
		}

		// The bounces of the first `paths` samples' paths (none asked: no tracing).
		probe.paths = std::max(0, paths);
		int bounces = 0;
		for (int k = 0; k < probe.paths; ++k) {
			const me::raytracing::Ray path_ray = camera_ray(k, seed);
			int rays = 0;
			trace_ray(path_ray, 0, seed, true, Vector3{ 1.0f, 1.0f, 1.0f }, nullptr, &rays);
			bounces += std::max(0, rays - 1);
		}
		if (probe.paths > 0) probe.bounces = static_cast<float>(bounces) / static_cast<float>(probe.paths);
		return probe;
	}

	void RaytracerSystem::prepare_cpu_scene(me::Registry& registry) {
		m_BVH.build(registry);
		flatten_scene(registry);
	}

	bool RaytracerSystem::export_to_png(const std::string& filepath) {
		if (current_backend == RenderBackend::GPU && m_OutputTexture.id != 0) {
			m_PixelData.resize(m_Width * m_Height);
			auto* pixels = (::Color*)rlReadTexturePixels(
				m_OutputTexture.id, m_Width, m_Height, RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
			if (pixels) {
				m_PixelData.assign(pixels, pixels + m_Width * m_Height);
				RL_FREE(pixels);
			}
		}

		Image img = {
			.data = m_PixelData.data(),
			.width = m_Width,
			.height = m_Height,
			.mipmaps = 1,
			.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8
		};
		if (!ExportImage(img, filepath.c_str())) {
			me::logger::error("Could not save the render to: " + filepath);
			return false;
		}
		me::logger::info("Raytrace image saved to: " + filepath);
		return true;
	}

	void RaytracerSystem::on_update(me::Registry& registry, const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform) {

		// Lazy BVH build: handles the case where on_start fired before the scene was populated, so reset_accumulation had no registry to work with.
		if (m_BVH.empty()) {
			m_BVH.build(registry);
			flatten_scene(registry);
			upload_to_gpu();
		}

		// Pin the registry as const for this frame — the trace loop is read-only.
		// Using a const pointer enforces that and prevents accidental writes from
		// any future code path inside trace_ray.
		m_ActiveRegistry = &registry;

		// Restart the accumulation when the camera moves: samples taken from another
		// viewpoint would smear into the image. The BVH is left untouched.
		const Vector3 eye = cam_transform.world_position();
		const Vector3 target = { camera.target.x, camera.target.y, camera.target.z };
		const Vector3 up = { camera.up.x, camera.up.y, camera.up.z };
		if (camera.fov != m_LastFov || !Vector3Equals(eye, m_LastEye) ||
			!Vector3Equals(target, m_LastTarget) || !Vector3Equals(up, m_LastUp)) {
			m_LastEye = eye;
			m_LastTarget = target;
			m_LastUp = up;
			m_LastFov = camera.fov;
			reset_accumulation();
		}

		if (!accumulate) {
			// Real-time noisy mode: reset pixel history every frame.
			// Reuse the existing BVH — no need to rebuild.
			// m_TotalFramesRendered keeps incrementing so the PCG seed and the
			// Halton jitter stay in sync even across accumulation resets.
			reset_accumulation();
		}

		if (accumulate && get_sample_count() >= preview_samples) {
			m_ActiveRegistry = nullptr;
			return; // We've reached target quality — let the CPU rest.
		}


		// The GPU renders the debug views with its debug build of the shader,
		// or leaves them to the CPU when that build failed.
		const DebugView view = debug_view;
		if (current_backend == RenderBackend::GPU && m_ComputeShaderProgram != 0 &&
			(view == DebugView::Image || ensure_debug_program(view))) {
			render_gpu_path(registry, camera, cam_transform);
		} else {
			std::vector<int> rows(m_Height);
			std::iota(rows.begin(), rows.end(), 0);
			const uint32_t frame_hash = pcg_mix(static_cast<uint32_t>(m_TotalFramesRendered) + seed_salt * 1000003u);
			const float heat_scale = debug_scale();

			std::for_each(std::execution::par_unseq, rows.begin(), rows.end(), [&](int y) {
				for (int x = 0; x < m_Width; ++x) {
					int index = y * m_Width + x;

					uint32_t seed = static_cast<uint32_t>(y * m_Width + x) ^ frame_hash;

					// Generate the QMC anti-aliased camera ray.
					// m_FrameCount drives the Halton sequence (starts at 1, never 0,
					// which avoids the degenerate (0,0) sample at the pixel center).
					me::raytracing::Ray ray = generate_camera_ray(x, y, m_Width, m_Height, camera, cam_transform, m_FrameCount, seed);

					// Trace and accumulate.
					Vector3 light;
					if (view == DebugView::Image) {
						light = trace_ray(ray, 0, seed);

						// Firefly clamp: cap one sample's brightness so rare ultra-bright paths
						// don't leave permanent noise specks (0 disables).
						if (firefly_clamp > 0.0f) {
							float lum = 0.2126f * light.x + 0.7152f * light.y + 0.0722f * light.z;
							if (lum > firefly_clamp) {
								float s = firefly_clamp / lum;
								light.x *= s; light.y *= s; light.z *= s;
							}
						}
					} else {
						light = debug_sample(view, ray, seed);
					}

					m_AccumulationBuffer[index].x += light.x;
					m_AccumulationBuffer[index].y += light.y;
					m_AccumulationBuffer[index].z += light.z;

					Vector3 avg = {
						m_AccumulationBuffer[index].x / static_cast<float>(m_FrameCount),
						m_AccumulationBuffer[index].y / static_cast<float>(m_FrameCount),
						m_AccumulationBuffer[index].z / static_cast<float>(m_FrameCount)
					};

					if (view != DebugView::Image) {
						m_PixelData[index] = debug_color(view, avg, heat_scale);
						continue;
					}

					// ---- Tonemapping (ACES Filmic) ----
					avg.x *= exposure;
					avg.y *= exposure;
					avg.z *= exposure;

					const float a = 2.51f, b = 0.03f, c = 2.43f, d = 0.59f, e = 0.14f;
					avg.x = (avg.x * (a * avg.x + b)) / (avg.x * (c * avg.x + d) + e);
					avg.y = (avg.y * (a * avg.y + b)) / (avg.y * (c * avg.y + d) + e);
					avg.z = (avg.z * (a * avg.z + b)) / (avg.z * (c * avg.z + d) + e);

					// ---- Gamma correction (approx γ 2.2 via sqrt) ----
					avg.x = std::sqrt(std::max(0.0f, avg.x));
					avg.y = std::sqrt(std::max(0.0f, avg.y));
					avg.z = std::sqrt(std::max(0.0f, avg.z));

					// Round to nearest, as the GPU's store to its rgba8 image does.
					m_PixelData[index] = ::Color{
						static_cast<unsigned char>(std::clamp(avg.x, 0.0f, 1.0f) * 255.0f + 0.5f),
						static_cast<unsigned char>(std::clamp(avg.y, 0.0f, 1.0f) * 255.0f + 0.5f),
						static_cast<unsigned char>(std::clamp(avg.z, 0.0f, 1.0f) * 255.0f + 0.5f),
						255
					};
				}
				});

			// CPU path: upload the pixel buffer to the texture.
			UpdateTexture(m_OutputTexture, m_PixelData.data());
		}
		// GPU path writes directly into m_OutputTexture via compute shader — no upload needed.

		if (accumulate) m_FrameCount++;
		m_TotalFramesRendered++;

		m_ActiveRegistry = nullptr;
	}

	me::raytracing::Ray RaytracerSystem::generate_camera_ray(
		int x, int y, int width, int height,
		const me::components::CameraComponent& camera,
		const me::components::TransformComponent& cam_transform,
		uint32_t frame_count, uint32_t& seed) {

		// Halton(base-2) for X, Halton(base-3) for Y.
		// frame_count starts at 1, so we never evaluate the degenerate (0, 0)
		// sample — which would always land exactly at the pixel centre and
		// produce structured aliasing instead of smooth convergence.
		float jitter_x = me::raytracing::halton(frame_count, 2) - 0.5f;
		float jitter_y = me::raytracing::halton(frame_count, 3) - 0.5f;

		float ndc_x = (2.0f * (x + 0.5f + jitter_x) / static_cast<float>(width)) - 1.0f;
		float ndc_y = 1.0f - (2.0f * (y + 0.5f + jitter_y) / static_cast<float>(height));

		float aspect = static_cast<float>(width) / static_cast<float>(height);
		float scale = std::tan((camera.fov * 0.5f) * DEG2RAD);

		float vx = ndc_x * aspect * scale;
		float vy = ndc_y * scale;

		// World-space eye (a child camera's `position` is parent-relative).
		Vector3 eye = cam_transform.world_position();

		Vector3 fwd = Vector3Normalize(Vector3Subtract({ camera.target.x, camera.target.y, camera.target.z }, eye));
		Vector3 up = Vector3Normalize({ camera.up.x, camera.up.y, camera.up.z });
		Vector3 right = Vector3Normalize(Vector3CrossProduct(fwd, up));
		Vector3 true_up = Vector3CrossProduct(right, fwd);

		Vector3 dir = Vector3Normalize({
			fwd.x + right.x * vx + true_up.x * vy,
			fwd.y + right.y * vx + true_up.y * vy,
			fwd.z + right.z * vx + true_up.z * vy
			});

		// Pinhole camera unless an aperture is set.
		if (aperture <= 0.0f)
			return { eye, dir };

		// Depth of field: jitter the ray origin over a lens disk and re-aim it at the
		// focal plane, so points off that plane blur. Accumulation averages it into bokeh.
		// The lens sample MUST be per-pixel (random_float(seed)) — using a per-frame
		// value would render every pixel through the same lens point each frame, making
		// the whole image lurch around between frames instead of blurring smoothly.
		Vector3 focal_point = Vector3Add(eye, Vector3Scale(dir, focus_distance));
		float lens_r = aperture * std::sqrt(me::raytracing::random_float(seed));
		float lens_a = 2.0f * PI * me::raytracing::random_float(seed);
		Vector3 lens_offset = Vector3Add(Vector3Scale(right, std::cos(lens_a) * lens_r), Vector3Scale(true_up, std::sin(lens_a) * lens_r));
		Vector3 new_origin = Vector3Add(eye, lens_offset);
		return { new_origin, Vector3Normalize(Vector3Subtract(focal_point, new_origin)) };
	}

	Vector3 RaytracerSystem::sky_color(const Vector3& dir) const {
		// Horizon-to-zenith gradient, scaled by the master intensity.
		// Mirrors sample_sky() in raytracer.comp so both backends match.
		float t = 0.5f * (dir.y + 1.0f);
		return Vector3{
			((1.0f - t) * sky_horizon_color.x + t * sky_zenith_color.x) * sky_intensity,
			((1.0f - t) * sky_horizon_color.y + t * sky_zenith_color.y) * sky_intensity,
			((1.0f - t) * sky_horizon_color.z + t * sky_zenith_color.z) * sky_intensity
		};
	}

	Vector3 RaytracerSystem::shadow_transmittance(const Vector3& origin, const Vector3& dir, float max_t) {
		const Vector3 inv = {
			1.0f / (std::abs(dir.x) > 1e-8f ? dir.x : 1e-8f),
			1.0f / (std::abs(dir.y) > 1e-8f ? dir.y : 1e-8f),
			1.0f / (std::abs(dir.z) > 1e-8f ? dir.z : 1e-8f)
		};

		// Any opaque surface on the way blocks the light, nearest or not, and an
		// any-hit query finds one without sorting the hits. Only a ray that
		// crosses glass, and nothing opaque, needs the walk below.
		bool glass = false;
		if (m_BVH.occluded(origin, dir, inv, max_t, glass)) return { 0.0f, 0.0f, 0.0f };
		if (!glass) return { 1.0f, 1.0f, 1.0f };

		Vector3 trans = { 1.0f, 1.0f, 1.0f };
		Vector3 o = origin;
		float remaining = max_t;

		// Walks the ray surface-by-surface: an opaque hit blocks fully (returns 0);
		// each glass interface loses light to Fresnel reflection (grazing rays
		// reflect away → the rim of a glass shadow darkens, even for clear glass);
		// each interior segment absorbs by Beer–Lambert, exp(-σ·d) == pow(color, d),
		// so tinted glass shadows scale with thickness. Mirrors the GPU backend.
		for (int k = 0; k < 8; ++k) {
			auto hit = m_BVH.traverse(o, dir, inv, remaining);
			if (!hit) break; // nothing more in the way → the light is reached

			if (hit->transmission <= 0.0f) return { 0.0f, 0.0f, 0.0f }; // opaque blocker

			// Fresnel loss at the interface (Schlick r0 is symmetric in ior vs 1/ior).
			float cos_i = std::abs(Vector3DotProduct(dir, hit->normal));
			float f = 1.0f - me::raytracing::reflectance(cos_i, hit->ior);
			trans.x *= f; trans.y *= f; trans.z *= f;

			// A back-face hit means the segment just crossed was inside the glass.
			// tint_strength scales the absorption density (0 = always clear).
			if (!hit->front_face) {
				float d = hit->hit_distance * hit->tint_strength;
				trans.x *= std::pow(std::max(hit->base_color.x, 0.001f), d);
				trans.y *= std::pow(std::max(hit->base_color.y, 0.001f), d);
				trans.z *= std::pow(std::max(hit->base_color.z, 0.001f), d);
			}

			if (std::max({ trans.x, trans.y, trans.z }) < 0.01f) return { 0.0f, 0.0f, 0.0f };

			remaining -= (hit->hit_distance + 0.001f);
			if (remaining <= 0.001f) break;
			o = Vector3Add(hit->hit_point, Vector3Scale(dir, 0.001f));
		}
		return trans;
	}

	Vector3 RaytracerSystem::direct_light(const me::raytracing::Shading& s, const Vector3& shadow_origin, uint32_t& seed,
		std::vector<me::raytracing::ShadowSample>* shadows) {
		using namespace me::raytracing;
		Vector3 direct = { 0.0f, 0.0f, 0.0f };
		// Adds one light sample's contribution (and records it for the inspector).
		const auto add = [&](ShadowSample::Light light, int index, const Vector3& dir, float length,
			const Vector3& vis, const Vector3& radiance) {
			direct.x += radiance.x;
			direct.y += radiance.y;
			direct.z += radiance.z;
			if (shadows) shadows->push_back({ light, index, shadow_origin, dir, length, vis, radiance });
		};

		// Each light sample is weighted by the BRDF toward the viewer. Point and
		// directional lights, which no bounce ray can hit, are reflected through
		// a specular lobe at least SHARP_ALPHA wide; emitters skip a sharp lobe,
		// whose reflection of them comes from the bounce ray instead. A sample the
		// BRDF doesn't reflect costs no shadow ray.
		const float light_alpha = std::max(s.alpha, SHARP_ALPHA);
		const float emitter_alpha = s.sharp ? 0.0f : s.alpha;

		// The lights come from the same flattened lists the GPU reads (world
		// position, linear colour, direction toward the light), built with the
		// BVH, so no shading point walks the registry or converts a colour.

		// ---- Point lights: sample a disk of `radius` for soft shadows; 1/d² falloff ----
		int light_index = -1;
		for (const auto& l : m_GPUPointLights) {
			++light_index;
			const Vector3& lcolor = l.color;
			const Vector3& light_pos = l.position;
			Vector3 to_l = Vector3Subtract(light_pos, shadow_origin);
			float   center_dist = Vector3Length(to_l);
			if (center_dist < 1e-4f) continue;
			Vector3 ldir_c = Vector3Scale(to_l, 1.0f / center_dist);

			// Soft: jitter the sample over the light's disk. Hard: aim at the
			// center (deterministic → noise-free, crisp shadow edge).
			Vector3 sample_pos = light_pos;
			if (enable_soft_shadows) {
				Vector3 a = (std::abs(ldir_c.x) > 0.9f) ? Vector3{ 0.0f, 1.0f, 0.0f } : Vector3{ 1.0f, 0.0f, 0.0f };
				Vector3 u = Vector3Normalize(Vector3CrossProduct(ldir_c, a));
				Vector3 vv = Vector3CrossProduct(ldir_c, u);
				float   rr = l.radius * std::sqrt(random_float(seed));
				float   phi = 2.0f * PI * random_float(seed);
				sample_pos = Vector3Add(light_pos,
					Vector3Add(Vector3Scale(u, std::cos(phi) * rr), Vector3Scale(vv, std::sin(phi) * rr)));
			}

			Vector3 lvec = Vector3Subtract(sample_pos, shadow_origin);
			float   ldist = Vector3Length(lvec);
			Vector3 ldir = Vector3Scale(lvec, 1.0f / ldist);
			float   ndotl = std::max(0.0f, Vector3DotProduct(s.n, ldir));
			if (ndotl <= 0.0f) continue;
			const Vector3 f = brdf_eval(s, ldir, light_alpha);
			if (f.x + f.y + f.z <= 0.0f) continue;

			Vector3 vis = shadow_transmittance(shadow_origin, ldir, ldist);
			float   falloff = 1.0f / std::max(ldist * ldist, 1e-4f);
			// The light's intensity is its irradiance at unit distance times pi:
			// a white Lambert surface facing it at that distance shows it as is.
			float   w = ndotl * l.intensity * falloff * PI;
			add(ShadowSample::Light::Point, light_index, ldir, ldist, vis,
				{ vis.x * lcolor.x * f.x * w, vis.y * lcolor.y * f.y * w, vis.z * lcolor.z * f.z * w });
		}

		// ---- Directional lights: cone-sample within `angular_radius` for soft shadows ----
		light_index = -1;
		for (const auto& dl : m_GPUDirLights) {
			++light_index;
			const Vector3& lcolor = dl.color;
			Vector3 ldir = enable_soft_shadows ? sample_cone(dl.direction, dl.cos_angular, seed) : dl.direction;
			float   ndotl = std::max(0.0f, Vector3DotProduct(s.n, ldir));
			if (ndotl <= 0.0f) continue;
			const Vector3 f = brdf_eval(s, ldir, light_alpha);
			if (f.x + f.y + f.z <= 0.0f) continue;

			Vector3 vis = shadow_transmittance(shadow_origin, ldir, FLT_MAX);
			const float w = ndotl * dl.intensity * PI;
			add(ShadowSample::Light::Directional, light_index, ldir, FLT_MAX, vis,
				{ vis.x * lcolor.x * f.x * w, vis.y * lcolor.y * f.y * w, vis.z * lcolor.z * f.z * w });
		}

		// ---- Emissive area lights (Next Event Estimation) ----
		// Each emitter is treated as a sphere light sampled at its center. Because
		// the sample point is deterministic (no RNG), this adds illumination from
		// glowing objects WITHOUT adding any noise — it converges instantly like
		// the point/directional lights do. The solid angle of the emitter's
		// bounding sphere drives a physically-plausible size/distance falloff.
		light_index = -1;
		for (const auto& em : m_GPUEmitters) {
			++light_index;
			Vector3 lvec = Vector3Subtract(em.position, shadow_origin);
			float   dist = Vector3Length(lvec);
			if (dist < 1e-4f) continue;
			Vector3 ldir_c = Vector3Scale(lvec, 1.0f / dist);

			// Solid angle subtended by a sphere of radius R seen from `dist`.
			float sin2 = std::min((em.radius * em.radius) / (dist * dist), 0.9999f);
			float cos_max = std::sqrt(1.0f - sin2);
			float omega = 2.0f * PI * (1.0f - cos_max);

			// Soft: aim at a random point inside the emitter's cone so the penumbra
			// softens as samples accumulate. Hard: aim at the center (no noise).
			Vector3 ldir = enable_soft_shadows ? sample_cone(ldir_c, cos_max, seed) : ldir_c;
			float   ndotl = std::max(0.0f, Vector3DotProduct(s.n, ldir));
			if (ndotl <= 0.0f) continue;
			const Vector3 f = brdf_eval(s, ldir, emitter_alpha);
			if (f.x + f.y + f.z <= 0.0f) continue;

			// Stop the shadow ray just before the emitter's near surface so it
			// doesn't register as an occluder of itself.
			float   shadow_max = dist - em.radius - 0.001f;
			Vector3 vis = { 1.0f, 1.0f, 1.0f };
			if (shadow_max > 0.001f) vis = shadow_transmittance(shadow_origin, ldir, shadow_max);

			// Radiance times the cone's solid angle: the cone sample's 1 / pdf.
			float w = ndotl * omega;
			add(ShadowSample::Light::Emitter, light_index, ldir, std::max(shadow_max, 0.0f), vis,
				{ vis.x * em.emission.x * f.x * w, vis.y * em.emission.y * f.y * w, vis.z * em.emission.z * f.z * w });
		}
		return direct;
	}

	Vector3 RaytracerSystem::debug_sample(DebugView view, const me::raytracing::Ray& ray, uint32_t& seed) {
		using namespace me::raytracing;
		if (view == DebugView::Bounces) {
			int rays = 0;
			trace_ray(ray, 0, seed, true, Vector3{ 1.0f, 1.0f, 1.0f }, nullptr, &rays);
			return { static_cast<float>(std::max(0, rays - 1)), 0.0f, 0.0f };
		}

		// The others look at the camera ray's nearest hit only.
		const Vector3 inv_dir = {
			1.0f / (std::abs(ray.direction.x) > 1e-8f ? ray.direction.x : 1e-8f),
			1.0f / (std::abs(ray.direction.y) > 1e-8f ? ray.direction.y : 1e-8f),
			1.0f / (std::abs(ray.direction.z) > 1e-8f ? ray.direction.z : 1e-8f)
		};
		BvhCost cost;
		const auto hit = m_BVH.traverse(ray.origin, ray.direction, inv_dir, FLT_MAX, cost);
		if (view == DebugView::BvhCost) return { static_cast<float>(cost.total()), 0.0f, 0.0f };
		if (!hit) return { 0.0f, 0.0f, 0.0f };
		if (view == DebugView::Normals)
			return { hit->normal.x * 0.5f + 0.5f, hit->normal.y * 0.5f + 0.5f, hit->normal.z * 0.5f + 0.5f };
		return hit->base_color;
	}

	Vector3 RaytracerSystem::trace_ray(const me::raytracing::Ray& ray, int depth, uint32_t& seed, bool allow_emissive,
		Vector3 throughput, me::raytracing::PathRecord* record, int* rays) {
		using namespace me::raytracing;

		// Hits 0..max_bounces are shaded, as in the GPU loop (bounce <= max_bounces):
		// "Max Bounces = N" means N bounces after the camera ray's hit.
		if (depth > max_bounces) {
			if (record) record->max_bounces = true;
			return { 0.0f, 0.0f, 0.0f };
		}
		if (rays) ++*rays;

		// The inspector's vertex for this ray, by index (deeper rays append theirs).
		size_t vi = 0;
		const auto vertex = [&]() -> PathVertex& { return record->vertices[vi]; };
		if (record) {
			vi = record->vertices.size();
			PathVertex v;
			v.ray_origin = ray.origin;
			v.ray_direction = ray.direction;
			v.throughput = throughput;
			record->vertices.push_back(v);
		}

		// Pre-compute 1/dir; guards against exact zeros to avoid inf*0 NaNs.
		Vector3 inv_dir = {
			1.0f / (std::abs(ray.direction.x) > 1e-8f ? ray.direction.x : 1e-8f),
			1.0f / (std::abs(ray.direction.y) > 1e-8f ? ray.direction.y : 1e-8f),
			1.0f / (std::abs(ray.direction.z) > 1e-8f ? ray.direction.z : 1e-8f)
		};

		// ==========================================
		// 1. PRIMARY HIT via BVH
		// ==========================================
		auto hit = m_BVH.traverse(ray.origin, ray.direction, inv_dir, FLT_MAX);

		if (!hit) {
			const Vector3 sky = sky_color(ray.direction);
			if (record) {
				vertex().hit = PathVertex::Hit::Sky;
				vertex().emitted = sky;
			}
			return sky;
		}

		// Mutable copy: refraction-disabled glass is rewritten to a matte solid.
		HitPayload p = *hit;
		if (!enable_refraction && p.transmission > 0.0f) {
			p.transmission = 0.0f;
			p.roughness = 1.0f;
		}
		Vector3 shadow_origin = Vector3Add(p.hit_point, Vector3Scale(p.normal, 0.001f));
		if (record) {
			PathVertex& v = vertex();
			v.position = p.hit_point;
			v.normal = p.normal;
			v.distance = p.hit_distance;
			v.entity = p.entity;
			v.base_color = p.base_color;
			v.roughness = p.roughness;
			v.metallic = p.metallic;
			v.transmission = p.transmission;
		}

		// ==========================================
		// 2. EMISSION — early out for light sources
		// ==========================================
		// Camera rays and specular/glass bounces "see" the emitter and show it
		// glowing. After a diffuse bounce, allow_emissive is false because Next
		// Event Estimation already added this emitter's contribution directly at
		// the previous surface — counting it again here would double the energy.
		if ((p.emission.x + p.emission.y + p.emission.z) > 0.0f) {
			const Vector3 e = allow_emissive ? p.emission : Vector3{ 0.0f, 0.0f, 0.0f };
			if (record) {
				vertex().hit = PathVertex::Hit::Emitter;
				vertex().emitted = e;
				vertex().counted = allow_emissive;
			}
			return e;
		}

		// --- RUSSIAN ROULETTE (Arvo & Kirk 1990, as in PBRT and Mitsuba) ---
		// The path continues with probability equal to the largest channel of its
		// throughput (the weight the light found further along would carry) and
		// the survivors are divided by it, which keeps the estimate unbiased.
		// Paths that can no longer add much light are cut, and the survivors keep
		// a weight of about 1. It starts after the third bounce, as in the GPU
		// loop: cutting earlier saves time but adds more noise than it saves.
		// This vertex's own light counts either way. Not with GI off: the paths
		// left are short mirror and glass chains, and the Lite preset is meant
		// to be noise-free.
		// Returns the factor that compensates the survivors, or 0 to stop.
		const auto roulette = [&](const Vector3& next_throughput) {
			if (depth < 3 || !enable_indirect) return 1.0f;
			const float p_continue = std::min(1.0f, std::max({ next_throughput.x, next_throughput.y, next_throughput.z }));
			if (p_continue >= 1.0f) return 1.0f;
			return random_float(seed) < p_continue ? 1.0f / p_continue : 0.0f;
		};

		// ==========================================
		// 3. GLASS: Fresnel reflection or refraction, no direct light
		// ==========================================
		if (p.transmission > 0.0f) {
			// Beer–Lambert: tint accrues only while traveling INSIDE the glass (a
			// back-face hit means the segment just crossed was interior), so thick
			// tinted glass looks denser than thin. Entry hits add no tint — their
			// energy split is handled by the Fresnel reflect/refract below.
			Vector3 weight = { 1.0f, 1.0f, 1.0f };
			if (!p.front_face) {
				float d = p.hit_distance * p.tint_strength;
				weight.x = std::pow(std::max(p.base_color.x, 0.001f), d);
				weight.y = std::pow(std::max(p.base_color.y, 0.001f), d);
				weight.z = std::pow(std::max(p.base_color.z, 0.001f), d);
			}

			float refraction_ratio = p.front_face ? (1.0f / p.ior) : p.ior;

			Vector3 unit_dir = Vector3Normalize(ray.direction);
			float   cos_theta = std::min(Vector3DotProduct(Vector3Scale(unit_dir, -1.0f), p.normal), 1.0f);
			float   sin_theta = std::sqrt(1.0f - cos_theta * cos_theta);

			bool cannot_refract = refraction_ratio * sin_theta > 1.0f;

			Vector3 bounce_dir;
			bool reflected = false;
			if (cannot_refract || reflectance(cos_theta, refraction_ratio) > random_float(seed)) {
				bounce_dir = Vector3Normalize(Vector3Reflect(unit_dir, p.normal));
				reflected = true;
			} else {
				bounce_dir = Vector3Normalize(refract(unit_dir, p.normal, refraction_ratio));
			}

			if (p.roughness > 0.0f) {
				bounce_dir = Vector3Normalize(Vector3Add(
					bounce_dir, Vector3Scale(random_unit_vector(seed), p.roughness)));
			}

			const Vector3 bounce_origin = Vector3DotProduct(bounce_dir, p.normal) < 0.0f
				? Vector3Subtract(p.hit_point, Vector3Scale(p.normal, 0.001f))
				: Vector3Add(p.hit_point, Vector3Scale(p.normal, 0.001f));

			const Vector3 next_throughput = { throughput.x * weight.x, throughput.y * weight.y, throughput.z * weight.z };
			const float survival = roulette(next_throughput);
			if (record) {
				PathVertex& v = vertex();
				v.hit = PathVertex::Hit::Glass;
				v.next = reflected ? PathVertex::Next::Reflect : PathVertex::Next::Refract;
				v.weight = weight;
				v.survival = survival > 0.0f ? 1.0f / survival : 0.0f;
				v.roulette_stop = survival == 0.0f;
			}
			if (survival == 0.0f) return { 0.0f, 0.0f, 0.0f };

			// Glass is specular: emitters seen through it or reflected in it count.
			Vector3 found = trace_ray({ bounce_origin, bounce_dir }, depth + 1, seed, true,
				Vector3Scale(next_throughput, survival), record, rays);
			return { found.x * weight.x * survival, found.y * weight.y * survival, found.z * weight.z * survival };
		}

		// ==========================================
		// 4. OPAQUE: GGX metallic-roughness BRDF
		// ==========================================
		const Shading s = make_shading(p.normal, Vector3Scale(Vector3Normalize(ray.direction), -1.0f),
			p.base_color, p.roughness, p.metallic);

		// Direct light, through the BRDF.
		Vector3 local = direct_light(s, shadow_origin, seed, record ? &vertex().shadows : nullptr);

		// Ambient fill (sky-derived, art-directable) on the diffuse part.
		Vector3 sky_amb = sky_color(p.normal);
		local.x += sky_amb.x * ambient_strength * s.diffuse.x;
		local.y += sky_amb.y * ambient_strength * s.diffuse.y;
		local.z += sky_amb.z * ambient_strength * s.diffuse.z;
		if (record) {
			vertex().hit = PathVertex::Hit::Surface;
			vertex().emitted = local;
		}

		// ==========================================
		// 5. BOUNCE (GI + reflections), gated by the feature toggles
		// ==========================================
		// Both on: a direction drawn from the BRDF, the specular lobe through
		// GGX's visible normals or the diffuse one by the cosine. Reflections off:
		// diffuse only. GI off: one mirror reflection, deterministic, so the Lite
		// preset stays noise-free; a blurred reflection can't be traced along one
		// direction, so it fades out with roughness instead. Both off (Flat): no
		// bounce; direct and ambient light still show.
		if (!enable_reflections && !enable_indirect) return local;

		Vector3 bounce_dir, weight;
		bool specular;
		const float p_spec = enable_reflections ? s.p_spec : 0.0f;
		if (!enable_indirect) {
			bounce_dir = Vector3Normalize(Vector3Reflect(ray.direction, p.normal));
			weight = Vector3Scale(s.spec_albedo, 1.0f - std::clamp(p.roughness, 0.0f, 1.0f));
			specular = true;
			if (std::max({ weight.x, weight.y, weight.z }) <= 0.0f) return local;
			if (record) vertex().next = PathVertex::Next::Mirror;
		} else if (!brdf_sample(s, p_spec, seed, bounce_dir, weight, specular)) {
			if (record) vertex().below_surface = true;
			return local; // drawn below the surface: the path ends
		} else if (record) {
			PathVertex& v = vertex();
			v.next = specular ? PathVertex::Next::Specular : PathVertex::Next::Diffuse;
			v.pdf = brdf_pdf(s, bounce_dir, specular ? 1.0f : 0.0f);
			v.p_spec = p_spec;
		}

		const Vector3 next_throughput = { throughput.x * weight.x, throughput.y * weight.y, throughput.z * weight.z };
		const float survival = roulette(next_throughput);
		if (record) {
			PathVertex& v = vertex();
			v.weight = weight;
			v.survival = survival > 0.0f ? 1.0f / survival : 0.0f;
			v.roulette_stop = survival == 0.0f;
		}
		if (survival == 0.0f) return local;

		// Emitters met by a sharp specular bounce count there; every other lobe
		// already took them through next event estimation (see direct_light).
		const bool next_allow_emissive = specular && s.sharp;
		Vector3 found = trace_ray({ shadow_origin, bounce_dir }, depth + 1, seed, next_allow_emissive,
			Vector3Scale(next_throughput, survival), record, rays);

		// ==========================================
		// 6. COMBINE
		// ==========================================
		return {
			local.x + found.x * weight.x * survival,
			local.y + found.y * weight.y * survival,
			local.z + found.z * weight.z * survival
		};
	}

	uint64_t RaytracerSystem::scene_content_hash(me::Registry& registry) const {
		// FNV-1a over the raw bytes of every component pool the BVH/flattener read.
		// Hashing whole struct arrays (rather than enumerating fields) is correct by
		// construction: any change to any field — position, material, light, or the
		// SET of entities (the sparse-set reorders on add/remove) — changes the hash.
		// A stale pointer in Transform's `children` vector can only cause a spurious
		// rebuild, never a missed one, so it's safe. Cheap: these are small structs,
		// not the model triangle soup (that lives in the asset cache, keyed by model).
		uint64_t h = 1469598103934665603ull; // FNV offset basis
		auto fold = [&h](const void* data, size_t bytes) {
			const unsigned char* p = static_cast<const unsigned char*>(data);
			for (size_t i = 0; i < bytes; ++i) { h ^= p[i]; h *= 1099511628211ull; }
			};
		// view<T>() iterates the T pool in its native (entity_map) order, so folding
		// each entity id + component struct is equivalent to the old whole-array
		// hash: still sensitive to any field change, the entity set, and reordering.
		auto hash_pool = [&](auto view) {
			size_t n = 0;
			for (auto [e, comp] : view) {
				fold(&e, sizeof(e));
				fold(&comp, sizeof(comp));
				++n;
			}
			fold(&n, sizeof(n));
			};
		using namespace me::components;
		hash_pool(registry.view<TransformComponent>());
		hash_pool(registry.view<Shape3DComponent>());
		hash_pool(registry.view<Model3DComponent>());
		hash_pool(registry.view<MaterialComponent>());
		hash_pool(registry.view<LightComponent>());
		hash_pool(registry.view<DirectionalLightComponent>());
		return h;
	}

	void RaytracerSystem::rebuild_model_geometry(me::Registry& registry) {
		// The models the scene uses, as (handle, BVH address) — the address
		// catches a model that was unloaded and loaded again under the same
		// handle. Sorted, so a top-level rebuild that only reorders the
		// entities doesn't count as a change.
		std::vector<std::pair<uint32_t, const void*>> models;
		for (auto [e, model] : registry.view<me::components::Model3DComponent>()) {
			(void)e;
			const auto* blas = me::assets::internal_get_model_bvh(model.model);
			if (!blas || blas->m_nodes.empty()) continue;
			models.push_back({ model.model.handle, blas });
		}
		// One entry per handle (the asset cache holds one model per handle).
		std::sort(models.begin(), models.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		models.erase(std::unique(models.begin(), models.end()), models.end());
		if (models == m_BlasModels) return;

		// Each model's BVH nodes and triangles, once, with its node and
		// triangle indices shifted to where it lands in the shared arrays.
		m_GPUBlasNodes.clear();
		m_GPUTriangles.clear();
		m_BlasRoots.clear();
		for (const auto& [handle, ptr] : models) {
			const auto* blas = static_cast<const me::raytracing::TriangleBVH*>(ptr);
			const int root = static_cast<int>(m_GPUBlasNodes.size());
			const uint32_t triangle_offset = static_cast<uint32_t>(m_GPUTriangles.size());
			m_BlasRoots[handle] = root;

			for (const auto& b_node : blas->m_nodes) {
				me::render::gpu::GPUNode gb_node;
				gb_node.bounds_min = b_node.bounds.min;
				gb_node.bounds_max = b_node.bounds.max;
				gb_node.count = b_node.triangle_count;
				gb_node.left_child = b_node.is_leaf()
					? b_node.first_triangle + triangle_offset           // into the shared triangle array
					: b_node.left_child + static_cast<uint32_t>(root);  // into the shared node array
				m_GPUBlasNodes.push_back(gb_node);
			}
			for (uint32_t j = 0; j < blas->m_triangle_indices.size(); ++j) {
				const auto& tri = blas->m_triangles[blas->m_triangle_indices[j]];
				me::render::gpu::GPUTriangle g_tri;
				g_tri.v0 = tri.v0; g_tri.v1 = tri.v1; g_tri.v2 = tri.v2;
				m_GPUTriangles.push_back(g_tri);
			}
		}
		m_BlasModels = std::move(models);
		m_BlasDirty = true;
	}

	void RaytracerSystem::flatten_scene(me::Registry& registry) {
		m_GPUNodes.clear();
		m_GPUMaterials.clear();
		m_GPUPrimitives.clear();
		m_GPUEmitters.clear();

		// Model geometry stays as it is unless the set of models changed.
		rebuild_model_geometry(registry);

		if (m_BVH.m_nodes.empty()) return;

		// ========================================================
		// 1. FLATTEN THE TOP-LEVEL BVH (TLAS)
		// ========================================================
		for (const auto& cpu_node : m_BVH.m_nodes) {
			me::render::gpu::GPUNode gpu_node;
			gpu_node.bounds_min = cpu_node.bounds.min;
			gpu_node.bounds_max = cpu_node.bounds.max;
			gpu_node.count = cpu_node.triangle_count;

			if (cpu_node.is_leaf()) {
				// Point directly to where the primitive will be in m_GPUPrimitives
				gpu_node.left_child = cpu_node.first_triangle_index;
			} else {
				gpu_node.left_child = cpu_node.left_child; // Point to next TLAS node
			}
			m_GPUNodes.push_back(gpu_node);
		}

		// ========================================================
		// 2. FLATTEN PRIMITIVES & MATERIALS (Sorted Order)
		// ========================================================
		for (uint32_t i = 0; i < m_BVH.m_prim_indices.size(); ++i) {
			uint32_t original_prim_idx = m_BVH.m_prim_indices[i];
			const auto& cpu_prim = m_BVH.m_prims[original_prim_idx];
			me::entity::entity_id e = cpu_prim.entity;

			me::render::gpu::GPUPrimitive gpu_prim{};
			gpu_prim.blas_root_index = -1; // Default to no BLAS

			auto* t = registry.try_get_component<me::components::TransformComponent>(e);
			auto* shape = registry.try_get_component<me::components::Shape3DComponent>(e);
			auto* model = registry.try_get_component<me::components::Model3DComponent>(e);
			auto* mat = registry.try_get_component<me::components::MaterialComponent>(e);

			// --- Setup Matrices ---
			if (t) {
				gpu_prim.inverse_model = MatrixInvert(t->model_matrix);
				gpu_prim.normal_matrix = MatrixTranspose(gpu_prim.inverse_model);
			}

			// --- Setup Material ---
			me::render::gpu::GPUMaterial gpu_mat{};
			if (mat) {
				gpu_mat.base_color = { std::pow(mat->albedo.r / 255.0f, 2.2f), std::pow(mat->albedo.g / 255.0f, 2.2f), std::pow(mat->albedo.b / 255.0f, 2.2f) };
				gpu_mat.roughness = mat->roughness;
				gpu_mat.metallic = mat->metallic;
				gpu_mat.emission = mat->emission_power;
				gpu_mat.transmission = mat->transmission;
				gpu_mat.ior = mat->ior;
				gpu_mat.tint_strength = mat->tint_strength;
			} else {
				me::Color base_col = shape ? shape->color : (model ? model->tint : me::Color::white);
				gpu_mat.base_color = { std::pow(base_col.r / 255.0f, 2.2f), std::pow(base_col.g / 255.0f, 2.2f), std::pow(base_col.b / 255.0f, 2.2f) };
				gpu_mat.roughness = 1.0f;
				gpu_mat.metallic = 0.0f;
				gpu_mat.emission = 0.0f;
				gpu_mat.transmission = 0.0f;
				gpu_mat.ior = 1.0f;
				gpu_mat.tint_strength = 1.0f;
			}
			gpu_prim.material_index = static_cast<int>(m_GPUMaterials.size());
			m_GPUMaterials.push_back(gpu_mat);

			// --- Collect emissive area lights (for Next Event Estimation) ---
			// Any object with a non-zero emission becomes a sphere light so it can
			// illuminate the rest of the scene. Infinite planes are skipped: their
			// bounding sphere would be enormous and behave like a sky-sized light.
			if (gpu_mat.emission > 0.0f && t) {
				bool is_plane = shape && shape->type == me::components::Shape3DComponent::Plane;
				if (!is_plane) {
					me::render::gpu::GPUEmitter em{};
					const auto& box = cpu_prim.aabb;
					em.position = box.centroid();

					if (shape && shape->type == me::components::Shape3DComponent::Sphere) {
						// Exact radius from the world box (the sphere's own scale would
						// miss a parent's); for an ellipsoid, its largest semi-axis.
						em.radius = 0.5f * std::max({ box.max.x - box.min.x, box.max.y - box.min.y, box.max.z - box.min.z });
					} else {
						// Cube / Model: bounding-sphere radius = half the AABB diagonal.
						Vector3 d = Vector3Subtract(box.max, box.min);
						em.radius = 0.5f * Vector3Length(d);
					}

					// Le = linear base color * emission power (already in gpu_mat).
					em.emission = {
						gpu_mat.base_color.x * gpu_mat.emission,
						gpu_mat.base_color.y * gpu_mat.emission,
						gpu_mat.base_color.z * gpu_mat.emission
					};
					m_GPUEmitters.push_back(em);
				}
			}

			// --- Setup Types & Models (BLAS) ---
			if (shape) {
				if (shape->type == me::components::Shape3DComponent::Sphere) gpu_prim.type = 0;
				else if (shape->type == me::components::Shape3DComponent::Plane) gpu_prim.type = 1;
				else if (shape->type == me::components::Shape3DComponent::Cube) gpu_prim.type = 2;
			} else if (model) {
				// A model points at its geometry in the shared model buffers
				// (rebuild_model_geometry); entities using the same model share it.
				gpu_prim.type = 3;
				if (auto it = m_BlasRoots.find(model->model.handle); it != m_BlasRoots.end())
					gpu_prim.blas_root_index = it->second;
			}

			m_GPUPrimitives.push_back(gpu_prim);
		}

		// ========================================================
		// 3. FLATTEN LIGHTS
		// ========================================================
		m_GPUPointLights.clear();
		m_GPUDirLights.clear();

		for (auto [e, l] : registry.view<me::components::LightComponent>()) {
			auto* lt = registry.try_get_component<me::components::TransformComponent>(e);
			if (!lt) continue;
			me::render::gpu::GPUPointLight gl{};
			gl.position = lt->world_position(); // a child light follows its parent
			gl.radius = l.radius;
			gl.color = { std::pow(l.color.r / 255.0f, 2.2f), std::pow(l.color.g / 255.0f, 2.2f), std::pow(l.color.b / 255.0f, 2.2f) };
			gl.intensity = l.intensity;
			m_GPUPointLights.push_back(gl);
		}

		for (auto [e, dl] : registry.view<me::components::DirectionalLightComponent>()) {
			auto* lt = registry.try_get_component<me::components::TransformComponent>(e);
			if (!lt) continue;
			float pitch = lt->rotation.x * DEG2RAD;
			float yaw = lt->rotation.y * DEG2RAD;
			Vector3 fwd = Vector3Normalize({ std::cos(pitch) * std::sin(yaw), -std::sin(pitch), std::cos(pitch) * std::cos(yaw) });
			me::render::gpu::GPUDirLight gd{};
			gd.direction = { -fwd.x, -fwd.y, -fwd.z }; // TOWARD the light
			gd.cos_angular = std::cos(dl.angular_radius * DEG2RAD);
			gd.color = { std::pow(dl.color.r / 255.0f, 2.2f), std::pow(dl.color.g / 255.0f, 2.2f), std::pow(dl.color.b / 255.0f, 2.2f) };
			gd.intensity = dl.intensity;
			m_GPUDirLights.push_back(gd);
		}

		// Flattening runs every frame in RT Play (and on every edit in Render
		// mode) — only log when the scene's shape actually changed, or the
		// console becomes an unreadable loop of identical lines.
		std::string summary = std::to_string(m_GPUNodes.size()) + " + " + std::to_string(m_GPUBlasNodes.size()) + " (model) Nodes, " +
			std::to_string(m_GPUTriangles.size()) + " Triangles, " +
			std::to_string(m_GPUPrimitives.size()) + " Prims, " +
			std::to_string(m_GPUPointLights.size()) + " PointLights, " +
			std::to_string(m_GPUDirLights.size()) + " DirLights, " +
			std::to_string(m_GPUEmitters.size()) + " Emitters.";
		if (summary != m_LastFlattenSummary) {
			m_LastFlattenSummary = summary;
			me::logger::info("GPU Buffers Flattened: " + summary);
		}
	}

	// Uploads `bytes` from `data` into an SSBO, updating it in place when the data
	// fits the current allocation and only reallocating (free + alloc) when it must
	// grow. The shader bounds every read by the uploaded counts / node indices, so
	// stale bytes past the used prefix in an over-sized buffer are never touched.
	static void upload_ssbo(unsigned int& ssbo, unsigned int& cap, const void* data, unsigned int bytes) {
		if (bytes == 0) bytes = 1; // SSBOs must be non-zero sized
		if (ssbo == 0 || bytes > cap) {
			if (ssbo != 0) rlUnloadShaderBuffer(ssbo);
			ssbo = rlLoadShaderBuffer(bytes, data, RL_DYNAMIC_DRAW);
			cap = bytes;
		} else {
			rlUpdateShaderBuffer(ssbo, data, bytes, 0);
		}
	}

	void RaytracerSystem::upload_to_gpu() {
		using namespace me::render::gpu;

		// Empty pools still need a 1-element buffer (a bound SSBO can't be zero
		// sized); the matching count uniform keeps the shader from reading it.
		GPUNode      dn{}; GPUTriangle dt{}; GPUMaterial dm{};
		GPUPrimitive dp{}; GPUPointLight dpl{}; GPUDirLight ddl{}; GPUEmitter de{};

		auto up = [](unsigned int& ssbo, unsigned int& cap, const auto& vec, const void* dummy, unsigned int dummy_size) {
			if (vec.empty()) upload_ssbo(ssbo, cap, dummy, dummy_size);
			else upload_ssbo(ssbo, cap, vec.data(), static_cast<unsigned int>(vec.size() * sizeof(vec[0])));
			};

		up(m_ssboNodes, m_capNodes, m_GPUNodes, &dn, sizeof(dn));
		// Model geometry: only when the set of models changed (or the buffers
		// were freed) — it is most of the data, and it doesn't move.
		if (m_BlasDirty || m_ssboBlasNodes == 0 || m_ssboTriangles == 0) {
			up(m_ssboBlasNodes, m_capBlasNodes, m_GPUBlasNodes, &dn, sizeof(dn));
			up(m_ssboTriangles, m_capTriangles, m_GPUTriangles, &dt, sizeof(dt));
			m_BlasDirty = false;
		}
		up(m_ssboMaterials, m_capMaterials, m_GPUMaterials, &dm, sizeof(dm));
		up(m_ssboPrimitives, m_capPrimitives, m_GPUPrimitives, &dp, sizeof(dp));
		up(m_ssboPointLights, m_capPointLights, m_GPUPointLights, &dpl, sizeof(dpl));
		up(m_ssboDirLights, m_capDirLights, m_GPUDirLights, &ddl, sizeof(ddl));
		up(m_ssboEmitters, m_capEmitters, m_GPUEmitters, &de, sizeof(de));
	}

	void RaytracerSystem::render_gpu_path(me::Registry& registry, const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform) {

		// The image's kernel, or the view's debug build (on_update made sure it exists).
		const bool debug = debug_view != DebugView::Image;
		const DebugProgram& dbg = m_DebugPrograms[debug_program_index(debug_view)];
		const GpuUniformLocs& loc = debug ? dbg.loc : m_Loc;
		rlEnableShader(debug ? dbg.id : m_ComputeShaderProgram);
		if (debug) {
			const int view = static_cast<int>(debug_view);
			const float scale = debug_scale();
			rlSetUniform(loc.debug_view, &view, RL_SHADER_UNIFORM_INT, 1);
			rlSetUniform(loc.debug_scale, &scale, RL_SHADER_UNIFORM_FLOAT, 1);
		}

		// 1. Send Camera Uniforms (locations cached once at shader load — see
		// cache_gpu_uniform_locations; this runs every frame in RT Play).
		float fov_scale = std::tan((camera.fov * 0.5f) * DEG2RAD);
		Vector3 eye = cam_transform.world_position(); // child cameras: world, not local
		Vector3 fwd = Vector3Normalize(Vector3Subtract({ camera.target.x, camera.target.y, camera.target.z }, eye));
		Vector3 up = Vector3Normalize({ camera.up.x, camera.up.y, camera.up.z });
		Vector3 right = Vector3Normalize(Vector3CrossProduct(fwd, up));
		Vector3 true_up = Vector3CrossProduct(right, fwd);
		int max_b = max_bounces; // keep GPU in sync with the CPU / UI setting

		rlSetUniform(loc.cam_pos, &eye, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(loc.cam_fwd, &fwd, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(loc.cam_up, &true_up, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(loc.cam_right, &right, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(loc.cam_fov_scale, &fov_scale, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(loc.frame_count, &m_FrameCount, RL_SHADER_UNIFORM_UINT, 1);
		// The shader hashes this into each pixel's seed; the salt shifts the streams.
		const uint32_t seed_frame = m_TotalFramesRendered + seed_salt * 1000003u;
		rlSetUniform(loc.total_frames, &seed_frame, RL_SHADER_UNIFORM_UINT, 1);
		rlSetUniform(loc.max_bounces, &max_b, RL_SHADER_UNIFORM_INT, 1);

		// 2. Bind SSBOs (binding numbers must match the shader)
		// (GL 4.3 guarantees only 8 SSBO bindings, 0-7: the model BVHs take 0.)
		rlBindShaderBuffer(m_ssboBlasNodes, 0);  // model BVHs
		rlBindShaderBuffer(m_ssboNodes, 1);      // top-level BVH
		rlBindShaderBuffer(m_ssboTriangles, 2);
		rlBindShaderBuffer(m_ssboMaterials, 3);
		rlBindShaderBuffer(m_ssboPrimitives, 4);
		rlBindShaderBuffer(m_ssboPointLights, 5);
		rlBindShaderBuffer(m_ssboDirLights, 6);
		rlBindShaderBuffer(m_ssboEmitters, 7);

		int num_point = (int)m_GPUPointLights.size();
		int num_dir = (int)m_GPUDirLights.size();
		int num_emit = (int)m_GPUEmitters.size();
		rlSetUniform(loc.num_point_lights, &num_point, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(loc.num_dir_lights, &num_dir, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(loc.num_emitters, &num_emit, RL_SHADER_UNIFORM_INT, 1);

		// Environment uniforms (sky gradient + ambient fill) — match the CPU path.
		rlSetUniform(loc.ambient_strength, &ambient_strength, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(loc.sky_horizon, &sky_horizon_color, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(loc.sky_zenith, &sky_zenith_color, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(loc.sky_intensity, &sky_intensity, RL_SHADER_UNIFORM_FLOAT, 1);

		// Camera / lens uniforms (tonemap exposure + depth of field).
		rlSetUniform(loc.exposure, &exposure, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(loc.aperture, &aperture, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(loc.focus_distance, &focus_distance, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(loc.firefly_clamp, &firefly_clamp, RL_SHADER_UNIFORM_FLOAT, 1);

		// Feature toggles (int 0/1) — must match the CPU integrator exactly.
		int soft = enable_soft_shadows ? 1 : 0;
		int refl = enable_reflections ? 1 : 0;
		int refr = enable_refraction ? 1 : 0;
		int indir = enable_indirect ? 1 : 0;
		rlSetUniform(loc.soft_shadows, &soft, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(loc.enable_reflections, &refl, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(loc.enable_refraction, &refr, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(loc.enable_indirect, &indir, RL_SHADER_UNIFORM_INT, 1);

		// 3. Bind the Output Texture
		// We tell OpenGL: "Take m_OutputTexture, and let the Compute Shader write directly into its memory!"
		rlBindImageTexture(m_OutputTexture.id, 0, m_OutputTexture.format, false);
		// ...and the float running sum it tonemaps from.
		rlBindImageTexture(m_AccumTextureId, 1, RL_PIXELFORMAT_UNCOMPRESSED_R32G32B32A32, false);
		// The specular albedo table, on a texture unit nothing else uses (the
		// rasterizer keeps its shadow map on 10).
		const int lut_unit = 12;
		rlActiveTextureSlot(lut_unit);
		rlEnableTexture(m_SpecularLutTexture);
		rlActiveTextureSlot(0);
		rlSetUniform(loc.specular_albedo_lut, &lut_unit, RL_SHADER_UNIFORM_INT, 1);

		// 4. DISPATCH — in horizontal row bands, never one giant dispatch.
		// A single full-image dispatch at export resolutions (with high bounce
		// counts) can run longer than the OS GPU watchdog allows (~2s on
		// Windows/TDR); the driver then resets and the GL context dies, which
		// kills the app. Banding keeps each dispatch short and preemptible.
		// The per-dispatch pixel budget shrinks as bounces rise, since the
		// per-pixel cost scales with them. Viewport-sized images still fit in
		// a single dispatch, so the interactive path is unchanged.
		int group_x = (int)std::ceil(m_Width / 8.0f);

		const int budget_px = 2'000'000 / std::max(1, max_bounces);
		int band_rows = std::max(1, budget_px / std::max(1, m_Width));
		band_rows = std::max(8, (band_rows / 8) * 8); // align to the 8x8 workgroup

		for (int y = 0; y < m_Height; y += band_rows) {
			int rows = std::min(band_rows, m_Height - y);
			rlSetUniform(loc.row_offset, &y, RL_SHADER_UNIFORM_INT, 1);
			rlComputeShaderDispatch(group_x, (unsigned int)std::ceil(rows / 8.0f), 1);
		}
		image_writes_barrier();

		rlDisableShader();
	}

} // namespace me::systems