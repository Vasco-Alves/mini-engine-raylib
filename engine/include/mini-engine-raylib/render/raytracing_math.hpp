#pragma once
#include <raymath.h>
#include <cfloat>
#include <cstdint>
#include <algorithm>
#include <cmath>

namespace me::raytracing {

	// A pure mathematical Ray
	struct Ray {
		Vector3 origin;
		Vector3 direction;
	};

	// The result of an intersection
	struct HitPayload {
		float   hit_distance;
		Vector3 hit_point;
		Vector3 normal;
		Vector3 base_color;
		float   roughness;
		float   metallic;
		Vector3 emission;
		float   transmission;
		float   ior;
		float   tint_strength; // Beer–Lambert density multiplier (0 = always clear)
		bool    front_face; // Are we entering the glass, or exiting it?
		uint32_t entity = 0; // the entity that was hit (editor picking); 0 = none
	};

	// A raw 3D Triangle
	struct Triangle {
		Vector3 v0;
		Vector3 v1;
		Vector3 v2;
		// TODO: add normals and UVs here for texturing
	};

	// Axis-Aligned Bounding Box (Used for the BVH)
	struct AABB {
		Vector3 min = { FLT_MAX,  FLT_MAX,  FLT_MAX };
		Vector3 max = { -FLT_MAX, -FLT_MAX, -FLT_MAX };

		void grow(const Vector3& p) {
			min.x = std::min(min.x, p.x);  min.y = std::min(min.y, p.y);  min.z = std::min(min.z, p.z);
			max.x = std::max(max.x, p.x);  max.y = std::max(max.y, p.y);  max.z = std::max(max.z, p.z);
		}

		void grow(const AABB& b) {
			if (b.min.x != FLT_MAX) { grow(b.min); grow(b.max); }
		}

		// Half surface area — used by the SAH cost function.
		// We use half-SA so the numbers stay smaller; ratios are identical.
		float surface_area() const {
			float ex = max.x - min.x;
			float ey = max.y - min.y;
			float ez = max.z - min.z;
			return ex * ey + ey * ez + ez * ex; // half surface area
		}

		// Slab-based ray/AABB intersection.
		// inv_dir must be pre-computed by the caller (1/ray_dir per component).
		// Returns the entry t-value, or FLT_MAX on a miss.
		// max_dist lets shadow rays reject the node early without a full traversal.
		float intersect(const Vector3& origin, const Vector3& inv_dir, float max_dist) const {
			float tx1 = (min.x - origin.x) * inv_dir.x;
			float tx2 = (max.x - origin.x) * inv_dir.x;
			float ty1 = (min.y - origin.y) * inv_dir.y;
			float ty2 = (max.y - origin.y) * inv_dir.y;
			float tz1 = (min.z - origin.z) * inv_dir.z;
			float tz2 = (max.z - origin.z) * inv_dir.z;

			float t_min = std::max(std::max(std::min(tx1, tx2), std::min(ty1, ty2)), std::min(tz1, tz2));
			float t_max = std::min(std::min(std::max(tx1, tx2), std::max(ty1, ty2)), std::max(tz1, tz2));

			if (t_max < 0.0f || t_min > t_max || t_min > max_dist) return FLT_MAX;
			return t_min;
		}

		Vector3 centroid() const {
			return { (min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f, (min.z + max.z) * 0.5f };
		}

		bool valid() const { return min.x != FLT_MAX; }
	};

	// --- Intersections ---
	bool  intersect_sphere(const Vector3& ray_origin, const Vector3& ray_dir, const Vector3& center, float radius, float& out_t);
	bool  intersect_plane(const Vector3& ray_origin, const Vector3& ray_dir, const Vector3& center, const Vector3& normal, float& out_t);
	bool  intersect_obb(const Vector3& ray_origin, const Vector3& ray_dir, const Matrix& model_matrix, float& out_t, Vector3& out_normal);
	// Same, with the inverse of model_matrix already at hand (the CPU tracer
	// computes it once per BVH build instead of once per ray test).
	bool  intersect_obb(const Vector3& ray_origin, const Vector3& ray_dir, const Matrix& model_matrix, const Matrix& inv_model,
		float& out_t, Vector3& out_normal);
	float intersect_aabb(const Vector3& ray_origin, const Vector3& ray_dir, const AABB& box); // legacy, kept for compat
	bool intersect_triangle(const Vector3& ray_origin, const Vector3& ray_dir, const Vector3& v0, const Vector3& v1, const Vector3& v2, float& out_t, float& out_u, float& out_v);
	Vector3 refract(const Vector3& uv, const Vector3& n, float etai_over_etat);
	float   reflectance(float cosine, float ref_idx);

	// --- Quasi-Monte Carlo
	inline uint32_t pcg_hash(uint32_t& seed) {
		uint32_t state = seed * 747796405u + 2891336453u;
		uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
		seed = (word >> 22u) ^ word;
		return seed;
	}

	inline float random_float(uint32_t& seed) {
		return (float)pcg_hash(seed) / (float)UINT32_MAX;
	}

	inline Vector3 random_unit_vector(uint32_t& seed) {
		while (true) {
			Vector3 p = { random_float(seed) * 2.0f - 1.0f, random_float(seed) * 2.0f - 1.0f, random_float(seed) * 2.0f - 1.0f };
			float len_sq = Vector3DotProduct(p, p);
			if (len_sq > 0.001f && len_sq <= 1.0f) {
				float inv_len = 1.0f / std::sqrt(len_sq);
				return Vector3{ p.x * inv_len, p.y * inv_len, p.z * inv_len };
			}
		}
	}

