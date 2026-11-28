#pragma once

#include "raytracing_math.hpp"
#include <mini-ecs/registry.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/assets/assets.hpp>

#include <vector>
#include <optional>
#include <algorithm>
#include <numeric>
#include <cstdint>
#include <cmath>
#include <cfloat>

namespace me::raytracing {
	class TriangleBVH;
}

namespace me::assets {
	const me::raytracing::TriangleBVH* internal_get_model_bvh(ModelId id);
}

namespace me::raytracing {

	// The work of one nearest-hit query, for the BVH Cost debug view: the nodes
	// it enters (those whose box the ray crosses, top-level and model BVHs
	// alike) and the shapes and triangles it tests. A model counts through its
	// own nodes and triangles. raytracer.comp counts the same things.
	struct BvhCost {
		int nodes = 0;
		int primitives = 0;
		void node() { ++nodes; }
		void primitive() { ++primitives; }
		int total() const { return nodes + primitives; }
	};

	namespace detail {
		// What the queries count with when nobody asks: nothing (compiled away).
		struct NoCost {
			void node() {}
			void primitive() {}
		};
	}

	// ============================================================
	// BLAS: Triangle BVH (Upgraded to an actual Tree!)
	// ============================================================
	struct TriangleNode {
		AABB     bounds;
		uint32_t left_child = 0;
		uint32_t first_triangle = 0;
		uint32_t triangle_count = 0;

		bool is_leaf() const { return triangle_count > 0; }
	};

	class TriangleBVH {
	public:
		AABB local_bounds;

		void build_from_model(const ::Model& model) {
			m_triangles.clear();
			m_nodes.clear();
			m_triangle_indices.clear();
			local_bounds = AABB();

			// 1. Extract Triangles
			for (int m = 0; m < model.meshCount; m++) {
				const ::Mesh& mesh = model.meshes[m];
				int triangle_count = mesh.triangleCount;
				float* vertices = mesh.vertices;
				unsigned short* indices = mesh.indices;

				for (int i = 0; i < triangle_count; i++) {
					Triangle t;
					if (indices != nullptr) {
						int i0 = indices[i * 3 + 0] * 3; int i1 = indices[i * 3 + 1] * 3; int i2 = indices[i * 3 + 2] * 3;
						t.v0 = { vertices[i0], vertices[i0 + 1], vertices[i0 + 2] };
						t.v1 = { vertices[i1], vertices[i1 + 1], vertices[i1 + 2] };
						t.v2 = { vertices[i2], vertices[i2 + 1], vertices[i2 + 2] };
					} else {
						int i0 = (i * 3 + 0) * 3; int i1 = (i * 3 + 1) * 3; int i2 = (i * 3 + 2) * 3;
						t.v0 = { vertices[i0], vertices[i0 + 1], vertices[i0 + 2] };
						t.v1 = { vertices[i1], vertices[i1 + 1], vertices[i1 + 2] };
						t.v2 = { vertices[i2], vertices[i2 + 1], vertices[i2 + 2] };
					}

					t.v0 = Vector3Transform(t.v0, model.transform);
					t.v1 = Vector3Transform(t.v1, model.transform);
					t.v2 = Vector3Transform(t.v2, model.transform);

					local_bounds.grow(t.v0);
					local_bounds.grow(t.v1);
					local_bounds.grow(t.v2);

					m_triangles.push_back(t);
				}
			}

			if (m_triangles.empty()) return;

			// 2. Setup Indices for Sorting
			m_triangle_indices.resize(m_triangles.size());
			std::iota(m_triangle_indices.begin(), m_triangle_indices.end(), 0u);

			// 3. Build the Tree
			m_nodes.reserve(m_triangles.size() * 2);
			m_nodes.push_back({}); // Root node
			subdivide(0, 0, static_cast<uint32_t>(m_triangle_indices.size()));
		}

		// The nearest triangle hit closer than max_t (model-space units); a caller
		// that already has a hit elsewhere passes its distance to prune the walk.
		bool intersect(const Vector3& local_origin, const Vector3& local_dir, float& out_t, Vector3& out_normal,
			float max_t = FLT_MAX) const {
			detail::NoCost none;
			return intersect(local_origin, local_dir, out_t, out_normal, max_t, none);
		}

