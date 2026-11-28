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
				cache_gpu_uniform_locations();
				recreate_accum_texture();
				me::logger::info("Compute Shader compiled and linked successfully!");
			} else {
				me::logger::error("Failed to link compute shader program!");
			}
		} else {
			me::logger::error("Failed to load raytracer.comp!");
		}

		me::logger::info("Raytracer initialized at " + std::to_string(width) + "x" + std::to_string(height));
	}

	void RaytracerSystem::cache_gpu_uniform_locations() {
		auto loc = [&](const char* name) { return rlGetLocationUniform(m_ComputeShaderProgram, name); };
		m_Loc.cam_pos = loc("cam_pos");
		m_Loc.cam_fwd = loc("cam_fwd");
		m_Loc.cam_up = loc("cam_up");
		m_Loc.cam_right = loc("cam_right");
		m_Loc.cam_fov_scale = loc("cam_fov_scale");
		m_Loc.frame_count = loc("frame_count");
		m_Loc.total_frames = loc("total_frames");
		m_Loc.max_bounces = loc("max_bounces");
		m_Loc.row_offset = loc("row_offset");
		m_Loc.num_point_lights = loc("num_point_lights");
		m_Loc.num_dir_lights = loc("num_dir_lights");
		m_Loc.num_emitters = loc("num_emitters");
		m_Loc.ambient_strength = loc("ambient_strength");
		m_Loc.sky_horizon = loc("sky_horizon");
		m_Loc.sky_zenith = loc("sky_zenith");
		m_Loc.sky_intensity = loc("sky_intensity");
		m_Loc.exposure = loc("exposure");
		m_Loc.aperture = loc("aperture");
		m_Loc.focus_distance = loc("focus_distance");
		m_Loc.firefly_clamp = loc("firefly_clamp");
		m_Loc.soft_shadows = loc("soft_shadows");
		m_Loc.enable_reflections = loc("enable_reflections");
		m_Loc.enable_refraction = loc("enable_refraction");
		m_Loc.enable_indirect = loc("enable_indirect");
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

		// Zeroed so the destructor's on_stop() doesn't delete it a second time
		// (by then the id may name another program, or the context be gone).
		if (m_ComputeShaderProgram != 0) {
			rlUnloadShaderProgram(m_ComputeShaderProgram);
			m_ComputeShaderProgram = 0;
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
		const int  samples = std::max(1, play_samples_per_frame);
		accumulate = true;
		preview_samples = samples;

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


		if (current_backend == RenderBackend::GPU && m_ComputeShaderProgram != 0) {
			render_gpu_path(registry, camera, cam_transform);
		} else {
			std::vector<int> rows(m_Height);
			std::iota(rows.begin(), rows.end(), 0);
			const uint32_t frame_hash = pcg_mix(static_cast<uint32_t>(m_TotalFramesRendered) + seed_salt * 1000003u);

			std::for_each(std::execution::par_unseq, rows.begin(), rows.end(), [&](int y) {
				for (int x = 0; x < m_Width; ++x) {
					int index = y * m_Width + x;

					uint32_t seed = static_cast<uint32_t>(y * m_Width + x) ^ frame_hash;

					// Generate the QMC anti-aliased camera ray.
					// m_FrameCount drives the Halton sequence (starts at 1, never 0,
					// which avoids the degenerate (0,0) sample at the pixel center).
					me::raytracing::Ray ray = generate_camera_ray(x, y, m_Width, m_Height, camera, cam_transform, m_FrameCount, seed);

					// Trace and accumulate.
					Vector3 light = trace_ray(ray, 0, seed);

					// Firefly clamp: cap one sample's brightness so rare ultra-bright paths
					// don't leave permanent noise specks (0 disables).
					if (firefly_clamp > 0.0f) {
						float lum = 0.2126f * light.x + 0.7152f * light.y + 0.0722f * light.z;
						if (lum > firefly_clamp) {
							float s = firefly_clamp / lum;
							light.x *= s; light.y *= s; light.z *= s;
						}
					}

					m_AccumulationBuffer[index].x += light.x;
					m_AccumulationBuffer[index].y += light.y;
					m_AccumulationBuffer[index].z += light.z;

					Vector3 avg = {
						m_AccumulationBuffer[index].x / static_cast<float>(m_FrameCount),
						m_AccumulationBuffer[index].y / static_cast<float>(m_FrameCount),
						m_AccumulationBuffer[index].z / static_cast<float>(m_FrameCount)
					};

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

	Vector3 RaytracerSystem::direct_light(const me::raytracing::HitPayload& p, const Vector3& shadow_origin, uint32_t& seed) {
		using namespace me::raytracing;
		Vector3 direct = { 0.0f, 0.0f, 0.0f };

		// The lights come from the same flattened lists the GPU reads (world
		// position, linear colour, direction toward the light), built with the
		// BVH, so no shading point walks the registry or converts a colour.

		// ---- Point lights: sample a disk of `radius` for soft shadows; 1/d² falloff ----
		for (const auto& l : m_GPUPointLights) {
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
			float   ndotl = std::max(0.0f, Vector3DotProduct(p.normal, ldir));
			if (ndotl <= 0.0f) continue;

			Vector3 vis = shadow_transmittance(shadow_origin, ldir, ldist);
			float   falloff = 1.0f / std::max(ldist * ldist, 1e-4f);
			float   w = ndotl * l.intensity * falloff;
			direct.x += vis.x * lcolor.x * w;
			direct.y += vis.y * lcolor.y * w;
			direct.z += vis.z * lcolor.z * w;
		}

		// ---- Directional lights: cone-sample within `angular_radius` for soft shadows ----
		for (const auto& dl : m_GPUDirLights) {
			const Vector3& lcolor = dl.color;
			Vector3 ldir = enable_soft_shadows ? sample_cone(dl.direction, dl.cos_angular, seed) : dl.direction;
			float   ndotl = std::max(0.0f, Vector3DotProduct(p.normal, ldir));
			if (ndotl <= 0.0f) continue;

			Vector3 vis = shadow_transmittance(shadow_origin, ldir, FLT_MAX);
			direct.x += vis.x * lcolor.x * (ndotl * dl.intensity);
			direct.y += vis.y * lcolor.y * (ndotl * dl.intensity);
			direct.z += vis.z * lcolor.z * (ndotl * dl.intensity);
		}

		// ---- Emissive area lights (Next Event Estimation) ----
		// Each emitter is treated as a sphere light sampled at its center. Because
		// the sample point is deterministic (no RNG), this adds illumination from
		// glowing objects WITHOUT adding any noise — it converges instantly like
		// the point/directional lights do. The solid angle of the emitter's
		// bounding sphere drives a physically-plausible size/distance falloff.
		constexpr float INV_PI = 0.31830988618f;
		for (const auto& em : m_GPUEmitters) {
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
			float   ndotl = std::max(0.0f, Vector3DotProduct(p.normal, ldir));
			if (ndotl <= 0.0f) continue;

			// Stop the shadow ray just before the emitter's near surface so it
			// doesn't register as an occluder of itself.
			float   shadow_max = dist - em.radius - 0.001f;
			Vector3 vis = { 1.0f, 1.0f, 1.0f };
			if (shadow_max > 0.001f) vis = shadow_transmittance(shadow_origin, ldir, shadow_max);

			float w = ndotl * omega * INV_PI;
			direct.x += vis.x * em.emission.x * w;
			direct.y += vis.y * em.emission.y * w;
			direct.z += vis.z * em.emission.z * w;
		}
		return direct;
	}

	Vector3 RaytracerSystem::trace_ray(const me::raytracing::Ray& ray, int depth, uint32_t& seed, bool allow_emissive,
		Vector3 throughput) {
		using namespace me::raytracing;

		// Hits 0..max_bounces are shaded, as in the GPU loop (bounce <= max_bounces):
		// "Max Bounces = N" means N bounces after the camera ray's hit.
		if (depth > max_bounces)
			return { 0.0f, 0.0f, 0.0f };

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

		if (!hit) return sky_color(ray.direction);

		// Mutable copy: refraction-disabled glass is rewritten to a matte solid.
		HitPayload p = *hit;
		if (!enable_refraction && p.transmission > 0.0f) {
			p.transmission = 0.0f;
			p.roughness = 1.0f;
		}
		Vector3 shadow_origin = Vector3Add(p.hit_point, Vector3Scale(p.normal, 0.001f));

		// ==========================================
		// 2. EMISSION — early out for light sources
		// ==========================================
		// Camera rays and specular/glass bounces "see" the emitter and show it
		// glowing. After a diffuse bounce, allow_emissive is false because Next
		// Event Estimation already added this emitter's contribution directly at
		// the previous surface — counting it again here would double the energy.
		if ((p.emission.x + p.emission.y + p.emission.z) > 0.0f)
			return allow_emissive ? p.emission : Vector3{ 0.0f, 0.0f, 0.0f };

		// ==========================================
		// 3. DIRECT LIGHTING (Point + Directional + Emissive)
		// ==========================================
		// Direct light is purely diffuse: metals and perfect mirrors have no
		// diffuse part, so for them the light loops and their shadow rays are
		// skipped outright (as on the GPU).
		const float diffuse_w = p.roughness * (1.0f - p.metallic);
		Vector3 direct = { 0.0f, 0.0f, 0.0f };
		if (diffuse_w > 0.0f) {
			direct = direct_light(p, shadow_origin, seed);
			direct.x *= diffuse_w;
			direct.y *= diffuse_w;
			direct.z *= diffuse_w;
		}

		// ==========================================
		// 4. AMBIENT (sky-derived, art-directable)
		// ==========================================
		Vector3 sky_amb = sky_color(p.normal);
		Vector3 ambient = {
			sky_amb.x * ambient_strength * p.roughness,
			sky_amb.y * ambient_strength * p.roughness,
			sky_amb.z * ambient_strength * p.roughness
		};

		// ==========================================
		// 5. BOUNCE (GI + Reflections + Refractions)
		// ==========================================
		// Opaque scatter weights, gated by the feature toggles: specular strength
		// rises as roughness falls (mirrors), diffuse (GI) strength rises with
		// roughness (matte). A surface whose behaviour is disabled contributes no
		// bounce — so a matte surface with GI off stays matte (it does NOT become
		// a mirror), a mirror with reflections off stops reflecting, and Flat mode
		// skips all opaque bounces. Direct + ambient still show.
		if (p.transmission <= 0.0f) {
			float spec_w = enable_reflections ? (1.0f - p.roughness) : 0.0f;
			float diff_w = enable_indirect ? p.roughness : 0.0f;
			if (spec_w + diff_w <= 1e-4f) {
				return Vector3{
					p.base_color.x * (direct.x + ambient.x),
					p.base_color.y * (direct.y + ambient.y),
					p.base_color.z * (direct.z + ambient.z)
				};
			}
		}

		// ---- Continuation weight: what the light the bounce ray finds is
		// multiplied by at this vertex. It doesn't depend on the sampled
		// direction, so the roulette below can use it before sampling.
		Vector3 weight = { 1.0f, 1.0f, 1.0f };
		if (p.transmission > 0.0f) {
			// Beer–Lambert: tint accrues only while traveling INSIDE the glass (a
			// back-face hit means the segment just crossed was interior), so thick
			// tinted glass looks denser than thin. Entry hits add no tint — their
			// energy split is already handled by the Fresnel reflect/refract below.
			if (!p.front_face) {
				float d = p.hit_distance * p.tint_strength;
				weight.x = std::pow(std::max(p.base_color.x, 0.001f), d);
				weight.y = std::pow(std::max(p.base_color.y, 0.001f), d);
				weight.z = std::pow(std::max(p.base_color.z, 0.001f), d);
			}
		} else {
			// Weights gated by the toggles (match the skip test above): a disabled
			// end contributes nothing, so the bounce magnitude is correct even
			// though the single bounce ray goes one way. Cosine-weighted diffuse
			// sampling cancels the BRDF's 1/pi and the cosine term, so a matte
			// bounce carries the full albedo — the same fraction the direct term
			// uses. Anything less darkens indirect light.
			float sw = enable_reflections ? (1.0f - p.roughness) : 0.0f;
			float dw = enable_indirect ? p.roughness : 0.0f;
			float bw = sw + dw;
			// Only smooth plastics reflect pure white; everything else uses base_color.
			float white_blend = (1.0f - p.metallic) * (1.0f - p.roughness);
			weight.x = std::lerp(p.base_color.x, 1.0f, white_blend) * bw;
			weight.y = std::lerp(p.base_color.y, 1.0f, white_blend) * bw;
			weight.z = std::lerp(p.base_color.z, 1.0f, white_blend) * bw;
		}

		// --- RUSSIAN ROULETTE (Arvo & Kirk 1990, as in PBRT and Mitsuba) ---
		// The path continues with probability equal to the largest channel of its
		// throughput (the weight the light found further along would carry) and
		// the survivors are divided by it, which keeps the estimate unbiased.
		// Paths that can no longer add much light are cut, and the survivors keep
		// a weight of about 1. It starts after the third bounce, as in the GPU
		// loop: cutting earlier saves time but adds more noise than it saves.
		// This vertex's direct light counts either way.
		Vector3 next_throughput = { throughput.x * weight.x, throughput.y * weight.y, throughput.z * weight.z };
		float survival_p = 1.0f;
		if (depth >= 3) {
			float p_continue = std::min(1.0f, std::max({ next_throughput.x, next_throughput.y, next_throughput.z }));
			if (p_continue < 1.0f) {
				if (random_float(seed) >= p_continue) {
					return Vector3{
						p.base_color.x * (direct.x + ambient.x),
						p.base_color.y * (direct.y + ambient.y),
						p.base_color.z * (direct.z + ambient.z)
					};
				}
				survival_p = p_continue;
			}
		}

		Vector3 bounce_dir;
		Vector3 bounce_origin;

		// Whether the NEXT hit is allowed to add emitter surface radiance.
		// Glass/mirror-like bounces keep it true (you should see emitters through
		// and reflected in them); diffuse bounces set it false below so NEE owns
		// the direct emitter lighting and we don't double-count.
		bool next_allow_emissive = true;

		if (p.transmission > 0.0f) {
			// ---- Glass / Refraction path ----
			float refraction_ratio = p.front_face ? (1.0f / p.ior) : p.ior;

			Vector3 unit_dir = Vector3Normalize(ray.direction);
			float   cos_theta = std::min(Vector3DotProduct(Vector3Scale(unit_dir, -1.0f), p.normal), 1.0f);
			float   sin_theta = std::sqrt(1.0f - cos_theta * cos_theta);

			bool cannot_refract = refraction_ratio * sin_theta > 1.0f;

			if (cannot_refract || reflectance(cos_theta, refraction_ratio) > random_float(seed)) {
				bounce_dir = Vector3Normalize(Vector3Reflect(unit_dir, p.normal));
			} else {
				bounce_dir = Vector3Normalize(refract(unit_dir, p.normal, refraction_ratio));
			}

			if (p.roughness > 0.0f) {
				bounce_dir = Vector3Normalize(Vector3Add(
					bounce_dir, Vector3Scale(random_unit_vector(seed), p.roughness)));
			}

			if (Vector3DotProduct(bounce_dir, p.normal) < 0.0f)
				bounce_origin = Vector3Subtract(p.hit_point, Vector3Scale(p.normal, 0.001f));
			else
				bounce_origin = Vector3Add(p.hit_point, Vector3Scale(p.normal, 0.001f));

		} else {
			// ---- Opaque / Solid path ----
			// Reflection (specular) and GI (diffuse) are the two ends of one bounce
			// ray, blended by roughness. The direction is chosen by which feature
			// is enabled, so each stays correct on its own: with GI off the bounce
			// is a pure (deterministic) reflection — a matte surface just won't
			// bounce at all (its weight is zero, handled above) rather than turning
			// into a mirror.
			Vector3 reflect_dir = Vector3Normalize(Vector3Reflect(ray.direction, p.normal));
			Vector3 diffuse_dir = enable_indirect
				? Vector3Normalize(Vector3Add(p.normal, random_unit_vector(seed)))
				: reflect_dir;

			if (enable_reflections && enable_indirect)
				bounce_dir = Vector3Normalize(Vector3Lerp(reflect_dir, diffuse_dir, p.roughness));
			else if (enable_indirect)
				bounce_dir = diffuse_dir;   // reflections off → pure diffuse GI
			else
				bounce_dir = reflect_dir;   // GI off → pure mirror (no noise)

			if (Vector3DotProduct(bounce_dir, p.normal) < 0.0f)
				bounce_dir = enable_indirect ? diffuse_dir : reflect_dir;

			bounce_origin = Vector3Add(p.hit_point, Vector3Scale(p.normal, 0.001f));

			// A specular bounce may show emitters; a diffuse one already got them
			// via NEE. With GI off the bounce is always specular.
			next_allow_emissive = (p.roughness < 0.1f) || !enable_indirect;
		}

		// The path weight carried on includes the roulette's compensation, as in
		// the GPU loop, so deeper rolls see the same throughput there and here.
		const float inv_p = 1.0f / survival_p;
		Vector3 bounce_color = trace_ray({ bounce_origin, bounce_dir }, depth + 1, seed, next_allow_emissive,
			Vector3Scale(next_throughput, inv_p));

		// ---- Bounce contribution: the light found, times this vertex's weight,
		// compensated for the roulette ----
		Vector3 bounce = {
			bounce_color.x * weight.x * inv_p,
			bounce_color.y * weight.y * inv_p,
			bounce_color.z * weight.z * inv_p
		};

		// ==========================================
		// 6. COMBINE
		// ==========================================
		return Vector3{
			p.base_color.x * (direct.x + ambient.x) + bounce.x,
			p.base_color.y * (direct.y + ambient.y) + bounce.y,
			p.base_color.z * (direct.z + ambient.z) + bounce.z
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

		rlEnableShader(m_ComputeShaderProgram);

		// 1. Send Camera Uniforms (locations cached once at shader load — see
		// cache_gpu_uniform_locations; this runs every frame in RT Play).
		float fov_scale = std::tan((camera.fov * 0.5f) * DEG2RAD);
		Vector3 eye = cam_transform.world_position(); // child cameras: world, not local
		Vector3 fwd = Vector3Normalize(Vector3Subtract({ camera.target.x, camera.target.y, camera.target.z }, eye));
		Vector3 up = Vector3Normalize({ camera.up.x, camera.up.y, camera.up.z });
		Vector3 right = Vector3Normalize(Vector3CrossProduct(fwd, up));
		Vector3 true_up = Vector3CrossProduct(right, fwd);
		int max_b = max_bounces; // keep GPU in sync with the CPU / UI setting

		rlSetUniform(m_Loc.cam_pos, &eye, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(m_Loc.cam_fwd, &fwd, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(m_Loc.cam_up, &true_up, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(m_Loc.cam_right, &right, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(m_Loc.cam_fov_scale, &fov_scale, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(m_Loc.frame_count, &m_FrameCount, RL_SHADER_UNIFORM_UINT, 1);
		// The shader hashes this into each pixel's seed; the salt shifts the streams.
		const uint32_t seed_frame = m_TotalFramesRendered + seed_salt * 1000003u;
		rlSetUniform(m_Loc.total_frames, &seed_frame, RL_SHADER_UNIFORM_UINT, 1);
		rlSetUniform(m_Loc.max_bounces, &max_b, RL_SHADER_UNIFORM_INT, 1);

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
		rlSetUniform(m_Loc.num_point_lights, &num_point, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(m_Loc.num_dir_lights, &num_dir, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(m_Loc.num_emitters, &num_emit, RL_SHADER_UNIFORM_INT, 1);

		// Environment uniforms (sky gradient + ambient fill) — match the CPU path.
		rlSetUniform(m_Loc.ambient_strength, &ambient_strength, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(m_Loc.sky_horizon, &sky_horizon_color, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(m_Loc.sky_zenith, &sky_zenith_color, RL_SHADER_UNIFORM_VEC3, 1);
		rlSetUniform(m_Loc.sky_intensity, &sky_intensity, RL_SHADER_UNIFORM_FLOAT, 1);

		// Camera / lens uniforms (tonemap exposure + depth of field).
		rlSetUniform(m_Loc.exposure, &exposure, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(m_Loc.aperture, &aperture, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(m_Loc.focus_distance, &focus_distance, RL_SHADER_UNIFORM_FLOAT, 1);
		rlSetUniform(m_Loc.firefly_clamp, &firefly_clamp, RL_SHADER_UNIFORM_FLOAT, 1);

		// Feature toggles (int 0/1) — must match the CPU integrator exactly.
		int soft = enable_soft_shadows ? 1 : 0;
		int refl = enable_reflections ? 1 : 0;
		int refr = enable_refraction ? 1 : 0;
		int indir = enable_indirect ? 1 : 0;
		rlSetUniform(m_Loc.soft_shadows, &soft, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(m_Loc.enable_reflections, &refl, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(m_Loc.enable_refraction, &refr, RL_SHADER_UNIFORM_INT, 1);
		rlSetUniform(m_Loc.enable_indirect, &indir, RL_SHADER_UNIFORM_INT, 1);

		// 3. Bind the Output Texture
		// We tell OpenGL: "Take m_OutputTexture, and let the Compute Shader write directly into its memory!"
		rlBindImageTexture(m_OutputTexture.id, 0, m_OutputTexture.format, false);
		// ...and the float running sum it tonemaps from.
		rlBindImageTexture(m_AccumTextureId, 1, RL_PIXELFORMAT_UNCOMPRESSED_R32G32B32A32, false);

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
			rlSetUniform(m_Loc.row_offset, &y, RL_SHADER_UNIFORM_INT, 1);
			rlComputeShaderDispatch(group_x, (unsigned int)std::ceil(rows / 8.0f), 1);
		}
		image_writes_barrier();

		rlDisableShader();
	}

} // namespace me::systems