	inline float halton(uint32_t index, uint32_t base) {
		float f = 1.0f;
		float r = 0.0f;
		while (index > 0) {
			f = f / (float)base;
			r = r + f * (float)(index % base);
			index = index / base;
		}
		return r;
	}

	Vector3 sample_sky(const Vector3& dir);

	// --- GGX microfacet BRDF (Cook-Torrance, metallic-roughness) ---
	// The opaque surface model of both path tracer backends (raytracer.comp has
	// the same functions): the GGX distribution with separable Smith masking and
	// Schlick's Fresnel term, F0 = 4% for non-metals and the base colour for
	// metals, plus a Lambert lobe for the light the specular lobe doesn't
	// reflect (its directional albedo), weighted by 1 - metallic. Roughness is
	// perceptual: the GGX width is its square.

	// Roughness below which the specular lobe counts as sharp. Its reflections
	// of emissive objects then come from the bounce ray rather than from next
	// event estimation, which would seldom land inside so narrow a lobe and
	// spike when it did; point and directional lights, which no ray can hit,
	// are reflected through a lobe at least this wide.
	constexpr float SHARP_ROUGHNESS = 0.2f;
	constexpr float SHARP_ALPHA = SHARP_ROUGHNESS * SHARP_ROUGHNESS;

	float   luminance(const Vector3& c);
	float   ggx_alpha(float roughness);       // GGX width: roughness squared, kept off zero
	float   ggx_D(float n_h, float alpha);    // normal distribution
	float   smith_G1(float n_x, float alpha); // masking of one direction (Smith, GGX)
	Vector3 fresnel_schlick(float cos_t, const Vector3& f0);
	// What the specular lobe reflects in all of the light arriving along v,
	// n_v = dot(n, v): its directional albedo, interpolated from a table of the
	// lobe's own albedo over dot(n, v) and roughness (the specular_albedo_lut
	// tool writes it into raytracing_math.cpp). Splitting the light with it
	// rather than with F(n.v), which tends to 1 edge-on at any roughness, keeps
	// rough surfaces from turning black when seen edge-on: the specular lobe of
	// a rough surface can't reflect what that F would take from the diffuse one.
	constexpr int SPECULAR_LUT_SIZE = 32;
	// The specular lobe's albedo with the multiple-scattering compensation below.
	Vector3 specular_albedo(const Vector3& f0, float n_v, float roughness);
	// Multiple-scattering compensation (Turquin 2019): single-scattering GGX
	// loses the light that bounces between microfacets more than once (up to
	// 70% for a white metal at roughness 1), so the lobe is scaled by
	// 1 + F0 (1 - E1) / E1, E1 being the albedo of a white lobe: a white lobe
	// then reflects all the light, and rough metals keep their brightness.
	Vector3 multiple_scattering_factor(const Vector3& f0, float n_v, float roughness);
	// The table itself, (A, B) pairs row by row: one row per roughness from 0
	// to 1, one pair per dot(n, v) at the centre of each of SPECULAR_LUT_SIZE
	// cells. The GPU backend samples it from a texture made of these numbers.
	const float* specular_albedo_table();
	// Two unit vectors completing n to an orthonormal basis (Duff et al. 2017).
	void    orthonormal_basis(const Vector3& n, Vector3& t, Vector3& b);
	// A microfacet normal drawn from the normals of the GGX surface that are
	// visible from v_local (unit, z up), in local space (Heitz 2018).
	Vector3 sample_ggx_vndf(const Vector3& v_local, float alpha, float u1, float u2);

	// An opaque shading point, ready for the BRDF.
	struct Shading {
		Vector3 n;        // unit surface normal, on the viewer's side
		Vector3 v;        // unit direction to the viewer
		float   n_v;      // dot(n, v), kept off zero
		Vector3 f0;       // specular reflectance at normal incidence
		Vector3 spec_albedo; // what the specular lobe reflects in all (specular_albedo)
		Vector3 ms;       // its multiple-scattering compensation (multiple_scattering_factor)
		Vector3 diffuse;  // Lambert albedo: base colour * (1 - spec_albedo) * (1 - metallic)
		float   alpha;    // GGX width
		bool    sharp;    // roughness below SHARP_ROUGHNESS
		float   p_spec;   // chance a bounce samples the specular lobe
	};
	Shading make_shading(const Vector3& n, const Vector3& v, const Vector3& base_color, float roughness, float metallic);

	// The BRDF for light arriving from l (unit; the cosine is not included).
	// spec_alpha is the specular lobe's width, or 0 to leave that lobe out.
	Vector3 brdf_eval(const Shading& s, const Vector3& l, float spec_alpha);
	// The density, per solid angle, with which brdf_sample draws l when it
	// takes the specular lobe with chance p_spec (for multiple importance
	// sampling, and checked by the tests).
	float   brdf_pdf(const Shading& s, const Vector3& l, float p_spec);
	// Draws a bounce direction: with chance p_spec the specular lobe, through
	// GGX's visible normals, else the diffuse lobe by the cosine. weight is
	// f * cos / pdf of the lobe taken, divided by the chance of taking it.
	// False when the direction falls below the surface: the path ends there.
	bool    brdf_sample(const Shading& s, float p_spec, uint32_t& seed, Vector3& l, Vector3& weight, bool& specular);

	// --- Debug views ---
	// The colour of a value on the heat scale of the BVH Cost and Bounces views:
	// t from 0 (dark) to 1 (bright), clamped. A display colour, not a linear one.
	// matplotlib's "inferno" map (Nathaniel Smith and Stefan van der Walt)
	// sampled at nine points: brighter always means more, also in grey and to
	// colour-blind eyes. raytracer.comp has the same table.
	Vector3 heat_color(float t);

} // namespace me::raytracing