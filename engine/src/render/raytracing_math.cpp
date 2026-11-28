#include "mini-engine-raylib/render/raytracing_math.hpp"
#include <cmath>

namespace me::raytracing {

	// Local EPSILON for intersection tests.
	// Using a named constant avoids relying on any macro from raylib or elsewhere.
	static constexpr float RT_EPSILON = 1e-8f;
	// Minimum hit distance — keeps self-intersection acne off surfaces.
	static constexpr float RAY_TMIN = 0.001f;

	bool intersect_sphere(const Vector3& ray_origin, const Vector3& ray_dir, const Vector3& center, float radius, float& out_t) {
		Vector3 oc = Vector3Subtract(ray_origin, center);
		float a = Vector3DotProduct(ray_dir, ray_dir);
		float b = 2.0f * Vector3DotProduct(oc, ray_dir);
		float c = Vector3DotProduct(oc, oc) - (radius * radius);
		float discriminant = (b * b) - (4.0f * a * c);

		if (discriminant > 0.0f) {
			float sqrt_d = std::sqrt(discriminant);
			float inv2a = 1.0f / (2.0f * a);

			// Try the near hit first; fall through to the far hit when the ray
			// origin is inside the sphere (near hit is behind us).
			float t = (-b - sqrt_d) * inv2a;
			if (t < RAY_TMIN)
				t = (-b + sqrt_d) * inv2a; // far hit (exit point)

			if (t > RAY_TMIN) {
				out_t = t;
				return true;
			}
		}
		return false;
	}

	bool intersect_plane(const Vector3& ray_origin, const Vector3& ray_dir, const Vector3& center, const Vector3& normal, float& out_t) {
		float denom = Vector3DotProduct(normal, ray_dir);
		if (std::abs(denom) > RT_EPSILON) {
			Vector3 oc = Vector3Subtract(center, ray_origin);
			float t = Vector3DotProduct(oc, normal) / denom;
			if (t > RAY_TMIN) {
				out_t = t;
				return true;
			}
		}
		return false;
	}

	bool intersect_obb(const Vector3& ray_origin, const Vector3& ray_dir, const Matrix& model_matrix, float& out_t, Vector3& out_normal) {
		return intersect_obb(ray_origin, ray_dir, model_matrix, MatrixInvert(model_matrix), out_t, out_normal);
	}

	bool intersect_obb(const Vector3& ray_origin, const Vector3& ray_dir, const Matrix& model_matrix, const Matrix& inv_model,
		float& out_t, Vector3& out_normal) {
		Vector3 local_origin = Vector3Transform(ray_origin, inv_model);
		Vector3 local_target = Vector3Transform(Vector3Add(ray_origin, ray_dir), inv_model);

		// IMPORTANT: local_dir must be normalized so that t values from the slab
		// test are in local-space units. We later convert the hit point back to
		// world space to get the correct physical distance, exactly like the
		// Model3D path in bvh.hpp does.
		Vector3 local_dir = Vector3Normalize(Vector3Subtract(local_target, local_origin));

		float t_min = -FLT_MAX;
		float t_max = FLT_MAX;
		int   hit_axis = -1;
		float hit_sign = 1.0f;
		int   exit_axis = -1;
		float exit_sign = 1.0f;

		// Unit cube spans [-1, 1] on each axis.
		const float halves[3] = { 1.0f, 1.0f, 1.0f };
		const float dirs[3] = { local_dir.x,    local_dir.y,    local_dir.z };
		const float origs[3] = { local_origin.x, local_origin.y, local_origin.z };

		for (int axis = 0; axis < 3; ++axis) {
			if (std::abs(dirs[axis]) < RT_EPSILON) {
				// Ray is parallel to this slab — miss if origin is outside.
				if (std::abs(origs[axis]) > halves[axis]) return false;
			} else {
				float inv_d = 1.0f / dirs[axis];
				float t1 = (-halves[axis] - origs[axis]) * inv_d; // near slab
				float t2 = (halves[axis] - origs[axis]) * inv_d; // far slab

				// t1 < t2 means we hit the negative-axis face first → normal points
				// in the negative direction on this axis (sign = -1).
				// After swap, t1 is always the entry; sign tracks which face we enter.
				float sign = -1.0f; // entering from the negative face
				if (t1 > t2) {
					std::swap(t1, t2);
					sign = 1.0f; // entering from the positive face
				}

				if (t1 > t_min) { t_min = t1; hit_axis = axis; hit_sign = sign; }
				// The exit face on this axis is the opposite one → opposite sign.
				if (t2 < t_max) { t_max = t2; exit_axis = axis; exit_sign = -sign; }
				if (t_min > t_max) return false;
			}
		}

		// Entry face when the ray starts outside the box; exit face when it starts
		// inside (a refracted ray traveling through glass needs the back-face hit
		// so Beer–Lambert absorption sees the interior distance) — mirrors the
		// sphere's far-hit fallback above.
		float t_local = t_min;
		int   face_axis = hit_axis;
		float face_sign = hit_sign;
		if (t_min < RAY_TMIN) {
			t_local = t_max;
			face_axis = exit_axis;
			face_sign = exit_sign;
		}
		if (t_local < RAY_TMIN || face_axis < 0) return false;

		// Convert the local-space hit distance back to world-space distance.
		// We reconstruct the world hit point and measure it from the ray origin.
		Vector3 local_hit = Vector3Add(local_origin, Vector3Scale(local_dir, t_local));
		Vector3 world_hit = Vector3Transform(local_hit, model_matrix);
		out_t = Vector3Distance(ray_origin, world_hit);

		// Build the local normal and transform it to world space via the
		// normal matrix (transpose of the inverse model matrix).
		Vector3 local_normal = { 0.0f, 0.0f, 0.0f };
		if (face_axis == 0) local_normal.x = face_sign;
		else if (face_axis == 1) local_normal.y = face_sign;
		else                     local_normal.z = face_sign;

		Matrix normal_matrix = MatrixTranspose(inv_model);
		out_normal.x = local_normal.x * normal_matrix.m0 + local_normal.y * normal_matrix.m4 + local_normal.z * normal_matrix.m8;
		out_normal.y = local_normal.x * normal_matrix.m1 + local_normal.y * normal_matrix.m5 + local_normal.z * normal_matrix.m9;
		out_normal.z = local_normal.x * normal_matrix.m2 + local_normal.y * normal_matrix.m6 + local_normal.z * normal_matrix.m10;
		out_normal = Vector3Normalize(out_normal);

		return true;
	}

	// Legacy brute-force AABB test — kept for compatibility, not used by the BVH.
	float intersect_aabb(const Vector3& ray_origin, const Vector3& ray_dir, const AABB& box) {
		float t_min = -FLT_MAX;
		float t_max = FLT_MAX;

		Vector3 inv_dir = {
			1.0f / (std::abs(ray_dir.x) > RT_EPSILON ? ray_dir.x : RT_EPSILON),
			1.0f / (std::abs(ray_dir.y) > RT_EPSILON ? ray_dir.y : RT_EPSILON),
			1.0f / (std::abs(ray_dir.z) > RT_EPSILON ? ray_dir.z : RT_EPSILON)
		};

		float t1, t2;
		t1 = (box.min.x - ray_origin.x) * inv_dir.x;
		t2 = (box.max.x - ray_origin.x) * inv_dir.x;
		t_min = std::max(t_min, std::min(t1, t2));
		t_max = std::min(t_max, std::max(t1, t2));

		t1 = (box.min.y - ray_origin.y) * inv_dir.y;
		t2 = (box.max.y - ray_origin.y) * inv_dir.y;
		t_min = std::max(t_min, std::min(t1, t2));
		t_max = std::min(t_max, std::max(t1, t2));

		t1 = (box.min.z - ray_origin.z) * inv_dir.z;
		t2 = (box.max.z - ray_origin.z) * inv_dir.z;
		t_min = std::max(t_min, std::min(t1, t2));
		t_max = std::min(t_max, std::max(t1, t2));

		if (t_max >= t_min && t_max > 0.0f) return t_min > 0.0f ? t_min : 0.0f;
		return FLT_MAX;
	}