		// The same query, adding the nodes it enters and the triangles it tests to `cost`.
		template <class Cost>
		bool intersect(const Vector3& local_origin, const Vector3& local_dir, float& out_t, Vector3& out_normal,
			float max_t, Cost& cost) const {
			if (m_nodes.empty()) return false;

			Vector3 inv_dir = {
				1.0f / (std::abs(local_dir.x) > 1e-8f ? local_dir.x : 1e-8f),
				1.0f / (std::abs(local_dir.y) > 1e-8f ? local_dir.y : 1e-8f),
				1.0f / (std::abs(local_dir.z) > 1e-8f ? local_dir.z : 1e-8f)
			};

			float closest_t = max_t;
			bool hit = false;

			uint32_t stack[64];
			int top = 0;
			stack[top++] = 0;

			while (top > 0) {
				const TriangleNode& node = m_nodes[stack[--top]];

				// Check if the ray hits this box at all
				if (node.bounds.intersect(local_origin, inv_dir, closest_t) == FLT_MAX) {
					continue;
				}
				cost.node();

				if (node.is_leaf()) {
					// We reached the bottom. Test the 1 or 2 triangles inside this tiny box.
					for (uint32_t i = node.first_triangle; i < node.first_triangle + node.triangle_count; ++i) {
						const Triangle& tri = m_triangles[m_triangle_indices[i]];
						cost.primitive();
						float t, u, v;
						if (intersect_triangle(local_origin, local_dir, tri.v0, tri.v1, tri.v2, t, u, v)) {
							if (t > 0.001f && t < closest_t) {
								closest_t = t;
								hit = true;
								Vector3 edge1 = Vector3Subtract(tri.v1, tri.v0);
								Vector3 edge2 = Vector3Subtract(tri.v2, tri.v0);
								out_normal = Vector3Normalize(Vector3CrossProduct(edge1, edge2));
							}
						}
					}
				} else {
					// Push children (closest first for early pruning)
					float tL = m_nodes[node.left_child].bounds.intersect(local_origin, inv_dir, closest_t);
					float tR = m_nodes[node.left_child + 1].bounds.intersect(local_origin, inv_dir, closest_t);

					if (tL != FLT_MAX && tR != FLT_MAX) {
						if (tL <= tR) { stack[top++] = node.left_child + 1; stack[top++] = node.left_child; } else { stack[top++] = node.left_child; stack[top++] = node.left_child + 1; }
					} else if (tL != FLT_MAX) stack[top++] = node.left_child;
					else if (tR != FLT_MAX) stack[top++] = node.left_child + 1;
				}
			}

			if (hit) out_t = closest_t;
			return hit;
		}

	public:
		std::vector<Triangle> m_triangles;
		std::vector<TriangleNode> m_nodes;
		std::vector<uint32_t> m_triangle_indices;

	private:
		// Helper to get the center point of a triangle
		Vector3 get_centroid(const Triangle& t) const {
			return { (t.v0.x + t.v1.x + t.v2.x) / 3.0f, (t.v0.y + t.v1.y + t.v2.y) / 3.0f, (t.v0.z + t.v1.z + t.v2.z) / 3.0f };
		}

