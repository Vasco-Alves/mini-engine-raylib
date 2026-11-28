#include "mini-engine-raylib/render/renderer.hpp"

#include <raylib.h>
#include <raymath.h>
#include <rlgl.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "../assets/assets_internal.hpp"
#include "mini-engine-raylib/core/engine.hpp"
#include "mini-engine-raylib/ecs/components.hpp"
#include "mini-engine-raylib/core/file_system.hpp"
#include "mini-engine-raylib/core/logger.hpp"
#include "mini-engine-raylib/render/bvh.hpp" // a model's bounds, cached with its BVH
#include <mini-ecs/registry.hpp>

namespace me::render {

	static Shader s_LightingShader;
	static Shader s_DepthShader;  // shadow-map pass: positions only
	static Shader s_DefaultShader;
	static bool s_LightingEnabled = true;
	static int s_ViewPosLoc;
	static int s_UnlitLoc;

	// Point Lights
#define MAX_LIGHTS 8
	static int s_LightCountLoc;
	static int s_LightPosLoc[MAX_LIGHTS];
	static int s_LightColorLoc[MAX_LIGHTS];
	static int s_LightIntensityLoc[MAX_LIGHTS];

	// Directional Light
	static int s_DirLightDirLoc;
	static int s_DirLightColorLoc;
	static int s_DirLightIntensityLoc;
	static int s_HasDirLightLoc;

	// Directional-light shadow map. Extent and resolution come from the
	// DirectionalLightComponent (per-light, artist-tunable in the inspector);
	// the depth target is (re)created lazily whenever the resolution changes.
	static RenderTexture2D s_ShadowMap = { 0 };
	static int s_ShadowMapRes = 0; // current depth-target size (0 = not created)
	static Matrix s_LightVP = { 0 };
	static bool s_ShadowsReady = false; // render_shadows produced a map this frame
	static int s_ShadowMapLoc;
	static int s_LightVPLoc;
	static int s_ShadowsEnabledLoc;
	static int s_ShadowMapResLoc;

	// Unit primitives, uploaded to the GPU once by init(). The immediate-mode
	// DrawSphere/DrawCube they replace regenerated every vertex (a 16x16 sphere is
	// over 8000 sin/cos calls) and transformed it on the CPU, in both the shadow and
	// the main pass, every frame.
	static Mesh s_CubeMesh = { 0 };
	static Mesh s_SphereMesh = { 0 };
	static Mesh s_PlaneMesh = { 0 };
	static Material s_PrimitiveMaterial = { 0 }; // default texture, white: the colour is per instance

	inline static ::Color to_ray(me::Color c) { return ::Color{ c.r, c.g, c.b, c.a }; }

	// ==================================================================
	// Instanced drawing
	// ==================================================================
	// Every object is drawn as an instance of its mesh. Per pass, the visible
	// objects' world matrices and materials go into one buffer, uploaded once,
	// and each mesh (the three unit primitives, each mesh of each model) is one
	// draw call however many objects use it. Drawn one at a time, every object
	// cost a draw call and a handful of uniform uploads.

	// One object's per-instance attributes, as lighting.vs and depth.vs read them.
	struct InstanceData {
		float transform[16]; // world matrix, column-major (a GLSL mat4)
		float color[4];      // shape colour / model tint, 0..1
		float albedo[4];     // MaterialComponent albedo, 0..1
		float material[4];   // roughness, metallic, emission power, has a material (0/1)
	};

	// Attribute locations, fixed in the shaders (layout qualifiers) above the
	// ones raylib binds for mesh data.
	constexpr unsigned int kAttrTransform = 9;
	constexpr unsigned int kAttrColor = 13;
	constexpr unsigned int kAttrAlbedo = 14;
	constexpr unsigned int kAttrMaterial = 15;

	// One draw call: `count` instances of `mesh` from `first` in s_Instances.
	struct Batch {
		const Mesh* mesh;
		const Material* material; // its diffuse map and colour (a model's); primitives use the default
		int first;
		int count;
	};

	struct Wire { Matrix transform; ::Color color; bool cube; };