	bool intersect_triangle(const Vector3& ray_origin, const Vector3& ray_dir,
		const Vector3& v0, const Vector3& v1, const Vector3& v2,
		float& out_t, float& out_u, float& out_v) {

		// Möller–Trumbore algorithm.

		Vector3 edge1 = Vector3Subtract(v1, v0);
		Vector3 edge2 = Vector3Subtract(v2, v0);

		Vector3 h = Vector3CrossProduct(ray_dir, edge2);
		float   a = Vector3DotProduct(edge1, h);

		// Ray is parallel to the triangle plane — no intersection.
		if (a > -EPSILON && a < EPSILON) return false;

		float   f = 1.0f / a;
		Vector3 s = Vector3Subtract(ray_origin, v0);
		float   u = f * Vector3DotProduct(s, h);
		if (u < 0.0f || u > 1.0f) return false;

		Vector3 q = Vector3CrossProduct(s, edge1);
		float   v = f * Vector3DotProduct(ray_dir, q);
		if (v < 0.0f || u + v > 1.0f) return false;

		float t = f * Vector3DotProduct(edge2, q);
		if (t > EPSILON) {
			out_t = t;
			out_u = u;
			out_v = v;
			return true;
		}

		// Line intersects the triangle plane, but the hit is behind the ray origin.
		return false;
	}

	Vector3 refract(const Vector3& uv, const Vector3& n, float etai_over_etat) {
		float cos_theta = std::min(Vector3DotProduct(Vector3Scale(uv, -1.0f), n), 1.0f);
		Vector3 r_out_perp = Vector3Scale(Vector3Add(uv, Vector3Scale(n, cos_theta)), etai_over_etat);

		float perp_len_sq = Vector3DotProduct(r_out_perp, r_out_perp);
		float r_out_parallel_mag = -std::sqrt(std::abs(1.0f - perp_len_sq));
		Vector3 r_out_parallel = Vector3Scale(n, r_out_parallel_mag);

		return Vector3Add(r_out_perp, r_out_parallel);
	}

	float reflectance(float cosine, float ref_idx) {
		// Schlick's approximation for Fresnel reflectance.
		float r0 = (1.0f - ref_idx) / (1.0f + ref_idx);
		r0 = r0 * r0;
		return r0 + (1.0f - r0) * std::pow((1.0f - cosine), 5.0f);
	}

	// ------------------------------------------------------------------
	// GGX microfacet BRDF (see raytracing_math.hpp; raytracer.comp has the
	// same functions, and both backends must stay in step)
	// ------------------------------------------------------------------

	float luminance(const Vector3& c) {
		return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
	}

	float ggx_alpha(float roughness) {
		const float r = std::clamp(roughness, 0.0f, 1.0f);
		return std::max(r * r, 1e-3f);
	}

	float ggx_D(float n_h, float alpha) {
		const float a2 = alpha * alpha;
		const float d = n_h * n_h * (a2 - 1.0f) + 1.0f;
		return a2 / (PI * d * d);
	}

	float smith_G1(float n_x, float alpha) {
		const float a2 = alpha * alpha;
		return 2.0f * n_x / (n_x + std::sqrt(a2 + (1.0f - a2) * n_x * n_x));
	}

	Vector3 fresnel_schlick(float cos_t, const Vector3& f0) {
		const float m = 1.0f - std::clamp(cos_t, 0.0f, 1.0f);
		const float m5 = m * m * m * m * m;
		return { f0.x + (1.0f - f0.x) * m5, f0.y + (1.0f - f0.y) * m5, f0.z + (1.0f - f0.z) * m5 };
	}