		// The SAH Builder for the Triangles
		void subdivide(uint32_t node_idx, uint32_t first, uint32_t count) {
			for (uint32_t i = first; i < first + count; ++i) {
				const Triangle& tri = m_triangles[m_triangle_indices[i]];
				m_nodes[node_idx].bounds.grow(tri.v0);
				m_nodes[node_idx].bounds.grow(tri.v1);
				m_nodes[node_idx].bounds.grow(tri.v2);
			}

			// Stop branching if we have very few triangles in this box
			if (count <= 2) {
				m_nodes[node_idx].first_triangle = first;
				m_nodes[node_idx].triangle_count = count;
				return;
			}

			int best_axis = -1;
			uint32_t best_split = 0;
			float best_cost = FLT_MAX;

			for (int axis = 0; axis < 3; ++axis) {
				std::sort(m_triangle_indices.begin() + first, m_triangle_indices.begin() + first + count,
					[&](uint32_t a, uint32_t b) {
						Vector3 ca = get_centroid(m_triangles[a]);
						Vector3 cb = get_centroid(m_triangles[b]);
						return (&ca.x)[axis] < (&cb.x)[axis];
					});

				std::vector<AABB> left_box(count), right_box(count);
				AABB run{};
				for (uint32_t i = 0; i < count; ++i) {
					const Triangle& tri = m_triangles[m_triangle_indices[first + i]];
					run.grow(tri.v0); run.grow(tri.v1); run.grow(tri.v2);
					left_box[i] = run;
				}
				run = {};
				for (int i = (int)count - 1; i >= 0; --i) {
					const Triangle& tri = m_triangles[m_triangle_indices[first + i]];
					run.grow(tri.v0); run.grow(tri.v1); run.grow(tri.v2);
					right_box[i] = run;
				}

				float parent_sa = m_nodes[node_idx].bounds.surface_area();
				if (parent_sa <= 0.0f) parent_sa = 1.0f;

				for (uint32_t split = 1; split < count; ++split) {
					float cost = (left_box[split - 1].surface_area() * split + right_box[split].surface_area() * (count - split)) / parent_sa;
					if (cost < best_cost) {
						best_cost = cost;
						best_axis = axis;
						best_split = split;
					}
				}
			}

			if (best_axis < 0 || best_cost >= count * 1.0f) {
				m_nodes[node_idx].first_triangle = first;
				m_nodes[node_idx].triangle_count = count;
				return;
			}

			std::sort(m_triangle_indices.begin() + first, m_triangle_indices.begin() + first + count,
				[&](uint32_t a, uint32_t b) {
					Vector3 ca = get_centroid(m_triangles[a]);
					Vector3 cb = get_centroid(m_triangles[b]);
					return (&ca.x)[best_axis] < (&cb.x)[best_axis];
				});

			uint32_t left_child_idx = static_cast<uint32_t>(m_nodes.size());
			m_nodes.push_back({});
			m_nodes.push_back({});

			m_nodes[node_idx].left_child = left_child_idx;

			subdivide(left_child_idx, first, best_split);
			subdivide(left_child_idx + 1, first + best_split, count - best_split);
		}
	};

	// ============================================================
	// AABB CONSTRUCTION — one helper per primitive type
	// ============================================================
	namespace detail {

		// Transforms all 8 unit-cube corners through model_matrix → exact OBB→AABB
		inline AABB aabb_from_cube(const Matrix& m) {
			constexpr Vector3 corners[8] = {
				{-1,-1,-1},{1,-1,-1},{-1,1,-1},{1,1,-1},
				{-1,-1, 1},{1,-1, 1},{-1,1, 1},{1,1, 1}
			};
			AABB box;
			for (auto& c : corners) box.grow(Vector3Transform(c, m));
			return box;
		}

		// Sphere: the unit sphere through the WORLD matrix, as both backends
		// intersect it (an ellipsoid under uneven scale; a child follows its
		// parent). The box half-extent on each axis is the length of that row of
		// the matrix's linear part.
		inline AABB aabb_from_sphere(const Matrix& m) {
			const Vector3 r = {
				std::sqrt(m.m0 * m.m0 + m.m4 * m.m4 + m.m8 * m.m8),
				std::sqrt(m.m1 * m.m1 + m.m5 * m.m5 + m.m9 * m.m9),
				std::sqrt(m.m2 * m.m2 + m.m6 * m.m6 + m.m10 * m.m10)
			};
			return AABB{
				{ m.m12 - r.x, m.m13 - r.y, m.m14 - r.z },
				{ m.m12 + r.x, m.m13 + r.y, m.m14 + r.z }
			};
		}

		// Plane: a large finite slab so SAH cost doesn't blow up. The slab is
		// thin in the normal direction and huge in the tangent directions, which
		// are the entity's local x and z axes through its WORLD matrix.
		inline AABB aabb_from_plane(const Matrix& m) {
			constexpr float HALF_EXTENT = 1000.0f;
			constexpr float THICKNESS = 0.01f;

			const Vector3 centre = { m.m12, m.m13, m.m14 };
			const Vector3 ax = Vector3Scale(Vector3Normalize({ m.m0, m.m1, m.m2 }), HALF_EXTENT);
			const Vector3 az = Vector3Scale(Vector3Normalize({ m.m8, m.m9, m.m10 }), HALF_EXTENT);
			AABB box;
			for (float sx : { -1.0f, 1.0f }) {
				for (float sz : { -1.0f, 1.0f }) {
					box.grow(Vector3Add(centre, Vector3Add(Vector3Scale(ax, sx), Vector3Scale(az, sz))));
				}
			}
			Vector3 n = Vector3Normalize(Vector3CrossProduct(az, ax));
			box.min.x -= std::abs(n.x) * THICKNESS;  box.max.x += std::abs(n.x) * THICKNESS;
			box.min.y -= std::abs(n.y) * THICKNESS;  box.max.y += std::abs(n.y) * THICKNESS;
			box.min.z -= std::abs(n.z) * THICKNESS;  box.max.z += std::abs(n.z) * THICKNESS;
			return box;
		}

