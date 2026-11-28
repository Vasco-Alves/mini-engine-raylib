#pragma once

#include <raylib.h>
#include <mini-ecs/registry.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/render/bvh.hpp>
#include <mini-engine-raylib/render/gpu_types.hpp>
#include <mini-engine-raylib/render/path_record.hpp>
#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace me::systems {

	enum class RenderBackend { CPU, GPU };

	// One-click feature bundles. Each is a shortcut for a combination of the
	// four feature toggles below. The key insight: every noise source in a path
	// tracer is a *random* sample, so turning the stochastic features off
	// (soft shadows, indirect/GI) gives a noise-free image AND a faster one.
	//   Full — everything (reference quality, needs accumulation to converge)
	//   Lite — no GI, hard shadows; keeps (deterministic) mirrors + sharp glass.
	//          Noise-free at 1 sample, still has the "ray-traced" look.
	//   Flat — direct light + hard shadows only. Fastest, flattest, zero noise.
	enum class RenderQualityPreset { Full, Lite, Flat };

	// What the Render view shows: the path-traced image, or one of the debug
	// views that show what the tracer works with and how hard it works.
	//   Normals — the direction the surface the camera ray hits faces, as a
	//             colour (x, y, z → red, green, blue; 0.5 is zero)
	//   Albedo  — that surface's base colour, without any light
	//   BvhCost — the camera ray's BVH work: the nodes it enters plus the shapes
	//             and triangles it tests (BvhCost in bvh.hpp), on the heat scale
	//   Bounces — how many rays each path traces after the camera ray, on the
	//             heat scale up to Max Bounces
	// Each accumulates over samples like the image (which smooths its edges)
	// and shows black where the camera ray hits nothing. The values match
	// raytracer.comp's DEBUG_ constants.
	enum class DebugView { Image = 0, Normals = 1, Albedo = 2, BvhCost = 3, Bounces = 4 };

	class RaytracerSystem {
	public:
		RaytracerSystem();
		~RaytracerSystem();

		void on_start(int width, int height);
		void on_update(me::Registry& registry, const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform);
		void on_stop();

		// Renders one real-time game frame: rebuilds the scene structures (things
		// moved since last frame), then accumulates play_samples_per_frame paths
		// per pixel from the given camera. Call once per frame while a game is
		// running; get_texture() holds the finished frame afterwards.
		void render_realtime_frame(me::Registry& registry, const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform);

		// Recreates the output texture at a new resolution without reloading
		// the compute shader or rebuilding SSBOs. Use this for all resize events.
		void resize(int width, int height);

		Texture2D* get_texture() { return &m_OutputTexture; }
		// The GPU backend can render: its compute shader built (OpenGL 4.3). When
		// it can't, on_update renders on the CPU whatever current_backend says.
		bool       gpu_ready() const { return m_ComputeShaderProgram != 0; }
		// The GPU renders a debug view: its build of the compute shader exists
		// (compiled when on_update first renders the view).
		bool       gpu_debug_ready(DebugView view) const { return m_DebugPrograms[debug_program_index(view)].id != 0; }
		// Returns false (and logs an error) when the file can't be written.
		bool       export_to_png(const std::string& filepath);

		// Sets focus_distance from the nearest scene hit along a ray (click-to-focus).
		// Returns true if something was hit. Requires the BVH (built in render mode).
		bool focus_on_ray(me::Registry& registry, const Vector3& origin, const Vector3& dir);

		// The path inspector: re-traces sample `sample` of pixel (x, y) of a
		// width x height image on the CPU and records every step of its path
		// (where each ray lands, what the surface does with it, each light sample
		// and its shadow ray, what each vertex adds to the pixel). The GPU backend
		// follows the same algorithm with its own random numbers, so this is a
		// path the image is made of, not necessarily one of the exact samples on
		// screen. Uses the scene as last built (reset_accumulation,
		// render_realtime_frame or prepare_cpu_scene); changes nothing.
		me::raytracing::PathRecord inspect_pixel(const me::components::CameraComponent& camera,
			const me::components::TransformComponent& cam_transform, int x, int y, int width, int height, int sample = 0);

		// What the debug views show at pixel (x, y) of a width x height image,
		// in numbers: the editor's readout under the mouse, and the tests. The
		// camera ray of the pixel's first sample (as a fresh accumulation takes
		// it): what it hits and what finding it cost. And the mean bounces of
		// the pixel's first `paths` samples (0: none traced, a single cheap BVH
		// query in all). Traced on the CPU (the GPU counts
		// the same BVH work and follows the same algorithm), from the scene as
		// last built; changes nothing.
		struct PixelProbe {
			bool    hit = false;      // the camera ray hits a surface
			uint32_t entity = 0;      // which one
			float   distance = 0.0f;
			Vector3 normal{};         // its normal, facing the camera (Normals)
			Vector3 base_color{};     // its base colour, linear (Albedo)
			me::raytracing::BvhCost cost{}; // the camera ray's BVH work (BVH Cost)
			float   bounces = 0.0f;   // mean bounces after the camera ray (Bounces)
			int     paths = 0;        // over this many paths
		};
		PixelProbe probe_pixel(const me::components::CameraComponent& camera,
			const me::components::TransformComponent& cam_transform, int x, int y, int width, int height, int paths = 32);

		// Builds what the CPU tracer reads (the BVH, the flattened lights)
		// without touching the GPU: for tests and tools that trace on the CPU.
		void prepare_cpu_scene(me::Registry& registry);

		// Pass the registry so the BVH can be rebuilt whenever the scene changes.
		// Passing nullptr just resets the frame counter without a rebuild
		// (useful for the non-accumulation real-time noisy mode).
		void reset_accumulation(me::Registry* registry = nullptr);

		// Samples per pixel accumulated so far. m_FrameCount is the 1-based index
		// of the NEXT sample (it drives the Halton jitter and the running average),
		// so it runs one ahead of the samples actually in the image.
		int  get_sample_count() const { return m_FrameCount - 1; }
		int  get_width()  const { return m_Width; }
		int  get_height() const { return m_Height; }

	public:
		// --- Viewport Settings ---
		RenderBackend current_backend = RenderBackend::GPU;
		// On by default: a still view converges progressively, and on_update
		// restarts the accumulation whenever the camera moves. Off = live, noisy preview.
		bool  accumulate = true;
		int   preview_samples = 50;
		float resolution_scale = 0.5f;

		// --- Real-time play settings ---
		// Used by render_realtime_frame (the editor's "RT Play" mode and the
		// raytraced game runtime). Noise falls with sqrt(samples); low internal
		// resolutions (small resolution_scale) are what make high counts affordable.
		int play_samples_per_frame = 8;
		// Reuse the same sample seeds every frame: the residual noise freezes into
		// a stable dither pattern instead of animated static — the difference
		// between "retro dithered look" and "broken TV".
		bool lock_noise_pattern = true;

		// Salt for the random streams. Renders with different salts are
		// statistically independent; with the same salt they reuse the same
		// random numbers sample for sample. Measurements need that independence:
		// an image compared against a reference that shares its first samples
		// looks less noisy than it is (render_bench --seed).
		uint32_t seed_salt = 0;

		// --- Lighting/Math Settings ---
		int max_bounces = 3;

		// --- Debug views (see DebugView) ---
		// The view on_update renders; render_realtime_frame always renders the
		// image. Restart the accumulation after changing it.
		DebugView debug_view = DebugView::Image;
		// BVH Cost: the count at the top of the heat scale (costlier rays look
		// the same). At 50, simple shapes (3-10 tests) stay dark and a detailed
		// model (25-60) lights up.
		int bvh_cost_max = 50;
		// The value at the top of the heat scale of the current view:
		// bvh_cost_max, or max_bounces for Bounces.
		float debug_scale() const {
			return static_cast<float>(std::max(1, debug_view == DebugView::Bounces ? max_bounces : bvh_cost_max));
		}

		// --- Feature toggles (shared by both backends and exported games) ---
		// Each off both removes work AND removes a noise source (when stochastic):
		//   soft_shadows off → shadow rays aim at the light center → HARD, noise-free
		//   indirect off     → no bounce drawn from the BRDF (the biggest noise + cost
		//                      source): an opaque surface reflects only along the
		//                      mirror direction, fading out with roughness, and the
		//                      Russian roulette is off
		//   reflections off  → opaque surfaces don't bounce specularly (no mirrors)
		//   refraction off   → glass renders as a solid matte object (no see-through)
		// So "indirect + soft shadows off, reflections + refraction on" (Lite) renders
		// opaque scenes noise-free; glass still picks reflection or refraction at
		// random on each hit, which leaves some noise on it — see RenderQualityPreset.
		bool enable_soft_shadows = true;
		bool enable_indirect = true;
		bool enable_reflections = true;
		bool enable_refraction = true;

		// Sets the four toggles above from a preset (does not touch unrelated
		// settings like aperture; for a fully sharp image keep Aperture at 0).
		void apply_quality_preset(RenderQualityPreset preset) {
			switch (preset) {
			case RenderQualityPreset::Full:
				enable_soft_shadows = enable_indirect = enable_reflections = enable_refraction = true;
				break;
			case RenderQualityPreset::Lite:
				enable_soft_shadows = false; enable_indirect = false;
				enable_reflections = true;   enable_refraction = true;
				break;
			case RenderQualityPreset::Flat:
				enable_soft_shadows = false; enable_indirect = false;
				enable_reflections = false;  enable_refraction = false;
				break;
			}
		}

		// --- Environment Settings (shared by the CPU and GPU backends) ---
		// Defaults reproduce the classic outdoor-sky look (white horizon -> blue
		// zenith with a subtle ambient fill). Kept as named constants so there is a
		// single source of truth and the UI can offer a one-click reset.
		static constexpr float   DEFAULT_AMBIENT_STRENGTH = 0.03f;
		static constexpr Vector3 DEFAULT_SKY_HORIZON = { 1.0f, 1.0f, 1.0f };
		static constexpr Vector3 DEFAULT_SKY_ZENITH = { 0.5f, 0.7f, 1.0f };
		static constexpr float   DEFAULT_SKY_INTENSITY = 1.0f;

		// Ambient fill applied to every surface from the sky gradient. It ignores
		// occlusion, so it is the brightness floor you can never get below.
		// Set to 0 for true black where no direct/indirect light reaches.
		float   ambient_strength = DEFAULT_AMBIENT_STRENGTH;
		// Sky gradient sampled by escaping rays (the background) and by the ambient
		// term: horizon at the bottom of the dome, zenith at the top.
		Vector3 sky_horizon_color = DEFAULT_SKY_HORIZON;
		Vector3 sky_zenith_color = DEFAULT_SKY_ZENITH;
		// Master multiplier on the sky brightness (background + ambient source).
		// Set to 0 for a pure black background.
		float   sky_intensity = DEFAULT_SKY_INTENSITY;

		// Restores the four environment settings above to their defaults.
		void reset_environment() {
			ambient_strength = DEFAULT_AMBIENT_STRENGTH;
			sky_horizon_color = DEFAULT_SKY_HORIZON;
			sky_zenith_color = DEFAULT_SKY_ZENITH;
			sky_intensity = DEFAULT_SKY_INTENSITY;
		}

		// --- Camera / Tonemap (shared by both backends) ---
		float exposure = 0.6f;        // tonemap brightness before the ACES curve
		float aperture = 0.0f;        // lens radius for depth of field; 0 = pinhole (all sharp)
		float focus_distance = 10.0f; // distance to the in-focus plane
		float firefly_clamp = 20.0f;  // cap per-sample brightness to kill noise specks; 0 = off

		// --- Export Settings ---
		// Used only while exporting; the viewport's own resolution, sample
		// target and bounce count are saved and restored around the export.
		int export_width = 1920;
		int export_height = 1080;
		int export_samples = 50;
		int export_bounces = 8;

		uint32_t m_TotalFramesRendered = 0;

	private:
		// allow_emissive lets the integrator suppress an emitter's surface
		// contribution after a diffuse bounce (it was already counted by Next
		// Event Estimation at the previous shading point), avoiding double-counting.
		// `throughput` is the path weight up to this ray (the product of the
		// earlier bounce weights): the Russian roulette decides from it.
		// `record`, when given, receives a vertex for every ray (the path inspector);
		// `rays`, when given, counts the rays the path traces (the Bounces view).
		Vector3 trace_ray(const me::raytracing::Ray& ray, int depth, uint32_t& seed, bool allow_emissive = true,
			Vector3 throughput = Vector3{ 1.0f, 1.0f, 1.0f }, me::raytracing::PathRecord* record = nullptr,
			int* rays = nullptr);

		// One sample of a debug view for a camera ray, on the CPU: the value the
		// view averages (store_debug in raytracer.comp does the same).
		Vector3 debug_sample(DebugView view, const me::raytracing::Ray& ray, uint32_t& seed);

		// Visibility along a shadow ray: colored transmittance reaching the light
		// (zero if an opaque surface blocks it; tinted by any glass it crosses).
		Vector3 shadow_transmittance(const Vector3& origin, const Vector3& dir, float max_t);

		// Light from the point, directional and emissive lights that a surface
		// point reflects toward the viewer (shadows included, through its BRDF).
		// `shadows`, when given, receives every light sample that got a shadow ray.
		Vector3 direct_light(const me::raytracing::Shading& s, const Vector3& shadow_origin, uint32_t& seed,
			std::vector<me::raytracing::ShadowSample>* shadows = nullptr);

		// Evaluates the art-directable sky gradient (horizon -> zenith -> intensity).
		// Used both as the background for escaping rays and as the ambient source.
		// dir must be unit length.
		Vector3 sky_color(const Vector3& dir) const;

		me::raytracing::Ray generate_camera_ray(int x, int y, int width, int height, const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform, uint32_t frame_count, uint32_t& seed);

	private:
		int m_Width = 0;
		int m_Height = 0;
		int m_FrameCount = 1;

		std::vector<Vector3> m_AccumulationBuffer;
		std::vector<::Color> m_PixelData;
		Texture2D            m_OutputTexture;

		// GPU counterpart of m_AccumulationBuffer: an RGBA32F image holding the
		// running sum of the linear samples, which the compute shader tonemaps
		// into m_OutputTexture. Allocated only when the compute program exists.
		unsigned int m_AccumTextureId = 0;
		// The GGX lobe's albedo table (raytracing_math's specular_albedo_table)
		// as an RGBA32F texture, sampled by the compute shader with bilinear
		// filtering: A and B in red and green.
		unsigned int m_SpecularLutTexture = 0;
		void create_specular_lut();
		void recreate_accum_texture();

		// BVH — rebuilt on reset_accumulation(registry)
		me::raytracing::BVH m_BVH;

		// Camera seen by the previous on_update. Any change restarts the
		// accumulation (without rebuilding the BVH), so navigating starts over.
		Vector3 m_LastEye{};
		Vector3 m_LastTarget{};
		Vector3 m_LastUp{};
		float   m_LastFov = -1.0f;

		// --- Real-time rebuild skipping (RT Play) ---
		// render_realtime_frame rebuilds the BVH + GPU buffers only when the scene
		// content actually changed since the last build. The hash covers the raw
		// bytes of every component the flattener/BVH read (transforms, shapes,
		// models, materials, lights), so any edit forces a rebuild while a
		// camera-only move (or a paused game) reuses last frame's structures.
		uint64_t m_LastSceneHash = 0;
		bool m_RealtimeBuilt = false; // false until the first build after on_start
		uint64_t scene_content_hash(me::Registry& registry) const;

		// Valid only during on_update — lets trace_ray reach the registry and BVH without passing them through every recursive bounce call.
		me::Registry* m_ActiveRegistry = nullptr;

		// --- The GPU Flattener ---
		void flatten_scene(me::Registry& registry);
		// Rebuilds m_GPUBlasNodes / m_GPUTriangles when the set of models in the
		// scene changed since the last call; otherwise leaves them (and the GPU
		// copies) alone.
		void rebuild_model_geometry(me::Registry& registry);
		void upload_to_gpu();

		// Last logged flatten stats — flattening is per-frame in RT Play, so the
		// stats only get logged when they change.
		std::string m_LastFlattenSummary;

		// Top-level BVH over the scene's entities: rebuilt with every flatten.
		std::vector<me::render::gpu::GPUNode>       m_GPUNodes;

		// Model geometry (every model's BVH nodes and triangles, once per model
		// however many entities use it), kept on the GPU between flattens: it
		// only changes when the set of models in the scene does, so RT Play no
		// longer copies and uploads every triangle each frame something moves.
		std::vector<me::render::gpu::GPUNode>       m_GPUBlasNodes;
		std::vector<me::render::gpu::GPUTriangle>   m_GPUTriangles;
		std::vector<std::pair<uint32_t, const void*>> m_BlasModels; // (handle, BVH address), sorted
		std::unordered_map<uint32_t, int>           m_BlasRoots;  // model handle -> root in m_GPUBlasNodes
		bool m_BlasDirty = true;                                   // the model buffers need an upload
		std::vector<me::render::gpu::GPUMaterial>   m_GPUMaterials;
		std::vector<me::render::gpu::GPUPrimitive>  m_GPUPrimitives;
		std::vector<me::render::gpu::GPUPointLight> m_GPUPointLights;
		std::vector<me::render::gpu::GPUDirLight>   m_GPUDirLights;
		std::vector<me::render::gpu::GPUEmitter>    m_GPUEmitters;

		// --- SSBO IDs (VRAM Pointers) ---
		unsigned int m_ssboNodes = 0;
		unsigned int m_ssboBlasNodes = 0;
		unsigned int m_ssboTriangles = 0;
		unsigned int m_ssboMaterials = 0;
		unsigned int m_ssboPrimitives = 0;
		unsigned int m_ssboPointLights = 0;
		unsigned int m_ssboDirLights = 0;
		unsigned int m_ssboEmitters = 0;

		// Allocated byte size of each SSBO. upload_to_gpu updates buffers in place
		// (rlUpdateShaderBuffer) when the new data fits, and only reallocates when
		// it must grow — avoiding a VRAM free+alloc for all seven buffers every
		// frame (which is what RT Play used to do).
		unsigned int m_capNodes = 0;
		unsigned int m_capBlasNodes = 0;
		unsigned int m_capTriangles = 0;
		unsigned int m_capMaterials = 0;
		unsigned int m_capPrimitives = 0;
		unsigned int m_capPointLights = 0;
		unsigned int m_capDirLights = 0;
		unsigned int m_capEmitters = 0;

		// --- GPU Compute Variables ---
		unsigned int m_ComputeShaderProgram = 0;
		void render_gpu_path(me::Registry& registry, const me::components::CameraComponent& camera, const me::components::TransformComponent& cam_transform);

		// Compute-shader uniform locations, queried once when the program links
		// (in on_start) instead of every frame — render_gpu_path runs every frame
		// in RT Play, and a glGetUniformLocation per uniform per frame is pure
		// overhead since the locations never change.
		struct GpuUniformLocs {
			int cam_pos = -1, cam_fwd = -1, cam_up = -1, cam_right = -1, cam_fov_scale = -1;
			int frame_count = -1, total_frames = -1, max_bounces = -1, row_offset = -1;
			int num_point_lights = -1, num_dir_lights = -1, num_emitters = -1;
			int ambient_strength = -1, sky_horizon = -1, sky_zenith = -1, sky_intensity = -1;
			int exposure = -1, aperture = -1, focus_distance = -1, firefly_clamp = -1;
			int soft_shadows = -1, enable_reflections = -1, enable_refraction = -1, enable_indirect = -1;
			int specular_albedo_lut = -1;
			int debug_view = -1, debug_scale = -1; // the debug build only
		};
		GpuUniformLocs m_Loc{};
		static void cache_gpu_uniform_locations(unsigned int program, GpuUniformLocs& loc);

		// The debug views' builds of the compute shader (see raytracer.comp):
		// [0] for the camera ray's views (Normals, Albedo, BVH Cost), [1] for
		// Bounces. Each is compiled the first time one of its views is shown,
		// so that the image's kernel carries none of their code. When one can't
		// be built, on_update shows its views on the CPU.
		struct DebugProgram {
			unsigned int   id = 0;
			bool           failed = false; // don't retry every frame
			GpuUniformLocs loc{};
		};
		DebugProgram m_DebugPrograms[2];
		static int debug_program_index(DebugView view) { return view == DebugView::Bounces ? 1 : 0; }
		bool ensure_debug_program(DebugView view);
	};

} // namespace me::systems