	// The specular lobe's albedo E(F0) = F0 * A + B: rows of (A, B) pairs, one
	// row per roughness from 0 to 1, one pair per dot(n, v) at the centre of
	// each of SPECULAR_LUT_SIZE cells.
	// --- generated by specular_albedo_lut: do not edit by hand ---
	static const float kSpecularAlbedoLut[SPECULAR_LUT_SIZE * SPECULAR_LUT_SIZE * 2] = {
		0.0769f, 0.9207f, 0.2138f, 0.7860f, 0.3344f, 0.6656f, 0.4398f, 0.5602f, 0.5313f, 0.4686f, 0.6106f, 0.3894f, 0.6787f, 0.3213f, 0.7369f, 0.2630f, 0.7864f, 0.2136f, 0.8281f, 0.1719f, 0.8631f, 0.1369f, 0.8921f, 0.1079f, 0.9160f, 0.0840f, 0.9354f, 0.0646f, 0.9511f, 0.0489f, 0.9635f, 0.0365f, 0.9733f, 0.0267f, 0.9809f, 0.0191f, 0.9866f, 0.0134f, 0.9909f, 0.0091f, 0.9940f, 0.0060f, 0.9962f, 0.0038f, 0.9977f, 0.0023f, 0.9987f, 0.0013f, 0.9993f, 0.0007f, 0.9996f, 0.0003f, 0.9998f, 0.0002f, 0.9999f, 0.0001f, 1.0000f, 0.0000f, 1.0000f, 0.0000f, 1.0000f, 0.0000f, 1.0000f, 0.0000f,
		0.0770f, 0.9205f, 0.2138f, 0.7860f, 0.3344f, 0.6655f, 0.4397f, 0.5602f, 0.5314f, 0.4686f, 0.6106f, 0.3894f, 0.6787f, 0.3213f, 0.7369f, 0.2631f, 0.7864f, 0.2136f, 0.8281f, 0.1719f, 0.8631f, 0.1369f, 0.8921f, 0.1079f, 0.9160f, 0.0840f, 0.9354f, 0.0646f, 0.9511f, 0.0489f, 0.9635f, 0.0364f, 0.9733f, 0.0267f, 0.9809f, 0.0191f, 0.9866f, 0.0134f, 0.9909f, 0.0091f, 0.9940f, 0.0060f, 0.9962f, 0.0038f, 0.9977f, 0.0023f, 0.9987f, 0.0013f, 0.9993f, 0.0007f, 0.9997f, 0.0003f, 0.9998f, 0.0002f, 0.9999f, 0.0001f, 1.0000f, 0.0000f, 1.0000f, 0.0000f, 1.0000f, 0.0000f, 1.0000f, 0.0000f,
		0.0888f, 0.8714f, 0.2176f, 0.7777f, 0.3363f, 0.6621f, 0.4408f, 0.5584f, 0.5320f, 0.4675f, 0.6109f, 0.3887f, 0.6789f, 0.3208f, 0.7370f, 0.2628f, 0.7865f, 0.2134f, 0.8281f, 0.1718f, 0.8631f, 0.1369f, 0.8920f, 0.1079f, 0.9159f, 0.0840f, 0.9353f, 0.0646f, 0.9510f, 0.0489f, 0.9635f, 0.0365f, 0.9732f, 0.0267f, 0.9808f, 0.0191f, 0.9866f, 0.0134f, 0.9909f, 0.0091f, 0.9939f, 0.0060f, 0.9962f, 0.0038f, 0.9977f, 0.0023f, 0.9987f, 0.0013f, 0.9993f, 0.0007f, 0.9996f, 0.0003f, 0.9998f, 0.0002f, 0.9999f, 0.0001f, 1.0000f, 0.0000f, 1.0000f, 0.0000f, 1.0000f, 0.0000f, 1.0000f, 0.0000f,
		0.1242f, 0.7742f, 0.2294f, 0.7468f, 0.3424f, 0.6489f, 0.4445f, 0.5513f, 0.5341f, 0.4634f, 0.6123f, 0.3860f, 0.6796f, 0.3192f, 0.7373f, 0.2618f, 0.7864f, 0.2128f, 0.8280f, 0.1714f, 0.8629f, 0.1367f, 0.8917f, 0.1079f, 0.9155f, 0.0841f, 0.9351f, 0.0647f, 0.9506f, 0.0490f, 0.9631f, 0.0366f, 0.9730f, 0.0268f, 0.9806f, 0.0192f, 0.9863f, 0.0135f, 0.9906f, 0.0092f, 0.9938f, 0.0061f, 0.9960f, 0.0039f, 0.9976f, 0.0023f, 0.9985f, 0.0014f, 0.9992f, 0.0007f, 0.9995f, 0.0004f, 0.9997f, 0.0002f, 0.9999f, 0.0001f, 0.9999f, 0.0000f, 0.9999f, 0.0000f, 0.9999f, 0.0000f, 0.9999f, 0.0000f,
		0.1838f, 0.6974f, 0.2524f, 0.6857f, 0.3541f, 0.6188f, 0.4514f, 0.5346f, 0.5381f, 0.4533f, 0.6146f, 0.3797f, 0.6807f, 0.3154f, 0.7376f, 0.2594f, 0.7865f, 0.2113f, 0.8274f, 0.1707f, 0.8621f, 0.1363f, 0.8910f, 0.1077f, 0.9148f, 0.0841f, 0.9341f, 0.0648f, 0.9499f, 0.0492f, 0.9624f, 0.0368f, 0.9723f, 0.0270f, 0.9799f, 0.0194f, 0.9858f, 0.0136f, 0.9901f, 0.0093f, 0.9933f, 0.0062f, 0.9955f, 0.0039f, 0.9972f, 0.0024f, 0.9982f, 0.0014f, 0.9989f, 0.0008f, 0.9993f, 0.0004f, 0.9995f, 0.0002f, 0.9996f, 0.0001f, 0.9997f, 0.0000f, 0.9997f, 0.0000f, 0.9997f, 0.0000f, 0.9997f, 0.0000f,
		0.2575f, 0.6303f, 0.2896f, 0.6138f, 0.3737f, 0.5702f, 0.4618f, 0.5047f, 0.5446f, 0.4346f, 0.6180f, 0.3680f, 0.6821f, 0.3076f, 0.7381f, 0.2544f, 0.7860f, 0.2081f, 0.8265f, 0.1687f, 0.8610f, 0.1352f, 0.8895f, 0.1071f, 0.9132f, 0.0840f, 0.9327f, 0.0649f, 0.9483f, 0.0494f, 0.9610f, 0.0370f, 0.9708f, 0.0274f, 0.9787f, 0.0197f, 0.9845f, 0.0139f, 0.9891f, 0.0095f, 0.9923f, 0.0064f, 0.9948f, 0.0041f, 0.9964f, 0.0025f, 0.9974f, 0.0015f, 0.9982f, 0.0008f, 0.9985f, 0.0004f, 0.9990f, 0.0002f, 0.9992f, 0.0001f, 0.9991f, 0.0000f, 0.9992f, 0.0000f, 0.9993f, 0.0000f, 0.9994f, 0.0000f,
		0.3328f, 0.5650f, 0.3411f, 0.5435f, 0.4015f, 0.5116f, 0.4774f, 0.4636f, 0.5524f, 0.4069f, 0.6218f, 0.3490f, 0.6833f, 0.2953f, 0.7376f, 0.2464f, 0.7847f, 0.2026f, 0.8242f, 0.1652f, 0.8587f, 0.1330f, 0.8868f, 0.1060f, 0.9103f, 0.0835f, 0.9300f, 0.0648f, 0.9460f, 0.0495f, 0.9585f, 0.0373f, 0.9686f, 0.0277f, 0.9763f, 0.0201f, 0.9827f, 0.0142f, 0.9872f, 0.0099f, 0.9907f, 0.0066f, 0.9932f, 0.0043f, 0.9950f, 0.0027f, 0.9962f, 0.0016f, 0.9971f, 0.0009f, 0.9977f, 0.0005f, 0.9979f, 0.0002f, 0.9980f, 0.0001f, 0.9984f, 0.0000f, 0.9985f, 0.0000f, 0.9984f, 0.0000f, 0.9984f, 0.0000f,
		0.4049f, 0.5011f, 0.3993f, 0.4802f, 0.4384f, 0.4527f, 0.4986f, 0.4152f, 0.5642f, 0.3711f, 0.6269f, 0.3235f, 0.6852f, 0.2769f, 0.7363f, 0.2336f, 0.7816f, 0.1945f, 0.8206f, 0.1599f, 0.8541f, 0.1295f, 0.8822f, 0.1039f, 0.9056f, 0.0823f, 0.9255f, 0.0642f, 0.9414f, 0.0495f, 0.9544f, 0.0375f, 0.9649f, 0.0280f, 0.9731f, 0.0205f, 0.9792f, 0.0147f, 0.9841f, 0.0103f, 0.9881f, 0.0070f, 0.9907f, 0.0046f, 0.9927f, 0.0029f, 0.9940f, 0.0018f, 0.9952f, 0.0010f, 0.9959f, 0.0006f, 0.9961f, 0.0003f, 0.9965f, 0.0001f, 0.9967f, 0.0001f, 0.9969f, 0.0000f, 0.9968f, 0.0000f, 0.9973f, 0.0000f,
		0.4696f, 0.4411f, 0.4583f, 0.4223f, 0.4822f, 0.3970f, 0.5265f, 0.3671f, 0.5794f, 0.3317f, 0.6344f, 0.2933f, 0.6866f, 0.2552f, 0.7356f, 0.2170f, 0.7777f, 0.1829f, 0.8158f, 0.1517f, 0.8479f, 0.1245f, 0.8757f, 0.1006f, 0.8993f, 0.0801f, 0.9190f, 0.0631f, 0.9352f, 0.0492f, 0.9485f, 0.0375f, 0.9590f, 0.0282f, 0.9676f, 0.0208f, 0.9748f, 0.0151f, 0.9797f, 0.0107f, 0.9837f, 0.0074f, 0.9868f, 0.0049f, 0.9891f, 0.0032f, 0.9910f, 0.0020f, 0.9921f, 0.0012f, 0.9927f, 0.0007f, 0.9938f, 0.0004f, 0.9939f, 0.0002f, 0.9943f, 0.0001f, 0.9943f, 0.0000f, 0.9946f, 0.0000f, 0.9952f, 0.0000f,
		0.5268f, 0.3861f, 0.5142f, 0.3705f, 0.5285f, 0.3471f, 0.5578f, 0.3216f, 0.6007f, 0.2924f, 0.6449f, 0.2617f, 0.6905f, 0.2291f, 0.7335f, 0.1980f, 0.7733f, 0.1689f, 0.8088f, 0.1417f, 0.8396f, 0.1176f, 0.8668f, 0.0959f, 0.8899f, 0.0772f, 0.9098f, 0.0613f, 0.9261f, 0.0483f, 0.9395f, 0.0372f, 0.9509f, 0.0283f, 0.9599f, 0.0211f, 0.9669f, 0.0155f, 0.9732f, 0.0111f, 0.9774f, 0.0078f, 0.9812f, 0.0053f, 0.9837f, 0.0035f, 0.9855f, 0.0022f, 0.9872f, 0.0014f, 0.9887f, 0.0008f, 0.9896f, 0.0004f, 0.9900f, 0.0002f, 0.9902f, 0.0001f, 0.9910f, 0.0001f, 0.9911f, 0.0000f, 0.9916f, 0.0000f,
		0.5788f, 0.3353f, 0.5649f, 0.3223f, 0.5716f, 0.3027f, 0.5911f, 0.2803f, 0.6219f, 0.2558f, 0.6581f, 0.2298f, 0.6963f, 0.2037f, 0.7325f, 0.1778f, 0.7684f, 0.1534f, 0.8009f, 0.1301f, 0.8304f, 0.1088f, 0.8560f, 0.0898f, 0.8787f, 0.0730f, 0.8980f, 0.0590f, 0.9154f, 0.0466f, 0.9289f, 0.0364f, 0.9398f, 0.0280f, 0.9492f, 0.0212f, 0.9576f, 0.0157f, 0.9639f, 0.0114f, 0.9691f, 0.0081f, 0.9728f, 0.0056f, 0.9761f, 0.0038f, 0.9784f, 0.0025f, 0.9807f, 0.0016f, 0.9817f, 0.0009f, 0.9838f, 0.0006f, 0.9842f, 0.0003f, 0.9855f, 0.0002f, 0.9862f, 0.0001f, 0.9867f, 0.0000f, 0.9869f, 0.0000f,
		0.6222f, 0.2910f, 0.6101f, 0.2799f, 0.6122f, 0.2622f, 0.6248f, 0.2430f, 0.6469f, 0.2219f, 0.6721f, 0.2010f, 0.7034f, 0.1788f, 0.7339f, 0.1573f, 0.7641f, 0.1369f, 0.7933f, 0.1169f, 0.8200f, 0.0991f, 0.8434f, 0.0829f, 0.8652f, 0.0683f, 0.8840f, 0.0555f, 0.9002f, 0.0444f, 0.9150f, 0.0351f, 0.9264f, 0.0273f, 0.9361f, 0.0209f, 0.9447f, 0.0158f, 0.9511f, 0.0116f, 0.9573f, 0.0084f, 0.9622f, 0.0059f, 0.9661f, 0.0041f, 0.9687f, 0.0027f, 0.9711f, 0.0018f, 0.9735f, 0.0011f, 0.9752f, 0.0007f, 0.9761f, 0.0004f, 0.9783f, 0.0002f, 0.9794f, 0.0001f, 0.9798f, 0.0000f, 0.9803f, 0.0000f,
		0.6581f, 0.2525f, 0.6485f, 0.2414f, 0.6482f, 0.2274f, 0.6548f, 0.2106f, 0.6704f, 0.1922f, 0.6886f, 0.1743f, 0.7117f, 0.1559f, 0.7371f, 0.1376f, 0.7620f, 0.1207f, 0.7859f, 0.1042f, 0.8092f, 0.0891f, 0.8294f, 0.0751f, 0.8504f, 0.0627f, 0.8689f, 0.0510f, 0.8841f, 0.0417f, 0.8984f, 0.0333f, 0.9091f, 0.0262f, 0.9199f, 0.0203f, 0.9283f, 0.0155f, 0.9368f, 0.0116f, 0.9430f, 0.0085f, 0.9485f, 0.0061f, 0.9527f, 0.0043f, 0.9561f, 0.0029f, 0.9601f, 0.0020f, 0.9623f, 0.0012f, 0.9638f, 0.0008f, 0.9659f, 0.0005f, 0.9677f, 0.0003f, 0.9686f, 0.0001f, 0.9700f, 0.0001f, 0.9714f, 0.0000f,
		0.6881f, 0.2186f, 0.6808f, 0.2084f, 0.6776f, 0.1956f, 0.6828f, 0.1805f, 0.6902f, 0.1662f, 0.7055f, 0.1503f, 0.7213f, 0.1354f, 0.7412f, 0.1201f, 0.7592f, 0.1056f, 0.7801f, 0.0918f, 0.7991f, 0.0788f, 0.8181f, 0.0670f, 0.8355f, 0.0566f, 0.8516f, 0.0470f, 0.8663f, 0.0383f, 0.8804f, 0.0310f, 0.8919f, 0.0247f, 0.9018f, 0.0194f, 0.9108f, 0.0150f, 0.9177f, 0.0114f, 0.9250f, 0.0085f, 0.9312f, 0.0062f, 0.9360f, 0.0044f, 0.9409f, 0.0031f, 0.9443f, 0.0021f, 0.9476f, 0.0014f, 0.9499f, 0.0009f, 0.9527f, 0.0005f, 0.9555f, 0.0003f, 0.9569f, 0.0002f, 0.9586f, 0.0001f, 0.9595f, 0.0000f,
		0.7140f, 0.1880f, 0.7055f, 0.1792f, 0.7018f, 0.1686f, 0.7024f, 0.1561f, 0.7092f, 0.1426f, 0.7176f, 0.1296f, 0.7287f, 0.1167f, 0.7430f, 0.1038f, 0.7591f, 0.0916f, 0.7735f, 0.0799f, 0.7900f, 0.0693f, 0.8047f, 0.0595f, 0.8196f, 0.0503f, 0.8344f, 0.0421f, 0.8472f, 0.0349f, 0.8598f, 0.0286f, 0.8703f, 0.0230f, 0.8792f, 0.0183f, 0.8890f, 0.0143f, 0.8975f, 0.0110f, 0.9040f, 0.0084f, 0.9111f, 0.0062f, 0.9165f, 0.0045f, 0.9219f, 0.0032f, 0.9245f, 0.0022f, 0.9286f, 0.0015f, 0.9319f, 0.0010f, 0.9346f, 0.0006f, 0.9387f, 0.0003f, 0.9404f, 0.0002f, 0.9432f, 0.0001f, 0.9452f, 0.0000f,
		0.7318f, 0.1628f, 0.7250f, 0.1545f, 0.7202f, 0.1448f, 0.7200f, 0.1341f, 0.7235f, 0.1226f, 0.7269f, 0.1115f, 0.7357f, 0.1003f, 0.7451f, 0.0896f, 0.7562f, 0.0794f, 0.7686f, 0.0697f, 0.7806f, 0.0605f, 0.7928f, 0.0521f, 0.8052f, 0.0445f, 0.8163f, 0.0375f, 0.8280f, 0.0313f, 0.8391f, 0.0258f, 0.8496f, 0.0210f, 0.8594f, 0.0169f, 0.8660f, 0.0134f, 0.8731f, 0.0105f, 0.8815f, 0.0080f, 0.8876f, 0.0060f, 0.8941f, 0.0045f, 0.8984f, 0.0032f, 0.9032f, 0.0023f, 0.9070f, 0.0016f, 0.9112f, 0.0010f, 0.9152f, 0.0006f, 0.9177f, 0.0004f, 0.9205f, 0.0002f, 0.9227f, 0.0001f, 0.9254f, 0.0000f,
		0.7470f, 0.1402f, 0.7391f, 0.1329f, 0.7341f, 0.1244f, 0.7331f, 0.1147f, 0.7321f, 0.1057f, 0.7367f, 0.0956f, 0.7387f, 0.0862f, 0.7455f, 0.0771f, 0.7546f, 0.0682f, 0.7609f, 0.0602f, 0.7707f, 0.0526f, 0.7804f, 0.0454f, 0.7884f, 0.0390f, 0.7983f, 0.0332f, 0.8079f, 0.0279f, 0.8185f, 0.0231f, 0.8255f, 0.0190f, 0.8341f, 0.0155f, 0.8423f, 0.0124f, 0.8490f, 0.0097f, 0.8558f, 0.0076f, 0.8617f, 0.0058f, 0.8682f, 0.0044f, 0.8734f, 0.0032f, 0.8772f, 0.0023f, 0.8812f, 0.0016f, 0.8858f, 0.0011f, 0.8900f, 0.0007f, 0.8934f, 0.0004f, 0.8955f, 0.0002f, 0.9001f, 0.0001f, 0.9042f, 0.0001f,
		0.7559f, 0.1214f, 0.7489f, 0.1145f, 0.7443f, 0.1065f, 0.7405f, 0.0985f, 0.7390f, 0.0904f, 0.7394f, 0.0819f, 0.7416f, 0.0742f, 0.7437f, 0.0661f, 0.7490f, 0.0589f, 0.7541f, 0.0518f, 0.7592f, 0.0453f, 0.7661f, 0.0394f, 0.7729f, 0.0340f, 0.7817f, 0.0291f, 0.7882f, 0.0245f, 0.7942f, 0.0206f, 0.8018f, 0.0170f, 0.8094f, 0.0140f, 0.8160f, 0.0113f, 0.8232f, 0.0090f, 0.8288f, 0.0071f, 0.8343f, 0.0055f, 0.8385f, 0.0041f, 0.8444f, 0.0031f, 0.8488f, 0.0022f, 0.8536f, 0.0016f, 0.8575f, 0.0011f, 0.8609f, 0.0007f, 0.8644f, 0.0004f, 0.8677f, 0.0003f, 0.8720f, 0.0001f, 0.8754f, 0.0001f,
		0.7602f, 0.1049f, 0.7541f, 0.0989f, 0.7481f, 0.0919f, 0.7443f, 0.0846f, 0.7412f, 0.0771f, 0.7383f, 0.0705f, 0.7392f, 0.0634f, 0.7405f, 0.0570f, 0.7419f, 0.0506f, 0.7458f, 0.0446f, 0.7486f, 0.0391f, 0.7535f, 0.0342f, 0.7572f, 0.0296f, 0.7635f, 0.0254f, 0.7674f, 0.0216f, 0.7715f, 0.0182f, 0.7788f, 0.0151f, 0.7833f, 0.0124f, 0.7888f, 0.0102f, 0.7951f, 0.0081f, 0.7982f, 0.0065f, 0.8033f, 0.0051f, 0.8102f, 0.0039f, 0.8124f, 0.0029f, 0.8177f, 0.0022f, 0.8211f, 0.0016f, 0.8268f, 0.0011f, 0.8294f, 0.0007f, 0.8333f, 0.0005f, 0.8367f, 0.0003f, 0.8398f, 0.0001f, 0.8438f, 0.0001f,
		0.7622f, 0.0913f, 0.7552f, 0.0853f, 0.7479f, 0.0794f, 0.7436f, 0.0729f, 0.7384f, 0.0667f, 0.7376f, 0.0603f, 0.7345f, 0.0544f, 0.7336f, 0.0486f, 0.7339f, 0.0433f, 0.7342f, 0.0384f, 0.7352f, 0.0338f, 0.7373f, 0.0295f, 0.7395f, 0.0256f, 0.7435f, 0.0220f, 0.7455f, 0.0187f, 0.7502f, 0.0159f, 0.7525f, 0.0133f, 0.7576f, 0.0111f, 0.7610f, 0.0091f, 0.7652f, 0.0074f, 0.7694f, 0.0059f, 0.7733f, 0.0047f, 0.7750f, 0.0036f, 0.7804f, 0.0027f, 0.7842f, 0.0020f, 0.7879f, 0.0015f, 0.7919f, 0.0011f, 0.7952f, 0.0007f, 0.7995f, 0.0005f, 0.8030f, 0.0003f, 0.8043f, 0.0002f, 0.8075f, 0.0001f,
		0.7599f, 0.0790f, 0.7508f, 0.0737f, 0.7442f, 0.0683f, 0.7386f, 0.0626f, 0.7337f, 0.0571f, 0.7294f, 0.0518f, 0.7277f, 0.0465f, 0.7238f, 0.0419f, 0.7225f, 0.0372f, 0.7215f, 0.0329f, 0.7199f, 0.0290f, 0.7208f, 0.0254f, 0.7212f, 0.0221f, 0.7220f, 0.0190f, 0.7229f, 0.0162f, 0.7253f, 0.0138f, 0.7272f, 0.0116f, 0.7314f, 0.0097f, 0.7319f, 0.0080f, 0.7337f, 0.0066f, 0.7365f, 0.0053f, 0.7392f, 0.0042f, 0.7428f, 0.0033f, 0.7461f, 0.0025f, 0.7488f, 0.0019f, 0.7509f, 0.0014f, 0.7544f, 0.0010f, 0.7563f, 0.0007f, 0.7582f, 0.0005f, 0.7619f, 0.0003f, 0.7671f, 0.0002f, 0.7712f, 0.0001f,
		0.7538f, 0.0687f, 0.7471f, 0.0635f, 0.7382f, 0.0589f, 0.7319f, 0.0541f, 0.7253f, 0.0493f, 0.7213f, 0.0441f, 0.7161f, 0.0399f, 0.7112f, 0.0359f, 0.7106f, 0.0319f, 0.7062f, 0.0282f, 0.7040f, 0.0250f, 0.7030f, 0.0217f, 0.7029f, 0.0190f, 0.6985f, 0.0164f, 0.7005f, 0.0141f, 0.7023f, 0.0120f, 0.7018f, 0.0102f, 0.7018f, 0.0085f, 0.7026f, 0.0070f, 0.7037f, 0.0058f, 0.7044f, 0.0047f, 0.7058f, 0.0038f, 0.7088f, 0.0030f, 0.7097f, 0.0023f, 0.7122f, 0.0018f, 0.7137f, 0.0013f, 0.7161f, 0.0009f, 0.7175f, 0.0007f, 0.7201f, 0.0004f, 0.7209f, 0.0003f, 0.7245f, 0.0002f, 0.7272f, 0.0001f,
		0.7447f, 0.0601f, 0.7366f, 0.0553f, 0.7295f, 0.0510f, 0.7200f, 0.0467f, 0.7144f, 0.0420f, 0.7074f, 0.0381f, 0.7025f, 0.0343f, 0.6969f, 0.0308f, 0.6929f, 0.0273f, 0.6876f, 0.0242f, 0.6853f, 0.0213f, 0.6835f, 0.0188f, 0.6800f, 0.0163f, 0.6777f, 0.0141f, 0.6756f, 0.0121f, 0.6752f, 0.0104f, 0.6726f, 0.0088f, 0.6731f, 0.0075f, 0.6716f, 0.0062f, 0.6721f, 0.0051f, 0.6722f, 0.0042f, 0.6730f, 0.0034f, 0.6729f, 0.0027f, 0.6729f, 0.0021f, 0.6737f, 0.0016f, 0.6749f, 0.0012f, 0.6766f, 0.0009f, 0.6769f, 0.0006f, 0.6794f, 0.0004f, 0.6812f, 0.0003f, 0.6812f, 0.0002f, 0.6828f, 0.0001f,
		0.7356f, 0.0519f, 0.7246f, 0.0480f, 0.7157f, 0.0439f, 0.7085f, 0.0401f, 0.6986f, 0.0364f, 0.6929f, 0.0327f, 0.6862f, 0.0295f, 0.6805f, 0.0264f, 0.6742f, 0.0235f, 0.6692f, 0.0207f, 0.6647f, 0.0183f, 0.6608f, 0.0160f, 0.6567f, 0.0141f, 0.6529f, 0.0122f, 0.6520f, 0.0105f, 0.6491f, 0.0090f, 0.6449f, 0.0076f, 0.6445f, 0.0064f, 0.6427f, 0.0054f, 0.6390f, 0.0045f, 0.6399f, 0.0036f, 0.6376f, 0.0030f, 0.6362f, 0.0024f, 0.6377f, 0.0019f, 0.6340f, 0.0015f, 0.6355f, 0.0011f, 0.6370f, 0.0008f, 0.6367f, 0.0006f, 0.6374f, 0.0004f, 0.6370f, 0.0003f, 0.6377f, 0.0002f, 0.6372f, 0.0001f,
		0.7218f, 0.0455f, 0.7105f, 0.0420f, 0.7016f, 0.0381f, 0.6901f, 0.0348f, 0.6821f, 0.0314f, 0.6749f, 0.0281f, 0.6669f, 0.0253f, 0.6609f, 0.0225f, 0.6535f, 0.0200f, 0.6482f, 0.0178f, 0.6436f, 0.0157f, 0.6367f, 0.0137f, 0.6322f, 0.0120f, 0.6284f, 0.0104f, 0.6249f, 0.0090f, 0.6190f, 0.0077f, 0.6158f, 0.0066f, 0.6116f, 0.0055f, 0.6096f, 0.0047f, 0.6068f, 0.0039f, 0.6049f, 0.0032f, 0.6022f, 0.0026f, 0.6025f, 0.0021f, 0.5994f, 0.0017f, 0.5982f, 0.0013f, 0.5954f, 0.0010f, 0.5945f, 0.0007f, 0.5951f, 0.0005f, 0.5927f, 0.0004f, 0.5918f, 0.0002f, 0.5921f, 0.0001f, 0.5911f, 0.0001f,
		0.7072f, 0.0400f, 0.6944f, 0.0365f, 0.6843f, 0.0332f, 0.6726f, 0.0302f, 0.6653f, 0.0272f, 0.6564f, 0.0245f, 0.6465f, 0.0218f, 0.6405f, 0.0196f, 0.6317f, 0.0173f, 0.6258f, 0.0153f, 0.6177f, 0.0135f, 0.6118f, 0.0119f, 0.6058f, 0.0103f, 0.6017f, 0.0090f, 0.5961f, 0.0078f, 0.5911f, 0.0067f, 0.5859f, 0.0056f, 0.5823f, 0.0048f, 0.5775f, 0.0041f, 0.5753f, 0.0034f, 0.5700f, 0.0028f, 0.5684f, 0.0023f, 0.5638f, 0.0018f, 0.5603f, 0.0015f, 0.5591f, 0.0012f, 0.5581f, 0.0009f, 0.5545f, 0.0007f, 0.5537f, 0.0005f, 0.5497f, 0.0003f, 0.5495f, 0.0002f, 0.5472f, 0.0001f, 0.5461f, 0.0001f,
		0.6889f, 0.0351f, 0.6791f, 0.0316f, 0.6664f, 0.0288f, 0.6542f, 0.0261f, 0.6452f, 0.0234f, 0.6349f, 0.0210f, 0.6260f, 0.0187f, 0.6172f, 0.0168f, 0.6086f, 0.0148f, 0.6006f, 0.0131f, 0.5933f, 0.0115f, 0.5852f, 0.0101f, 0.5796f, 0.0088f, 0.5734f, 0.0077f, 0.5688f, 0.0066f, 0.5604f, 0.0057f, 0.5553f, 0.0049f, 0.5491f, 0.0041f, 0.5454f, 0.0035f, 0.5409f, 0.0029f, 0.5362f, 0.0024f, 0.5323f, 0.0020f, 0.5285f, 0.0016f, 0.5239f, 0.0013f, 0.5210f, 0.0010f, 0.5179f, 0.0008f, 0.5147f, 0.0006f, 0.5117f, 0.0004f, 0.5081f, 0.0003f, 0.5061f, 0.0002f, 0.5036f, 0.0001f, 0.5009f, 0.0001f,
		0.6713f, 0.0307f, 0.6579f, 0.0279f, 0.6455f, 0.0251f, 0.6336f, 0.0226f, 0.6222f, 0.0201f, 0.6118f, 0.0182f, 0.6022f, 0.0161f, 0.5922f, 0.0142f, 0.5829f, 0.0127f, 0.5726f, 0.0113f, 0.5671f, 0.0099f, 0.5589f, 0.0087f, 0.5509f, 0.0076f, 0.5443f, 0.0067f, 0.5376f, 0.0058f, 0.5312f, 0.0049f, 0.5254f, 0.0042f, 0.5194f, 0.0036f, 0.5131f, 0.0030f, 0.5086f, 0.0025f, 0.5041f, 0.0021f, 0.4976f, 0.0017f, 0.4921f, 0.0014f, 0.4879f, 0.0011f, 0.4846f, 0.0009f, 0.4788f, 0.0007f, 0.4752f, 0.0005f, 0.4713f, 0.0004f, 0.4681f, 0.0003f, 0.4651f, 0.0002f, 0.4615f, 0.0001f, 0.4591f, 0.0001f,
		0.6514f, 0.0270f, 0.6368f, 0.0243f, 0.6239f, 0.0218f, 0.6109f, 0.0195f, 0.5997f, 0.0176f, 0.5888f, 0.0157f, 0.5768f, 0.0139f, 0.5690f, 0.0124f, 0.5573f, 0.0110f, 0.5484f, 0.0097f, 0.5407f, 0.0085f, 0.5326f, 0.0074f, 0.5226f, 0.0065f, 0.5158f, 0.0056f, 0.5076f, 0.0049f, 0.5023f, 0.0042f, 0.4943f, 0.0036f, 0.4877f, 0.0030f, 0.4799f, 0.0026f, 0.4744f, 0.0022f, 0.4685f, 0.0018f, 0.4637f, 0.0015f, 0.4580f, 0.0012f, 0.4530f, 0.0010f, 0.4476f, 0.0008f, 0.4436f, 0.0006f, 0.4386f, 0.0005f, 0.4337f, 0.0003f, 0.4282f, 0.0003f, 0.4252f, 0.0002f, 0.4224f, 0.0001f, 0.4183f, 0.0001f,
		0.6314f, 0.0237f, 0.6161f, 0.0213f, 0.6017f, 0.0192f, 0.5872f, 0.0171f, 0.5768f, 0.0153f, 0.5630f, 0.0136f, 0.5529f, 0.0121f, 0.5420f, 0.0107f, 0.5328f, 0.0095f, 0.5227f, 0.0083f, 0.5123f, 0.0073f, 0.5045f, 0.0064f, 0.4946f, 0.0055f, 0.4852f, 0.0049f, 0.4784f, 0.0042f, 0.4695f, 0.0036f, 0.4623f, 0.0031f, 0.4554f, 0.0026f, 0.4483f, 0.0022f, 0.4418f, 0.0019f, 0.4365f, 0.0016f, 0.4305f, 0.0013f, 0.4236f, 0.0011f, 0.4192f, 0.0009f, 0.4123f, 0.0007f, 0.4059f, 0.0005f, 0.4011f, 0.0004f, 0.3989f, 0.0003f, 0.3928f, 0.0002f, 0.3878f, 0.0002f, 0.3835f, 0.0001f, 0.3795f, 0.0001f,
		0.6082f, 0.0209f, 0.5918f, 0.0188f, 0.5786f, 0.0169f, 0.5648f, 0.0150f, 0.5518f, 0.0133f, 0.5398f, 0.0117f, 0.5272f, 0.0104f, 0.5157f, 0.0092f, 0.5053f, 0.0081f, 0.4930f, 0.0072f, 0.4842f, 0.0063f, 0.4755f, 0.0054f, 0.4654f, 0.0048f, 0.4571f, 0.0042f, 0.4487f, 0.0036f, 0.4406f, 0.0031f, 0.4324f, 0.0026f, 0.4235f, 0.0023f, 0.4191f, 0.0019f, 0.4106f, 0.0016f, 0.4026f, 0.0013f, 0.3965f, 0.0011f, 0.3900f, 0.0009f, 0.3828f, 0.0007f, 0.3800f, 0.0006f, 0.3721f, 0.0005f, 0.3685f, 0.0004f, 0.3620f, 0.0003f, 0.3586f, 0.0002f, 0.3523f, 0.0001f, 0.3477f, 0.0001f, 0.3421f, 0.0001f,
		0.5855f, 0.0185f, 0.5703f, 0.0166f, 0.5541f, 0.0147f, 0.5401f, 0.0131f, 0.5251f, 0.0115f, 0.5136f, 0.0102f, 0.5020f, 0.0091f, 0.4890f, 0.0080f, 0.4790f, 0.0070f, 0.4668f, 0.0062f, 0.4556f, 0.0054f, 0.4464f, 0.0047f, 0.4385f, 0.0041f, 0.4270f, 0.0036f, 0.4184f, 0.0031f, 0.4108f, 0.0027f, 0.4023f, 0.0023f, 0.3946f, 0.0019f, 0.3868f, 0.0016f, 0.3794f, 0.0014f, 0.3723f, 0.0012f, 0.3670f, 0.0010f, 0.3612f, 0.0008f, 0.3536f, 0.0006f, 0.3484f, 0.0005f, 0.3408f, 0.0004f, 0.3369f, 0.0003f, 0.3288f, 0.0002f, 0.3243f, 0.0002f, 0.3184f, 0.0001f, 0.3134f, 0.0001f, 0.3085f, 0.0000f,
	};
	// --- end of the generated table ---