		inline AABB aabb_from_model(const me::components::TransformComponent& t, const me::components::Model3DComponent& m) {
			const auto* blas = me::assets::internal_get_model_bvh(m.model);
			if (!blas || !blas->local_bounds.valid()) return {};

			// Transform all 8 corners of the model's bounding box to world space
			Vector3 corners[8] = {
				{blas->local_bounds.min.x, blas->local_bounds.min.y, blas->local_bounds.min.z},
				{blas->local_bounds.max.x, blas->local_bounds.min.y, blas->local_bounds.min.z},
				{blas->local_bounds.min.x, blas->local_bounds.max.y, blas->local_bounds.min.z},
				{blas->local_bounds.max.x, blas->local_bounds.max.y, blas->local_bounds.min.z},
				{blas->local_bounds.min.x, blas->local_bounds.min.y, blas->local_bounds.max.z},
				{blas->local_bounds.max.x, blas->local_bounds.min.y, blas->local_bounds.max.z},
				{blas->local_bounds.min.x, blas->local_bounds.max.y, blas->local_bounds.max.z},
				{blas->local_bounds.max.x, blas->local_bounds.max.y, blas->local_bounds.max.z}
			};

			AABB box;
			for (auto& c : corners) box.grow(Vector3Transform(c, t.model_matrix));
			return box;
		}

		inline AABB compute_aabb(const me::components::TransformComponent& t,
			const me::components::Shape3DComponent& s) {
			switch (s.type) {
			case me::components::Shape3DComponent::Cube:   return aabb_from_cube(t.model_matrix);
			case me::components::Shape3DComponent::Sphere: return aabb_from_sphere(t.model_matrix);
			case me::components::Shape3DComponent::Plane:  return aabb_from_plane(t.model_matrix);
			}
			return {};
		}

		// A primitive's material as the tracer shades it, in linear space.
		struct Surface {
			Vector3 base_color{ 1.0f, 1.0f, 1.0f };
			float   roughness = 1.0f;
			float   metallic = 0.0f;
			Vector3 emission{ 0.0f, 0.0f, 0.0f };
			float   transmission = 0.0f;
			float   ior = 1.0f;
			float   tint_strength = 1.0f;
		};

		// The entity's MaterialComponent, or else a plain diffuse surface in the
		// shape colour / model tint. sRGB to linear with the usual pow 2.2.
		inline Surface surface_of(me::Registry& registry, me::entity::entity_id e, const me::Color& fallback) {
			const auto to_linear = [](const me::Color& c) {
				return Vector3{ std::pow(c.r / 255.0f, 2.2f), std::pow(c.g / 255.0f, 2.2f), std::pow(c.b / 255.0f, 2.2f) };
			};
			Surface s;
			if (const auto* mat = registry.try_get_component<me::components::MaterialComponent>(e)) {
				s.base_color = to_linear(mat->albedo);
				s.roughness = mat->roughness;
				s.metallic = mat->metallic;
				s.emission = Vector3Scale(s.base_color, mat->emission_power);
				s.transmission = mat->transmission;
				s.ior = mat->ior;
				s.tint_strength = mat->tint_strength;
			} else {
				s.base_color = to_linear(fallback);
			}
			return s;
		}

	} // namespace detail

	// ============================================================
	// BVHNode
	// ============================================================
	struct BVHNode {
		AABB     bounds;

		// 0 = leaf, > 0 = index of the left child (right child is always left+1)
		uint32_t left_child = 0;

		// Leaf data — "triangle" == primitive entity for now.
		uint32_t first_triangle_index = 0;
		uint32_t triangle_count = 0; // 0 means internal node

		bool is_leaf()    const { return triangle_count > 0; }
		uint32_t right_child() const { return left_child + 1; }
	};