	static std::vector<InstanceData> s_Instances;
	static std::vector<Batch> s_Batches;
	static std::vector<InstanceData> s_ShapeInstances[3]; // by Shape3DComponent::Type
	static std::vector<std::pair<std::uint32_t, InstanceData>> s_ModelInstances; // model handle, instance
	static std::vector<Wire> s_Wires;
	static unsigned int s_InstanceVbo = 0;

#if defined(_WIN32)
#define ME_GL_APIENTRY __stdcall
#else
#define ME_GL_APIENTRY
#endif
	constexpr unsigned int kGlArrayBuffer = 0x8892;
	constexpr unsigned int kGlStreamDraw = 0x88E0;

	// Uploads s_Instances. glBufferData hands the driver fresh storage each time,
	// so a pass never waits for the previous one's draws to finish reading the
	// buffer (rlgl only wraps glBufferSubData, which can).
	static void upload_instances() {
		using BufferDataFn = void (ME_GL_APIENTRY*)(unsigned int, std::ptrdiff_t, const void*, unsigned int);
		static const BufferDataFn buffer_data = reinterpret_cast<BufferDataFn>(rlGetProcAddress("glBufferData"));

		const int bytes = static_cast<int>(s_Instances.size() * sizeof(InstanceData));
		rlDisableVertexArray(); // the upload must not touch any mesh's vertex array
		if (s_InstanceVbo == 0 || !buffer_data) {
			if (s_InstanceVbo != 0) rlUnloadVertexBuffer(s_InstanceVbo);
			s_InstanceVbo = rlLoadVertexBuffer(s_Instances.data(), bytes, true);
		} else {
			rlEnableVertexBuffer(s_InstanceVbo);
			buffer_data(kGlArrayBuffer, bytes, s_Instances.data(), kGlStreamDraw);
		}
		rlDisableVertexBuffer();
	}

	// The six planes of a view-projection's clip volume (Gribb & Hartmann), to
	// skip objects whose bounding box lies wholly outside it.
	struct Frustum {
		Vector4 planes[6];

		static Frustum from(const Matrix& vp) {
			// raylib stores element (row r, column c) in m[c * 4 + r].
			const Vector4 r0 = { vp.m0, vp.m4, vp.m8, vp.m12 };
			const Vector4 r1 = { vp.m1, vp.m5, vp.m9, vp.m13 };
			const Vector4 r2 = { vp.m2, vp.m6, vp.m10, vp.m14 };
			const Vector4 r3 = { vp.m3, vp.m7, vp.m11, vp.m15 };
			const auto add = [](Vector4 a, Vector4 b) { return Vector4{ a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w }; };
			const auto sub = [](Vector4 a, Vector4 b) { return Vector4{ a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w }; };
			return Frustum{ { add(r3, r0), sub(r3, r0), add(r3, r1), sub(r3, r1), add(r3, r2), sub(r3, r2) } };
		}