	const float* specular_albedo_table() { return kSpecularAlbedoLut; }

	// The table's terms at dot(n, v) and roughness, interpolated bilinearly:
	// the single-scattering albedo is F0 * A + B, and A + B that of a white lobe.
	static void specular_albedo_terms(float n_v, float roughness, float& A, float& B) {
		const int n = SPECULAR_LUT_SIZE;
		const float x = std::clamp(n_v * n - 0.5f, 0.0f, float(n - 1));
		const float y = std::clamp(roughness, 0.0f, 1.0f) * float(n - 1);
		const int x0 = std::min(int(x), n - 2), y0 = std::min(int(y), n - 2);
		const float fx = x - float(x0), fy = y - float(y0);
		float ab[2];
		for (int c = 0; c < 2; ++c) {
			const float* row0 = kSpecularAlbedoLut + (y0 * n + x0) * 2 + c;
			const float* row1 = row0 + n * 2;
			const float top = row0[0] + (row0[2] - row0[0]) * fx;
			const float bottom = row1[0] + (row1[2] - row1[0]) * fx;
			ab[c] = top + (bottom - top) * fy;
		}
		A = ab[0];
		B = ab[1];
	}

	// 1 + F0 (1 - E1) / E1 from the table's terms (E1 = A + B).
	static Vector3 multiple_scattering(const Vector3& f0, float A, float B) {
		const float white = std::max(A + B, 1e-4f);
		const float k = (1.0f - white) / white;
		return { 1.0f + f0.x * k, 1.0f + f0.y * k, 1.0f + f0.z * k };
	}