	// ============================================================
	// BVH
	// ============================================================
	class BVH {
	public:
		// ----------------------------------------------------------
		// Build
		// Scans the registry for every entity with Shape3DComponent or Model3DComponent,
		// then partitions them with the Surface Area Heuristic.
		// ----------------------------------------------------------
		void build(me::Registry& registry) {
			m_nodes.clear();
			m_prim_indices.clear();
			m_prims.clear();

			for (auto [e, t] : registry.view<me::components::TransformComponent>()) {
				auto* shape = registry.try_get_component<me::components::Shape3DComponent>(e);
				auto* model = registry.try_get_component<me::components::Model3DComponent>(e);
				if (!shape && !model) continue;

				// Everything a ray test needs, read from the entity once here:
				// traversal then never touches the registry (each lookup hashed a
				// type and probed a map) nor inverts a matrix per test.
				Prim prim;
				prim.entity = e;
				prim.world = t.model_matrix;
				prim.inv_world = MatrixInvert(t.model_matrix);
				if (shape) {
					prim.aabb = detail::compute_aabb(t, *shape);
					const Matrix& m = t.model_matrix;
					switch (shape->type) {
					case me::components::Shape3DComponent::Sphere: {
						// The unit sphere through the WORLD matrix, as on the GPU, so a
						// child sphere follows its parent. Uniform scale (the usual case)
						// is a plain world-space sphere; uneven scale makes an ellipsoid,
						// intersected in local space.
						const Vector3 c0 = { m.m0, m.m1, m.m2 }, c1 = { m.m4, m.m5, m.m6 }, c2 = { m.m8, m.m9, m.m10 };
						const float s0 = Vector3DotProduct(c0, c0);
						const float tol = 1e-5f * s0;
						const bool uniform = std::abs(s0 - Vector3DotProduct(c1, c1)) <= tol &&
							std::abs(s0 - Vector3DotProduct(c2, c2)) <= tol &&
							std::abs(Vector3DotProduct(c0, c1)) + std::abs(Vector3DotProduct(c0, c2)) +
							std::abs(Vector3DotProduct(c1, c2)) <= tol;
						prim.kind = uniform ? Prim::Kind::Sphere : Prim::Kind::Ellipsoid;
						prim.centre = { m.m12, m.m13, m.m14 };
						prim.radius = std::sqrt(s0);
						break;
					}
					case me::components::Shape3DComponent::Plane:
						// The world plane through the entity's world origin, spanned by
						// its local x and z axes (a child plane follows its parent).
						prim.kind = Prim::Kind::Plane;
						prim.centre = { m.m12, m.m13, m.m14 };
						prim.plane_normal = Vector3Normalize(Vector3CrossProduct({ m.m8, m.m9, m.m10 }, { m.m0, m.m1, m.m2 }));
						break;
					case me::components::Shape3DComponent::Cube:
						prim.kind = Prim::Kind::Cube;
						break;
					}
				} else {
					prim.aabb = detail::aabb_from_model(t, *model);
					prim.blas = me::assets::internal_get_model_bvh(model->model);
					prim.kind = prim.blas ? Prim::Kind::Model : Prim::Kind::None; // not loaded: never hit
				}
				prim.surface = detail::surface_of(registry, e, shape ? shape->color : model->tint);
				m_prims.push_back(prim);
			}

			if (m_prims.empty()) return;

			// Build an index array so we can sort without touching the prim data
			m_prim_indices.resize(m_prims.size());
			std::iota(m_prim_indices.begin(), m_prim_indices.end(), 0u);

			m_nodes.reserve(m_prims.size() * 2);

			// THE FIX: Push the Root Node at Index 0 before starting recursion!
			m_nodes.push_back({});
			subdivide(0, 0, static_cast<uint32_t>(m_prim_indices.size()));
		}

		// ----------------------------------------------------------
		// Traverse
		// Returns the closest HitPayload within max_dist, or nullopt. Uses only
		// what build() captured: rebuild after the scene changes.
		// ----------------------------------------------------------
		std::optional<HitPayload> traverse(
			const Vector3& origin,
			const Vector3& dir,
			const Vector3& inv_dir,
			float           max_dist) const {
			detail::NoCost none;
			return traverse(origin, dir, inv_dir, max_dist, none);
		}

