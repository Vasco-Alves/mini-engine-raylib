// Headless tests for the path tracer's GGX BRDF (raytracing_math): that the
// bounce sampler's weights are f * cos / pdf, that it and plain uniform
// sampling estimate the same reflected energy, that brdf_pdf is the density
// the sampler draws from, that no surface reflects more light than it
// receives, and that grazing and extreme inputs stay finite. Pure math — no
// window, no GPU.

#include "mini-engine-raylib/render/raytracing_math.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>

using namespace me::raytracing;

namespace {

	int s_failures = 0;

	void check(bool ok, const char* what, double a = 0.0, double b = 0.0) {
		if (!ok) {
			std::printf("[brdf] FAILED: %s (%.5f vs %.5f)\n", what, a, b);
			s_failures++;
		}
	}

	bool finite(const Vector3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

	// A view direction at angle theta from n.
	Vector3 tilt(const Vector3& n, float theta) {
		Vector3 t, b;
		orthonormal_basis(n, t, b);
		return Vector3Normalize(Vector3Add(Vector3Scale(n, std::cos(theta)), Vector3Scale(t, std::sin(theta))));
	}

	struct Case { float roughness, metallic; Vector3 color; float theta; };

	const Case kCases[] = {
		{ 1.0f, 0.0f, { 0.8f, 0.8f, 0.8f }, 0.3f },
		{ 0.6f, 0.0f, { 0.9f, 0.2f, 0.1f }, 1.0f },
		{ 0.4f, 1.0f, { 1.0f, 0.8f, 0.4f }, 0.5f },
		{ 0.3f, 0.5f, { 0.5f, 0.5f, 0.9f }, 1.3f },
		{ 0.15f, 1.0f, { 0.95f, 0.95f, 0.95f }, 0.2f },
		{ 0.05f, 0.0f, { 1.0f, 1.0f, 1.0f }, 0.8f },
		{ 0.0f, 1.0f, { 1.0f, 1.0f, 1.0f }, 0.0f },
	};

	const Vector3 kNormal = Vector3Normalize({ 0.3f, 0.8f, -0.5f });

	// Each specular sample's weight against f * cos / pdf evaluated at the
	// direction it drew.
	void test_weights_match_eval() {
		for (const Case& c : kCases) {
			if (c.roughness < 0.05f) continue; // the lobe is nearly a delta: f and pdf are huge
			const Shading s = make_shading(kNormal, tilt(kNormal, c.theta), c.color, c.roughness, c.metallic);
			uint32_t seed = 12345u;
			int checked = 0;
			for (int i = 0; i < 2000; ++i) {
				Vector3 l, w;
				bool specular;
				if (!brdf_sample(s, 1.0f, seed, l, w, specular)) continue;
				const Vector3 f_all = brdf_eval(s, l, s.alpha);
				const Vector3 f_diffuse = brdf_eval(s, l, 0.0f);
				const float n_l = Vector3DotProduct(s.n, l);
				const float pdf = brdf_pdf(s, l, 1.0f);
				if (pdf <= 0.0f) continue;
				const float expect = (f_all.y - f_diffuse.y) * n_l / pdf;
				check(std::abs(w.y - expect) <= 1e-3f * std::max(1.0f, expect), "specular weight is f * cos / pdf", w.y, expect);
				++checked;
			}
			check(checked > 1000, "most specular samples land above the surface", checked, 1000);
		}
	}

	// Reflected energy (directional albedo) two ways: the sampler's mean weight,
	// and f * cos over uniformly sampled directions. Also checks that brdf_pdf
	// integrates to the share of samples the sampler keeps.
	void test_albedo_and_pdf() {
		for (const Case& c : kCases) {
			if (c.roughness < 0.3f) continue; // uniform sampling can't resolve a narrow lobe
			const Shading s = make_shading(kNormal, tilt(kNormal, c.theta), c.color, c.roughness, c.metallic);
			const int n = 400000;

			uint32_t seed = 777u;
			double sampled = 0.0;
			int kept = 0;
			for (int i = 0; i < n; ++i) {
				Vector3 l, w;
				bool specular;
				if (brdf_sample(s, s.p_spec, seed, l, w, specular)) {
					sampled += w.y;
					++kept;
				}
			}
			sampled /= n;

			Vector3 t, b;
			orthonormal_basis(s.n, t, b);
			seed = 4242u;
			double uniform = 0.0, pdf_integral = 0.0;
			for (int i = 0; i < n; ++i) {
				const float z = random_float(seed);
				const float phi = 2.0f * PI * random_float(seed);
				const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
				const Vector3 l = Vector3Normalize(Vector3Add(Vector3Add(Vector3Scale(t, r * std::cos(phi)),
					Vector3Scale(b, r * std::sin(phi))), Vector3Scale(s.n, z)));
				uniform += brdf_eval(s, l, s.alpha).y * z * (2.0 * PI);
				pdf_integral += brdf_pdf(s, l, s.p_spec) * (2.0 * PI);
			}
			uniform /= n;
			pdf_integral /= n;

			check(std::abs(sampled - uniform) <= 0.02, "sampled and uniform albedo agree", sampled, uniform);
			check(std::abs(pdf_integral - double(kept) / n) <= 0.02, "brdf_pdf integrates to the share of kept samples",
				pdf_integral, double(kept) / n);
		}
	}

	// specular_albedo interpolates a table; the split between the lobes relies
	// on it matching what the specular lobe really reflects (the mean weight of
	// its own samples), also between the table's cells.
	// (n.v of 0.05 and roughness of 0.3 or 0.7 fall between cells.)
	void test_specular_albedo_fit() {
		const Vector3 n = { 0.0f, 0.0f, 1.0f };
		double worst = 0.0;
		for (float roughness : { 0.1f, 0.3f, 0.5f, 0.7f, 0.9f, 1.0f }) {
			for (float n_v : { 0.05f, 0.2f, 0.5f, 0.8f, 1.0f }) {
				for (float f0 : { 0.04f, 1.0f }) {
					// Metallic, so F0 is the base colour.
					const Shading s = make_shading(n, tilt(n, std::acos(n_v)), { f0, f0, f0 }, roughness, 1.0f);
					uint32_t seed = 31u;
					double sum = 0.0;
					const int count = 50000;
					for (int i = 0; i < count; ++i) {
						Vector3 l, w;
						bool specular;
						if (brdf_sample(s, 1.0f, seed, l, w, specular)) sum += w.y;
					}
					const double actual = sum / count;
					const double fit = specular_albedo(s.f0, s.n_v, roughness).y;
					worst = std::max(worst, std::abs(fit - actual));
					check(std::abs(fit - actual) <= 0.02, "the specular albedo table matches the lobe", fit, actual);
				}
			}
		}
		std::printf("[brdf] specular albedo table: worst error %.3f\n", worst);
	}

	// White furnace: a white surface never reflects more than it receives, at
	// any roughness, metalness or angle, and a white metal or non-metal
	// reflects all of it (the multiple-scattering compensation gives back what
	// single-scattering GGX loses; a half-metal loses half its diffuse part by
	// design).
	void test_energy() {
		for (float roughness : { 0.0f, 0.1f, 0.25f, 0.5f, 0.75f, 1.0f }) {
			for (float metallic : { 0.0f, 0.5f, 1.0f }) {
				for (float theta : { 0.0f, 0.6f, 1.2f, 1.5f }) {
					const Shading s = make_shading(kNormal, tilt(kNormal, theta), { 1.0f, 1.0f, 1.0f }, roughness, metallic);
					uint32_t seed = 99u;
					double albedo = 0.0;
					const int n = 100000;
					for (int i = 0; i < n; ++i) {
						Vector3 l, w;
						bool specular;
						if (brdf_sample(s, s.p_spec, seed, l, w, specular)) albedo += w.y;
					}
					albedo /= n;
					check(albedo <= 1.02, "a white surface reflects at most what it receives", albedo, 1.0);
					if (metallic != 0.5f)
						check(albedo >= 0.98, "a white metal or non-metal reflects all the light", albedo, 1.0);
					else
						check(albedo >= 0.5, "a white half-metal reflects at least half the light", albedo, 0.5);
				}
			}
		}
	}

	// Grazing views, a normal along -z (the basis' special case) and the
	// roughness extremes give finite directions and weights.
	void test_finite() {
		const Vector3 normals[] = { { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f }, kNormal };
		for (const Vector3& n : normals) {
			for (float theta : { 0.0f, 1.55f, 1.5707f }) {
				for (float roughness : { 0.0f, 0.2f, 1.0f }) {
					const Shading s = make_shading(n, tilt(n, theta), { 1.0f, 0.5f, 0.2f }, roughness, 0.5f);
					uint32_t seed = 5u;
					for (int i = 0; i < 2000; ++i) {
						Vector3 l, w;
						bool specular;
						if (!brdf_sample(s, s.p_spec, seed, l, w, specular)) continue;
						check(finite(l) && finite(w), "sampled direction and weight are finite");
						check(std::abs(Vector3Length(l) - 1.0f) < 1e-3f, "sampled direction is unit length", Vector3Length(l), 1.0);
						check(finite(brdf_eval(s, l, std::max(s.alpha, SHARP_ALPHA))), "eval is finite");
					}
				}
			}
		}
	}

}

int main() {
	std::printf("[brdf] running...\n");

	test_weights_match_eval();
	test_albedo_and_pdf();
	test_specular_albedo_fit();
	test_energy();
	test_finite();

	if (s_failures == 0) {
		std::printf("[brdf] PASSED\n");
		return 0;
	}
	std::printf("[brdf] %d check(s) FAILED\n", s_failures);
	return 1;
}