	// The compensated albedo: (F0 * A + B) times the compensation.
	static Vector3 compensated_albedo(const Vector3& f0, float A, float B, const Vector3& ms) {
		return { std::clamp((f0.x * A + B) * ms.x, 0.0f, 1.0f), std::clamp((f0.y * A + B) * ms.y, 0.0f, 1.0f),
			std::clamp((f0.z * A + B) * ms.z, 0.0f, 1.0f) };
	}

	Vector3 multiple_scattering_factor(const Vector3& f0, float n_v, float roughness) {
		float A, B;
		specular_albedo_terms(n_v, roughness, A, B);
		return multiple_scattering(f0, A, B);
	}

	Vector3 specular_albedo(const Vector3& f0, float n_v, float roughness) {
		float A, B;
		specular_albedo_terms(n_v, roughness, A, B);
		return compensated_albedo(f0, A, B, multiple_scattering(f0, A, B));
	}

	void orthonormal_basis(const Vector3& n, Vector3& t, Vector3& b) {
		const float sign = n.z >= 0.0f ? 1.0f : -1.0f;
		const float a = -1.0f / (sign + n.z);
		const float c = n.x * n.y * a;
		t = { 1.0f + sign * n.x * n.x * a, sign * c, -sign * n.x };
		b = { c, sign + n.y * n.y * a, -n.y };
	}