		// The same query, adding the nodes it enters and the shapes and
		// triangles it tests to `cost` (the BVH Cost debug view).
		template <class Cost>
		std::optional<HitPayload> traverse(
			const Vector3& origin,
			const Vector3& dir,
			const Vector3& inv_dir,
			float           max_dist,
			Cost&           cost) const {
			if (m_nodes.empty()) return std::nullopt;

			float    best_t = max_dist;
			Vector3  best_n{};
			uint32_t best_prim = UINT32_MAX;

			// Explicit stack — avoids recursion overhead, keeps hot data in registers
			uint32_t stack[64];
			int      top = 0;
			stack[top++] = 0; // push root

			while (top > 0) {
				const BVHNode& node = m_nodes[stack[--top]];

				if (node.bounds.intersect(origin, inv_dir, best_t) == FLT_MAX)
					continue; // whole subtree is behind us or farther than best hit
				cost.node();

				if (node.is_leaf()) {
					for (uint32_t i = node.first_triangle_index;
						i < node.first_triangle_index + node.triangle_count; ++i) {
						float t; Vector3 n;
						if (test_primitive(m_prim_indices[i], origin, dir, best_t, t, n, cost)) {
							best_t = t;
							best_n = n;
							best_prim = m_prim_indices[i];
						}
					}
				} else {
					// Visit the nearer child first so we find a close hit quickly
					// and prune more of the tree on subsequent nodes.
					float tL = m_nodes[node.left_child].bounds.intersect(origin, inv_dir, best_t);
					float tR = m_nodes[node.right_child()].bounds.intersect(origin, inv_dir, best_t);

					if (tL != FLT_MAX && tR != FLT_MAX) {
						// Both children are candidates — push far one first
						if (tL <= tR) {
							stack[top++] = node.right_child();
							stack[top++] = node.left_child;
						} else {
							stack[top++] = node.left_child;
							stack[top++] = node.right_child();
						}
					} else if (tL != FLT_MAX) stack[top++] = node.left_child;
					else if (tR != FLT_MAX) stack[top++] = node.right_child();
				}
			}

			if (best_prim == UINT32_MAX) return std::nullopt;

			// The surface is read once, for the hit that won, not for every
			// closer candidate found on the way.
			const Prim& prim = m_prims[best_prim];
			HitPayload p{};
			p.entity = prim.entity;
			p.hit_distance = best_t;
			p.hit_point = Vector3Add(origin, Vector3Scale(dir, best_t));
			p.front_face = Vector3DotProduct(dir, best_n) < 0.0f;
			p.normal = p.front_face ? best_n : Vector3Scale(best_n, -1.0f);
			p.base_color = prim.surface.base_color;
			p.roughness = prim.surface.roughness;
			p.metallic = prim.surface.metallic;
			p.emission = prim.surface.emission;
			p.transmission = prim.surface.transmission;
			p.ior = prim.surface.ior;
			p.tint_strength = prim.surface.tint_strength;
			return p;
		}

		// ----------------------------------------------------------
		// Occlusion (shadow rays)
		// True when an opaque surface lies closer than max_dist. It stops at the
		// first one found, in whatever order, so it does less work than finding
		// the nearest hit. Glass doesn't block: `glass` says whether any was in
		// the way, the only case where the caller needs the nearest-first walk.
		// ----------------------------------------------------------
		bool occluded(const Vector3& origin, const Vector3& dir, const Vector3& inv_dir, float max_dist, bool& glass) const {
			glass = false;
			if (m_nodes.empty()) return false;

			uint32_t stack[64];
			int      top = 0;
			stack[top++] = 0;
			detail::NoCost none;

			while (top > 0) {
				const BVHNode& node = m_nodes[stack[--top]];
				if (node.bounds.intersect(origin, inv_dir, max_dist) == FLT_MAX) continue;

				if (node.is_leaf()) {
					for (uint32_t i = node.first_triangle_index;
						i < node.first_triangle_index + node.triangle_count; ++i) {
						const uint32_t prim = m_prim_indices[i];
						float t; Vector3 n;
						if (!test_primitive(prim, origin, dir, max_dist, t, n, none)) continue;
						if (m_prims[prim].surface.transmission <= 0.0f) return true;
						glass = true;
					}
				} else {
					// No nearest-first order to keep: each child box is tested once,
					// when it is popped.
					stack[top++] = node.right_child();
					stack[top++] = node.left_child;
				}
			}
			return false;
		}

		bool empty() const { return m_nodes.empty(); }

	public:
		// ----------------------------------------------------------
		// Internal primitive record: the entity, its bounds, and what a ray
		// test needs (captured by build()).
		// ----------------------------------------------------------
		struct Prim {
			enum class Kind : uint8_t { None, Sphere, Ellipsoid, Plane, Cube, Model };