		// False only when the box (centre, half extents) is wholly behind a plane.
		bool may_see(const Vector3& c, const Vector3& h) const {
			for (const Vector4& p : planes) {
				const float r = std::abs(p.x) * h.x + std::abs(p.y) * h.y + std::abs(p.z) * h.z;
				if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -r) return false;
			}
			return true;
		}
	};

	// World-space half extents of a box with these local half extents, centred
	// on the local origin, under the matrix's linear part.
	static Vector3 world_half(const Matrix& m, const Vector3& h) {
		return {
			std::abs(m.m0) * h.x + std::abs(m.m4) * h.y + std::abs(m.m8) * h.z,
			std::abs(m.m1) * h.x + std::abs(m.m5) * h.y + std::abs(m.m9) * h.z,
			std::abs(m.m2) * h.x + std::abs(m.m6) * h.y + std::abs(m.m10) * h.z };
	}

	static void put_color(float* out, me::Color c) {
		out[0] = c.r / 255.0f; out[1] = c.g / 255.0f; out[2] = c.b / 255.0f; out[3] = c.a / 255.0f;
	}

	static InstanceData make_instance(me::Registry& reg, me::entity::entity_id e, const Matrix& world,
		me::Color color, bool with_material) {
		InstanceData d{};
		const float16 f = MatrixToFloatV(world); // column-major
		std::copy(f.v, f.v + 16, d.transform);
		if (!with_material) return d; // depth pass: positions only
		put_color(d.color, color);
		if (const auto* mat = reg.try_get_component<me::components::MaterialComponent>(e)) {
			put_color(d.albedo, mat->albedo);
			d.material[0] = mat->roughness;
			d.material[1] = mat->metallic;
			d.material[2] = mat->emission_power;
			d.material[3] = 1.0f;
		}
		return d;
	}

	// Gathers the objects `view` may see into s_Instances and s_Batches, and the
	// wireframes into s_Wires. The shadow pass needs no materials.
	static void collect(me::Registry& reg, const Frustum& view, bool with_material) {
		s_Instances.clear();
		s_Batches.clear();
		s_Wires.clear();
		s_ModelInstances.clear();
		for (auto& v : s_ShapeInstances) v.clear();

		using Shape = me::components::Shape3DComponent;
		for (auto [e, shape, t] : reg.view<Shape, me::components::TransformComponent>()) {
			const Matrix& m = t.model_matrix;
			const Vector3 centre = { m.m12, m.m13, m.m14 };
			Vector3 half;
			switch (shape.type) {
			case Shape::Sphere: // exact for the ellipsoid
				half = { std::sqrt(m.m0 * m.m0 + m.m4 * m.m4 + m.m8 * m.m8),
						 std::sqrt(m.m1 * m.m1 + m.m5 * m.m5 + m.m9 * m.m9),
						 std::sqrt(m.m2 * m.m2 + m.m6 * m.m6 + m.m10 * m.m10) };
				break;
			case Shape::Plane: half = world_half(m, { 1.0f, 0.0f, 1.0f }); break;
			default:           half = world_half(m, { 1.0f, 1.0f, 1.0f }); break;
			}
			if (!view.may_see(centre, half)) continue;

			if (shape.wireframe && shape.type != Shape::Plane) {
				s_Wires.push_back({ m, to_ray(shape.color), shape.type == Shape::Cube });
				continue;
			}
			s_ShapeInstances[shape.type].push_back(make_instance(reg, e, m, shape.color, with_material));
		}

		for (auto [e, mc, t] : reg.view<me::components::Model3DComponent, me::components::TransformComponent>()) {
			const ::Model* model = me::assets::internal_get_model(mc.model);
			if (!model || model->meshCount == 0) continue;
			// Culled by the model's bounds, cached with its BVH (model space, after
			// the model's own transform, as drawn).
			if (const auto* blas = me::assets::internal_get_model_bvh(mc.model); blas && blas->local_bounds.valid()) {
				const auto& b = blas->local_bounds;
				const Vector3 lc = Vector3Scale(Vector3Add(b.min, b.max), 0.5f);
				const Vector3 lh = Vector3Scale(Vector3Subtract(b.max, b.min), 0.5f);
				if (!view.may_see(Vector3Transform(lc, t.model_matrix), world_half(t.model_matrix, lh))) continue;
			}
			// As DrawModel draws it: the model's own transform, then the entity's.
			const Matrix world = MatrixMultiply(model->transform, t.model_matrix);
			s_ModelInstances.push_back({ mc.model.handle, make_instance(reg, e, world, mc.tint, with_material) });
		}

		const Mesh* unit[3] = { &s_CubeMesh, &s_SphereMesh, &s_PlaneMesh };
		for (int k = 0; k < 3; ++k) {
			if (s_ShapeInstances[k].empty()) continue;
			s_Batches.push_back({ unit[k], &s_PrimitiveMaterial, static_cast<int>(s_Instances.size()),
				static_cast<int>(s_ShapeInstances[k].size()) });
			s_Instances.insert(s_Instances.end(), s_ShapeInstances[k].begin(), s_ShapeInstances[k].end());
		}

		// A model's instances side by side, drawn once per mesh of the model.
		std::stable_sort(s_ModelInstances.begin(), s_ModelInstances.end(),
			[](const auto& a, const auto& b) { return a.first < b.first; });
		for (std::size_t i = 0; i < s_ModelInstances.size();) {
			std::size_t j = i;
			while (j < s_ModelInstances.size() && s_ModelInstances[j].first == s_ModelInstances[i].first) ++j;
			const ::Model* model = me::assets::internal_get_model(me::assets::ModelId{ s_ModelInstances[i].first });
			const int first = static_cast<int>(s_Instances.size());
			for (std::size_t k = i; k < j; ++k) s_Instances.push_back(s_ModelInstances[k].second);
			for (int mesh = 0; mesh < model->meshCount; ++mesh) {
				const int mi = model->meshMaterial ? model->meshMaterial[mesh] : 0;
				const Material* material = (model->materials && mi < model->materialCount) ? &model->materials[mi] : &s_PrimitiveMaterial;
				s_Batches.push_back({ &model->meshes[mesh], material, first, static_cast<int>(j - i) });
			}
			i = j;
		}
	}

	static void instance_attribute(unsigned int location, int offset) {
		rlEnableVertexAttribute(location);
		rlSetVertexAttribute(location, 4, RL_FLOAT, false, static_cast<int>(sizeof(InstanceData)), offset);
		rlSetVertexAttributeDivisor(location, 1);
	}

	// Draws one batch with the program already bound. The per-instance arrays
	// are attached to the mesh's vertex array for the draw and detached after it,
	// so raylib's own draws of the mesh see it as they left it.
	static void draw_batch(const Batch& b, bool with_material) {
		if (!rlEnableVertexArray(b.mesh->vaoId)) return; // every mesh here was uploaded with one
		rlEnableVertexBuffer(s_InstanceVbo);
		const int base = b.first * static_cast<int>(sizeof(InstanceData));
		for (unsigned int c = 0; c < 4; ++c)
			instance_attribute(kAttrTransform + c, base + static_cast<int>(offsetof(InstanceData, transform) + c * 4 * sizeof(float)));
		if (with_material) {
			instance_attribute(kAttrColor, base + static_cast<int>(offsetof(InstanceData, color)));
			instance_attribute(kAttrAlbedo, base + static_cast<int>(offsetof(InstanceData, albedo)));
			instance_attribute(kAttrMaterial, base + static_cast<int>(offsetof(InstanceData, material)));
		}

		if (b.mesh->indices) rlDrawVertexArrayElementsInstanced(0, b.mesh->triangleCount * 3, 0, b.count);
		else rlDrawVertexArrayInstanced(0, b.mesh->vertexCount, b.count);

		for (unsigned int c = 0; c < 4; ++c) rlDisableVertexAttribute(kAttrTransform + c);
		if (with_material) {
			rlDisableVertexAttribute(kAttrColor);
			rlDisableVertexAttribute(kAttrAlbedo);
			rlDisableVertexAttribute(kAttrMaterial);
		}
		rlDisableVertexArray();
		rlDisableVertexBuffer();
	}

	// Wireframes are a debug view, drawn unlit in their flat colour on rlgl's
	// immediate batch (default shader; planes never had one).
	static void draw_wires() {
		for (const Wire& w : s_Wires) {
			rlPushMatrix();
			Matrix gl = MatrixTranspose(w.transform);
			rlMultMatrixf((float*)&gl);
			if (w.cube) DrawCubeWires({ 0, 0, 0 }, 2.0f, 2.0f, 2.0f, w.color);
			else DrawSphereWires({ 0, 0, 0 }, 1.0f, 16, 16, w.color);
			rlPopMatrix();
		}
		rlDrawRenderBatchActive();
	}

	// Draws every Shape3D primitive and Model3D mesh that `view_proj` may see.
	// The main pass (lit) shades with the lighting program; the shadow pass
	// writes depth only.
	static void draw_geometry(me::Registry& reg, const Matrix& view_proj, bool lit) {
		rlDrawRenderBatchActive(); // whatever rlgl has batched draws first
		collect(reg, Frustum::from(view_proj), lit);

		if (!s_Instances.empty()) {
			upload_instances();
			if (lit) {
				rlEnableShader(s_LightingShader.id);
				rlSetUniformMatrix(s_LightingShader.locs[SHADER_LOC_MATRIX_MVP], view_proj);
				const int unlit = s_LightingEnabled ? 0 : 1;
				rlSetUniform(s_UnlitLoc, &unlit, SHADER_UNIFORM_INT, 1);
				const int slot = 0;
				rlSetUniform(s_LightingShader.locs[SHADER_LOC_MAP_DIFFUSE], &slot, SHADER_UNIFORM_INT, 1);
				rlActiveTextureSlot(0);
				for (const Batch& b : s_Batches) {
					// A model's material colour and diffuse map (the tint is per
					// instance); white and the default texture for primitives.
					const MaterialMap& map = b.material->maps[MATERIAL_MAP_DIFFUSE];
					const float diffuse[4] = { map.color.r / 255.0f, map.color.g / 255.0f, map.color.b / 255.0f, map.color.a / 255.0f };
					rlSetUniform(s_LightingShader.locs[SHADER_LOC_COLOR_DIFFUSE], diffuse, SHADER_UNIFORM_VEC4, 1);
					rlEnableTexture(map.texture.id != 0 ? map.texture.id : rlGetTextureIdDefault());
					draw_batch(b, true);
				}
				rlDisableTexture();
			} else {
				rlEnableShader(s_DepthShader.id);
				rlSetUniformMatrix(s_DepthShader.locs[SHADER_LOC_MATRIX_MVP], view_proj);
				for (const Batch& b : s_Batches) draw_batch(b, false);
			}
			rlDisableShader();
		}

		draw_wires();
	}

	// A depth-texture-only framebuffer (regular RenderTextures use a non-sampleable
	// depth renderbuffer; shadow mapping needs to *read* the depth back in a shader).
	static RenderTexture2D load_depth_target(int width, int height) {
		RenderTexture2D target = { 0 };
		target.id = rlLoadFramebuffer();
		target.texture.width = width;
		target.texture.height = height;

		if (target.id == 0) {
			me::logger::error("Shadow map: could not create a framebuffer - shadows disabled");
			return target;
		}

		rlEnableFramebuffer(target.id);
		target.depth.id = rlLoadTextureDepth(width, height, false);
		target.depth.width = width;
		target.depth.height = height;
		target.depth.mipmaps = 1;
		rlFramebufferAttach(target.id, target.depth.id, RL_ATTACHMENT_DEPTH, RL_ATTACHMENT_TEXTURE2D, 0);
		if (!rlFramebufferComplete(target.id))
			me::logger::error("Shadow map: framebuffer incomplete - shadows disabled");
		rlDisableFramebuffer();
		return target;
	}

	void init() {
		// 1. Load the shaders: lighting for the main pass, depth for the shadow map
		std::string vsCode = me::fs::read_text("engine://shaders/lighting.vs");
		std::string fsCode = me::fs::read_text("engine://shaders/lighting.fs");
		s_LightingShader = LoadShaderFromMemory(vsCode.c_str(), fsCode.c_str());
		vsCode = me::fs::read_text("engine://shaders/depth.vs");
		fsCode = me::fs::read_text("engine://shaders/depth.fs");
		s_DepthShader = LoadShaderFromMemory(vsCode.c_str(), fsCode.c_str());

		// 2. Cache Raylib's Default Shader
		s_DefaultShader.id = rlGetShaderIdDefault();
		s_DefaultShader.locs = rlGetShaderLocsDefault();

		// 3. Cache Uniforms
		s_ViewPosLoc = GetShaderLocation(s_LightingShader, "viewPos");
		s_UnlitLoc = GetShaderLocation(s_LightingShader, "unlit");

		s_LightCountLoc = GetShaderLocation(s_LightingShader, "lightCount");

		for (int i = 0; i < MAX_LIGHTS; i++) {
			s_LightPosLoc[i] = GetShaderLocation(s_LightingShader, TextFormat("lights[%i].position", i));
			s_LightColorLoc[i] = GetShaderLocation(s_LightingShader, TextFormat("lights[%i].color", i));
			s_LightIntensityLoc[i] = GetShaderLocation(s_LightingShader, TextFormat("lights[%i].intensity", i));
		}

		s_DirLightDirLoc = GetShaderLocation(s_LightingShader, "dirLightDir");
		s_DirLightColorLoc = GetShaderLocation(s_LightingShader, "dirLightColor");
		s_DirLightIntensityLoc = GetShaderLocation(s_LightingShader, "dirLightIntensity");
		s_HasDirLightLoc = GetShaderLocation(s_LightingShader, "hasDirLight");

		// 4. Shadow Map (uniform locations only — the depth target is created
		// lazily by render_shadows at the light's configured resolution)
		s_ShadowMapLoc = GetShaderLocation(s_LightingShader, "shadowMap");
		s_LightVPLoc = GetShaderLocation(s_LightingShader, "lightVP");
		s_ShadowsEnabledLoc = GetShaderLocation(s_LightingShader, "shadowsEnabled");
		s_ShadowMapResLoc = GetShaderLocation(s_LightingShader, "shadowMapResolution");

		// 5. Unit primitives, with the extents the immediate-mode calls used
		// (2x2x2 cube, radius-1 sphere, 2x2 plane), so scene scales keep their meaning.
		// The sphere is 32x32 rather than the immediate-mode 16x16: at 16x16 this mesh
		// shows its silhouette as visible facets, and once it lives on the GPU the extra
		// vertices cost nothing measurable.
		s_CubeMesh = GenMeshCube(2.0f, 2.0f, 2.0f);
		s_SphereMesh = GenMeshSphere(1.0f, 32, 32);
		s_PlaneMesh = GenMeshPlane(2.0f, 2.0f, 1, 1);
		s_PrimitiveMaterial = LoadMaterialDefault();
	}

	void shutdown() {
		UnloadMesh(s_CubeMesh);
		UnloadMesh(s_SphereMesh);
		UnloadMesh(s_PlaneMesh);
		UnloadMaterial(s_PrimitiveMaterial); // raylib's default shader and texture: frees only the map array
		s_CubeMesh = s_SphereMesh = s_PlaneMesh = Mesh{};
		s_PrimitiveMaterial = Material{};
		if (s_InstanceVbo != 0) {
			rlUnloadVertexBuffer(s_InstanceVbo);
			s_InstanceVbo = 0;
		}

		UnloadShader(s_LightingShader);
		UnloadShader(s_DepthShader);
		if (s_ShadowMap.id != 0) {
			rlUnloadTexture(s_ShadowMap.depth.id);
			rlUnloadFramebuffer(s_ShadowMap.id);
			s_ShadowMap = { 0 };
			s_ShadowMapRes = 0;
		}
	}

	void clear_world(me::Color color) {
		ClearBackground(to_ray(color));
	}

	void render_shadows(Vector3 focus) {
		s_ShadowsReady = false;
		if (!s_LightingEnabled) return;

		auto& reg = me::get_registry();

		// Same convention as render_world: the first directional light is the sun.
		auto dir_view = reg.view<me::components::DirectionalLightComponent>();
		auto dir_it = dir_view.begin();
		if (dir_it == dir_view.end()) return;
		auto [dir_e, dl] = *dir_it;
		if (!dl.cast_shadows) return;
		auto* lt = reg.try_get_component<me::components::TransformComponent>(dir_e);
		if (!lt) return;

		// (Re)create the depth target at the light's configured resolution.
		const int res = std::clamp(dl.shadow_resolution, 256, 8192);
		if (s_ShadowMap.id == 0 || s_ShadowMapRes != res) {
			if (s_ShadowMap.id != 0) {
				rlUnloadTexture(s_ShadowMap.depth.id);
				rlUnloadFramebuffer(s_ShadowMap.id);
			}
			s_ShadowMap = load_depth_target(res, res);
			s_ShadowMapRes = res;
		}
		if (s_ShadowMap.id == 0) return;

		const float extent = std::max(dl.shadow_extent, 1.0f);

		// Light direction from the entity's pitch/yaw (must match render_world).
		float pitch = lt->rotation.x * DEG2RAD;
		float yaw = lt->rotation.y * DEG2RAD;
		Vector3 dir = Vector3Normalize({ std::cos(pitch) * std::sin(yaw), -std::sin(pitch), std::cos(pitch) * std::cos(yaw) });
		Vector3 up = (std::fabs(dir.y) > 0.99f) ? Vector3{ 0.0f, 0.0f, 1.0f } : Vector3{ 0.0f, 1.0f, 0.0f };

		// Snap the volume's center to whole shadow-map texels in light space, so
		// shadow edges don't shimmer while the camera (the focus) moves smoothly.
		Matrix light_basis = MatrixLookAt({ 0.0f, 0.0f, 0.0f }, dir, up);
		Vector3 f_ls = Vector3Transform(focus, light_basis);
		const float texel = extent / static_cast<float>(res);
		f_ls.x = std::floor(f_ls.x / texel) * texel;
		f_ls.y = std::floor(f_ls.y / texel) * texel;
		Vector3 center = Vector3Transform(f_ls, MatrixInvert(light_basis));

		Camera3D light_cam = { 0 };
		light_cam.position = Vector3Subtract(center, Vector3Scale(dir, extent * 2.0f));
		light_cam.target = center;
		light_cam.up = up;
		light_cam.fovy = extent; // for an ortho camera this is the volume height
		light_cam.projection = CAMERA_ORTHOGRAPHIC;

		// Generous depth range so tall casters above the focus still register.
		double saved_near = rlGetCullDistanceNear();
		double saved_far = rlGetCullDistanceFar();
		rlSetClipPlanes(0.05, extent * 6.0);

		BeginTextureMode(s_ShadowMap);
		ClearBackground(::Color{ 255, 255, 255, 255 }); // clears the depth attachment to 1.0
		BeginMode3D(light_cam);
		s_LightVP = MatrixMultiply(rlGetMatrixModelview(), rlGetMatrixProjection());
		draw_geometry(reg, s_LightVP, false); // depth only, culled to the light's volume
		EndMode3D();
		EndTextureMode();

		rlSetClipPlanes(saved_near, saved_far);

		s_ShadowsReady = true;
	}

	void render_world(const me::components::TransformComponent* override_transform, const me::components::CameraComponent* override_cam) {
		auto& reg = me::get_registry();

		Camera3D rayCam = { 0 };
		rayCam.position = { 10.0f, 10.0f, 10.0f };
		rayCam.target = { 0.0f, 0.0f, 0.0f };
		rayCam.up = { 0.0f, 1.0f, 0.0f };
		rayCam.fovy = 45.0f;
		rayCam.projection = CAMERA_PERSPECTIVE;

		// ==========================================
		// 1. WHICH CAMERA ARE WE USING?
		// ==========================================
		if (override_transform && override_cam) {
			rayCam.position = override_transform->world_position();
			rayCam.target = { override_cam->target.x, override_cam->target.y, override_cam->target.z };
			rayCam.up = { override_cam->up.x, override_cam->up.y, override_cam->up.z };
			rayCam.fovy = override_cam->fov;
			rayCam.projection = override_cam->projection;
		} else {
			for (auto [e, cam] : reg.view<me::components::CameraComponent>()) {
				if (cam.active) {
					auto* t = reg.try_get_component<me::components::TransformComponent>(e);
					if (t) {
						rayCam.position = t->world_position();
						rayCam.target = { cam.target.x, cam.target.y, cam.target.z };
						rayCam.up = { cam.up.x, cam.up.y, cam.up.z };
						rayCam.fovy = cam.fov;
						rayCam.projection = cam.projection;
						break;
					}
				}
			}
		}

		// ==========================================
		// 2. EXTRACT LIGHTS & INJECT UNIFORMS
		// ==========================================
		if (s_LightingEnabled) {
			Vector3 viewPos = rayCam.position;
			SetShaderValue(s_LightingShader, s_ViewPosLoc, &viewPos, SHADER_UNIFORM_VEC3);

			// --- A. Point Lights ---
			int active_lights = 0;
			for (auto [e, l, t] : reg.view<me::components::LightComponent, me::components::TransformComponent>()) {
				(void)e;
				if (active_lights >= MAX_LIGHTS) break;
				{
					Vector3 pos = t.world_position(); // a child light follows its parent
					Vector3 col = { l.color.r / 255.0f, l.color.g / 255.0f, l.color.b / 255.0f };
					SetShaderValue(s_LightingShader, s_LightPosLoc[active_lights], &pos, SHADER_UNIFORM_VEC3);
					SetShaderValue(s_LightingShader, s_LightColorLoc[active_lights], &col, SHADER_UNIFORM_VEC3);
					SetShaderValue(s_LightingShader, s_LightIntensityLoc[active_lights], &l.intensity, SHADER_UNIFORM_FLOAT);
					active_lights++;
				}
			}
			SetShaderValue(s_LightingShader, s_LightCountLoc, &active_lights, SHADER_UNIFORM_INT);

			// --- B. Directional Light ---
			int has_dir_light = 0;
			auto dir_view = reg.view<me::components::DirectionalLightComponent>();
			auto dir_it = dir_view.begin();
			if (dir_it != dir_view.end()) {
				auto [dir_e, dl] = *dir_it;
				if (auto* t = reg.try_get_component<me::components::TransformComponent>(dir_e)) {
					has_dir_light = 1;

					float pitch = t->rotation.x * DEG2RAD;
					float yaw = t->rotation.y * DEG2RAD;
					Vector3 dir = { std::cos(pitch) * std::sin(yaw), -std::sin(pitch), std::cos(pitch) * std::cos(yaw) };
					dir = Vector3Normalize(dir);

					Vector3 col = { dl.color.r / 255.0f, dl.color.g / 255.0f, dl.color.b / 255.0f };
					SetShaderValue(s_LightingShader, s_DirLightDirLoc, &dir, SHADER_UNIFORM_VEC3);
					SetShaderValue(s_LightingShader, s_DirLightColorLoc, &col, SHADER_UNIFORM_VEC3);
					SetShaderValue(s_LightingShader, s_DirLightIntensityLoc, &dl.intensity, SHADER_UNIFORM_FLOAT);
				}
			}
			SetShaderValue(s_LightingShader, s_HasDirLightLoc, &has_dir_light, SHADER_UNIFORM_INT);

			// --- C. Shadow map (rendered earlier this frame by render_shadows) ---
			int shadows_on = (s_ShadowsReady && has_dir_light == 1) ? 1 : 0;
			SetShaderValue(s_LightingShader, s_ShadowsEnabledLoc, &shadows_on, SHADER_UNIFORM_INT);
			if (shadows_on) {
				SetShaderValueMatrix(s_LightingShader, s_LightVPLoc, s_LightVP);
				int res = s_ShadowMapRes;
				SetShaderValue(s_LightingShader, s_ShadowMapResLoc, &res, SHADER_UNIFORM_INT);

				// Bind the depth texture on a high slot: rlgl's own batched draws
				// only ever touch slot 0, so the binding survives the whole pass.
				rlEnableShader(s_LightingShader.id);
				int slot = 10;
				rlActiveTextureSlot(slot);
				rlEnableTexture(s_ShadowMap.depth.id);
				rlSetUniform(s_ShadowMapLoc, &slot, SHADER_UNIFORM_INT, 1);
				rlActiveTextureSlot(0);
			}
		}

		// ==========================================
		// 3. RENDER SCENE
		// ==========================================
		BeginMode3D(rayCam);
		draw_geometry(reg, MatrixMultiply(rlGetMatrixModelview(), rlGetMatrixProjection()), true);
		EndMode3D();
	}

	bool is_lighting_enabled() { return s_LightingEnabled; }
	void set_lighting_enabled(bool enabled) { s_LightingEnabled = enabled; }

}