	Vector3 sample_ggx_vndf(const Vector3& v, float alpha, float u1, float u2) {
		// The view direction stretched to the hemisphere configuration.
		const Vector3 vh = Vector3Normalize({ alpha * v.x, alpha * v.y, v.z });
		// A basis around it (any one when it is the pole).
		const float lensq = vh.x * vh.x + vh.y * vh.y;
		const Vector3 t1 = lensq > 0.0f ? Vector3Scale({ -vh.y, vh.x, 0.0f }, 1.0f / std::sqrt(lensq)) : Vector3{ 1.0f, 0.0f, 0.0f };
		const Vector3 t2 = Vector3CrossProduct(vh, t1);
		// A point on the projected area of the visible hemisphere.
		const float r = std::sqrt(std::clamp(u1, 0.0f, 1.0f));
		const float phi = 2.0f * PI * u2;
		const float p1 = r * std::cos(phi);
		const float s = 0.5f * (1.0f + vh.z);
		const float p2 = (1.0f - s) * std::sqrt(std::max(0.0f, 1.0f - p1 * p1)) + s * r * std::sin(phi);
		// Back onto the hemisphere, then unstretched.
		const float p3 = std::sqrt(std::max(0.0f, 1.0f - p1 * p1 - p2 * p2));
		const Vector3 nh = { t1.x * p1 + t2.x * p2 + vh.x * p3, t1.y * p1 + t2.y * p2 + vh.y * p3, t1.z * p1 + t2.z * p2 + vh.z * p3 };
		return Vector3Normalize({ alpha * nh.x, alpha * nh.y, std::max(0.0f, nh.z) });
	}