			me::entity::entity_id entity = 0;
			AABB                  aabb;
			Kind                  kind = Kind::None;
			Matrix                world{};        // the entity's world matrix
			Matrix                inv_world{};    // and its inverse
			Vector3               centre{};       // sphere centre / point on the plane
			float                 radius = 0.0f;  // uniform sphere
			Vector3               plane_normal{}; // plane
			const TriangleBVH*    blas = nullptr; // model
			detail::Surface       surface;        // material, in linear space
		};

		std::vector<BVHNode>  m_nodes;
		std::vector<uint32_t> m_prim_indices; // sorted during build, stable after
		std::vector<Prim>     m_prims;



	private:
		// ----------------------------------------------------------
		// Build helpers
		// ----------------------------------------------------------

		void subdivide(uint32_t node_idx, uint32_t first, uint32_t count) {

			// Compute the bounding box for this set
			for (uint32_t i = first; i < first + count; ++i)
				m_nodes[node_idx].bounds.grow(m_prims[m_prim_indices[i]].aabb);

			// Leaf: 4 or fewer primitives
			if (count <= 4) {
				m_nodes[node_idx].first_triangle_index = first;
				m_nodes[node_idx].triangle_count = count;
				return;
			}

			// ---- SAH: find best axis + split ----
			int      best_axis = -1;
			uint32_t best_split = 0;
			float    best_cost = FLT_MAX;

			for (int axis = 0; axis < 3; ++axis) {
				// Sort indices along this axis
				std::sort(m_prim_indices.begin() + first,
					m_prim_indices.begin() + first + count,
					[&](uint32_t a, uint32_t b) {
						auto ca = m_prims[a].aabb.centroid();
						auto cb = m_prims[b].aabb.centroid();
						return (&ca.x)[axis] < (&cb.x)[axis];
					});

				// Left-to-right and right-to-left prefix AABBs
				std::vector<AABB> left_box(count), right_box(count);
				AABB run{};
				for (uint32_t i = 0; i < count; ++i) {
					run.grow(m_prims[m_prim_indices[first + i]].aabb);
					left_box[i] = run;
				}
				run = {};
				for (int i = (int)count - 1; i >= 0; --i) {
					run.grow(m_prims[m_prim_indices[first + i]].aabb);
					right_box[i] = run;
				}

				// Evaluate each candidate split position
				float parent_sa = m_nodes[node_idx].bounds.surface_area();
				if (parent_sa <= 0.0f) parent_sa = 1.0f; // guard for degenerate boxes

				for (uint32_t split = 1; split < count; ++split) {
					float cost = (left_box[split - 1].surface_area() * split
						+ right_box[split].surface_area() * (count - split))
						/ parent_sa;

					if (cost < best_cost) {
						best_cost = cost;
						best_axis = axis;
						best_split = split;
					}
				}
			}

			// If a leaf is cheaper than any split, make one
			constexpr float LEAF_PRIM_COST = 1.0f;
			if (best_axis < 0 || best_cost >= count * LEAF_PRIM_COST) {
				m_nodes[node_idx].first_triangle_index = first;
				m_nodes[node_idx].triangle_count = count;
				return;
			}

			// Re-sort on the winning axis (last sort was on the last axis tried)
			std::sort(m_prim_indices.begin() + first,
				m_prim_indices.begin() + first + count,
				[&](uint32_t a, uint32_t b) {
					auto ca = m_prims[a].aabb.centroid();
					auto cb = m_prims[b].aabb.centroid();
					return (&ca.x)[best_axis] < (&cb.x)[best_axis];
				});

			// Allocate both children simultaneously so they are contiguous in memory
			uint32_t left_child_idx = static_cast<uint32_t>(m_nodes.size());
			m_nodes.push_back({}); // Allocate Left Child
			m_nodes.push_back({}); // Allocate Right Child

			// Assign the left child index to the current node
			m_nodes[node_idx].left_child = left_child_idx;

			// Recurse using the newly allocated node indices
			subdivide(left_child_idx, first, best_split);
			subdivide(left_child_idx + 1, first + best_split, count - best_split);
		}