	Shading make_shading(const Vector3& n, const Vector3& v, const Vector3& base_color, float roughness, float metallic) {
		const float m = std::clamp(metallic, 0.0f, 1.0f);
		Shading s;
		s.n = n;
		s.v = v;
		s.n_v = std::max(Vector3DotProduct(n, v), 1e-4f);
		s.f0 = { 0.04f + (base_color.x - 0.04f) * m, 0.04f + (base_color.y - 0.04f) * m, 0.04f + (base_color.z - 0.04f) * m };
		float A, B;
		specular_albedo_terms(s.n_v, roughness, A, B);
		s.ms = multiple_scattering(s.f0, A, B);
		const Vector3 E = compensated_albedo(s.f0, A, B, s.ms);
		s.spec_albedo = E;
		s.diffuse = { base_color.x * (1.0f - E.x) * (1.0f - m), base_color.y * (1.0f - E.y) * (1.0f - m), base_color.z * (1.0f - E.z) * (1.0f - m) };
		s.alpha = ggx_alpha(roughness);
		s.sharp = roughness < SHARP_ROUGHNESS;
		// Sample each lobe about as often as it reflects light.
		const float ws = luminance(E), wd = luminance(s.diffuse);
		s.p_spec = (ws + wd > 0.0f) ? ws / (ws + wd) : 1.0f;
		return s;
	}