		// ----------------------------------------------------------
		// Primitive intersection: the distance and normal of a hit closer than
		// max_dist. The normal points out of the surface (a plane's faces the
		// ray); traverse() flips it for back faces. A shape counts as one test
		// in `cost`; a model, through its triangle BVH.
		// ----------------------------------------------------------
		template <class Cost>
		bool test_primitive(
			uint32_t       prim_idx,
			const Vector3& origin,
			const Vector3& dir,
			float          max_dist,
			float&         out_t,
			Vector3&       out_normal,
			Cost&          cost) const {
			const Prim& prim = m_prims[prim_idx];
			float t_hit = FLT_MAX;
			if (prim.kind != Prim::Kind::Model && prim.kind != Prim::Kind::None) cost.primitive();

			switch (prim.kind) {
			case Prim::Kind::Sphere: {
				if (!intersect_sphere(origin, dir, prim.centre, prim.radius, t_hit) || t_hit >= max_dist) return false;
				const Vector3 hp = Vector3Add(origin, Vector3Scale(dir, t_hit));
				out_normal = Vector3Normalize(Vector3Subtract(hp, prim.centre));
				break;
			}
			case Prim::Kind::Ellipsoid: {
				// The unit sphere in local space.
				const Matrix& inv = prim.inv_world;
				const Vector3 lo = Vector3Transform(origin, inv);
				Vector3 ld = Vector3Subtract(Vector3Transform(Vector3Add(origin, dir), inv), lo);
				const float scale = Vector3Length(ld); // a world distance d spans d*scale locally
				if (scale <= 0.0f) return false;
				ld = Vector3Scale(ld, 1.0f / scale);
				const float b = 2.0f * Vector3DotProduct(lo, ld);
				const float c = Vector3DotProduct(lo, lo) - 1.0f;
				const float disc = b * b - 4.0f * c;
				if (disc < 0.0f) return false;
				const float sq = std::sqrt(disc);
				float tl = (-b - sq) * 0.5f;
				if (tl < 0.001f) tl = (-b + sq) * 0.5f;
				if (tl < 0.001f) return false;
				t_hit = tl / scale;
				if (t_hit >= max_dist) return false;
				// Normal: the local hit point through the inverse transpose.
				const Vector3 lh = Vector3Add(lo, Vector3Scale(ld, tl));
				out_normal = Vector3Normalize({
					inv.m0 * lh.x + inv.m1 * lh.y + inv.m2 * lh.z,
					inv.m4 * lh.x + inv.m5 * lh.y + inv.m6 * lh.z,
					inv.m8 * lh.x + inv.m9 * lh.y + inv.m10 * lh.z });
				break;
			}
			case Prim::Kind::Plane: {
				const Vector3& pn = prim.plane_normal;
				if (!intersect_plane(origin, dir, prim.centre, pn, t_hit) || t_hit >= max_dist) return false;
				out_normal = Vector3DotProduct(pn, dir) < 0.0f ? pn : Vector3Scale(pn, -1.0f);
				break;
			}
			case Prim::Kind::Cube:
				if (!intersect_obb(origin, dir, prim.world, prim.inv_world, t_hit, out_normal) || t_hit >= max_dist) return false;
				break;
			case Prim::Kind::Model: {
				// Two-level BVH: the ray into the model's space, then its triangles.
				const Matrix& inv = prim.inv_world;
				const Vector3 lo = Vector3Transform(origin, inv);
				const Vector3 ld_raw = Vector3Subtract(Vector3Transform(Vector3Add(origin, dir), inv), lo);
				const float scale = Vector3Length(ld_raw); // a world distance d spans d*scale locally
				const Vector3 ld = Vector3Normalize(ld_raw);
				float t_local;
				Vector3 n;
				// The best hit so far, in model units, prunes the triangle walk.
				if (!prim.blas->intersect(lo, ld, t_local, n, max_dist * scale, cost)) return false;
				// The exact world distance, from the hit point brought back to world space.
				const Vector3 world_hit = Vector3Transform(Vector3Add(lo, Vector3Scale(ld, t_local)), prim.world);
				t_hit = Vector3Distance(origin, world_hit);
				if (t_hit >= max_dist) return false;
				// Normal through the inverse transpose (translation ignored).
				out_normal = Vector3Normalize({
					n.x * inv.m0 + n.y * inv.m1 + n.z * inv.m2,
					n.x * inv.m4 + n.y * inv.m5 + n.z * inv.m6,
					n.x * inv.m8 + n.y * inv.m9 + n.z * inv.m10 });
				break;
			}
			case Prim::Kind::None:
				return false;
			}

			out_t = t_hit;
			return true;
		}
	};


} // namespace me::raytracing