	Vector3 brdf_eval(const Shading& s, const Vector3& l, float spec_alpha) {
		const float n_l = Vector3DotProduct(s.n, l);
		if (n_l <= 0.0f) return { 0.0f, 0.0f, 0.0f };
		Vector3 f = Vector3Scale(s.diffuse, 1.0f / PI);
		if (spec_alpha > 0.0f) {
			const Vector3 h = Vector3Normalize(Vector3Add(s.v, l));
			const float n_h = std::max(Vector3DotProduct(s.n, h), 0.0f);
			const float v_h = std::max(Vector3DotProduct(s.v, h), 0.0f);
			const float spec = ggx_D(n_h, spec_alpha) * smith_G1(s.n_v, spec_alpha) * smith_G1(n_l, spec_alpha) / (4.0f * s.n_v * n_l);
			const Vector3 F = fresnel_schlick(v_h, s.f0);
			f = { f.x + F.x * s.ms.x * spec, f.y + F.y * s.ms.y * spec, f.z + F.z * s.ms.z * spec };
		}
		return f;
	}

	float brdf_pdf(const Shading& s, const Vector3& l, float p_spec) {
		const float n_l = Vector3DotProduct(s.n, l);
		if (n_l <= 0.0f) return 0.0f;
		const Vector3 h = Vector3Normalize(Vector3Add(s.v, l));
		const float n_h = std::max(Vector3DotProduct(s.n, h), 0.0f);
		// Visible-normal sampling: D_v(h) / (4 v.h) = G1(v) D(h) / (4 n.v).
		const float pdf_spec = smith_G1(s.n_v, s.alpha) * ggx_D(n_h, s.alpha) / (4.0f * s.n_v);
		return p_spec * pdf_spec + (1.0f - p_spec) * n_l / PI;
	}

	bool brdf_sample(const Shading& s, float p_spec, uint32_t& seed, Vector3& l, Vector3& weight, bool& specular) {
		if (random_float(seed) < p_spec) {
			specular = true;
			Vector3 t, b;
			orthonormal_basis(s.n, t, b);
			const Vector3 v_local = { Vector3DotProduct(s.v, t), Vector3DotProduct(s.v, b), s.n_v };
			const float u1 = random_float(seed);
			const float u2 = random_float(seed);
			const Vector3 hl = sample_ggx_vndf(v_local, s.alpha, u1, u2);
			const Vector3 h = { t.x * hl.x + b.x * hl.y + s.n.x * hl.z, t.y * hl.x + b.y * hl.y + s.n.y * hl.z,
				t.z * hl.x + b.z * hl.y + s.n.z * hl.z };
			const float v_h = Vector3DotProduct(s.v, h);
			l = Vector3Normalize(Vector3Subtract(Vector3Scale(h, 2.0f * v_h), s.v)); // v mirrored about h
			const float n_l = Vector3DotProduct(s.n, l);
			if (n_l <= 0.0f) return false;
			// With visible-normal sampling, f * cos / pdf reduces to F * G1(l)
			// (times the multiple-scattering compensation).
			const Vector3 F = fresnel_schlick(v_h, s.f0);
			const float g = smith_G1(n_l, s.alpha) / p_spec;
			weight = { F.x * s.ms.x * g, F.y * s.ms.y * g, F.z * s.ms.z * g };
		} else {
			specular = false;
			const float p_diffuse = 1.0f - p_spec;
			if (p_diffuse <= 0.0f) return false;
			// Cosine-weighted: f * cos / pdf is the albedo itself.
			l = Vector3Normalize(Vector3Add(s.n, random_unit_vector(seed)));
			weight = Vector3Scale(s.diffuse, 1.0f / p_diffuse);
		}
		return true;
	}

	// dir is assumed to be a unit vector.
	// sample_sky(p.normal) is also valid because surface normals are unit-length.
	Vector3 sample_sky(const Vector3& dir) {
		// Remap y from [-1, 1] to [0, 1] for a horizon-to-zenith gradient.
		float t = 0.5f * (dir.y + 1.0f);
		return Vector3{
			(1.0f - t) * 1.0f + t * 0.5f, // white → light blue (R)
			(1.0f - t) * 1.0f + t * 0.7f, // white → light blue (G)
			(1.0f - t) * 1.0f + t * 1.0f  // white → light blue (B)
		};
	}

	Vector3 heat_color(float t) {
		// inferno at 0, 1/8, ..., 1 (entries 0, 32, ..., 224 and 255 of its table).
		static constexpr Vector3 stops[9] = {
			{ 0.001462f, 0.000466f, 0.013866f },
			{ 0.129285f, 0.047293f, 0.290788f },
			{ 0.341500f, 0.062325f, 0.429425f },
			{ 0.540920f, 0.134729f, 0.415123f },
			{ 0.735683f, 0.215906f, 0.330245f },
			{ 0.894305f, 0.353399f, 0.193584f },
			{ 0.978422f, 0.557937f, 0.034931f },
			{ 0.974638f, 0.797692f, 0.206332f },
			{ 0.988362f, 0.998364f, 0.644924f },
		};
		const float x = (t > 0.0f ? std::min(t, 1.0f) : 0.0f) * 8.0f; // NaN counts as 0
		const int i = std::min(static_cast<int>(x), 7);
		return Vector3Lerp(stops[i], stops[i + 1], x - static_cast<float>(i));
	}

} // namespace me::raytracing