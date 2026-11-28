// Headless tests for the path inspector (RaytracerSystem::inspect_pixel): on a
// small scene traced by the CPU backend, checks that a recorded path adds up
// to its sample (the sum over its vertices of throughput x emitted light),
// that the sky, surfaces, light samples and shadow rays are where they should
// be, and that inspecting is deterministic. No window, no GPU.

#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/systems/raytracer_system.hpp>
#include <mini-engine-raylib/systems/transform_system.hpp>
#include <mini-ecs/registry.hpp>

#include <cmath>
#include <cstdio>

using namespace me::components;
using me::raytracing::PathRecord;
using me::raytracing::PathVertex;
using me::raytracing::ShadowSample;

namespace {

	int s_failures = 0;

	void check(bool ok, const char* what) {
		if (!ok) {
			std::printf("[path_record] FAILED: %s\n", what);
			s_failures++;
		}
	}

	bool near(const Vector3& a, const Vector3& b) {
		const auto close = [](float x, float y) { return std::abs(x - y) <= 1e-4f * std::max(1.0f, std::abs(y)) + 1e-6f; };
		return close(a.x, b.x) && close(a.y, b.y) && close(a.z, b.z);
	}

	me::entity::entity_id add_shape(me::Registry& reg, Shape3DComponent::Type type, Vector3 position, Vector3 scale,
		me::Color color, float roughness, float metallic, float emission = 0.0f) {
		auto e = reg.create_entity();
		TransformComponent t;
		t.position = position;
		t.scale = scale;
		e.add_component(t);
		Shape3DComponent shape;
		shape.type = type;
		shape.color = color;
		e.add_component(shape);
		MaterialComponent m;
		m.albedo = color;
		m.roughness = roughness;
		m.metallic = metallic;
		m.emission_power = emission;
		e.add_component(m);
		return e.get_id();
	}

	// The sum over the vertices of throughput x emitted.
	Vector3 recombined(const PathRecord& r) {
		Vector3 sum{};
		for (const PathVertex& v : r.vertices) {
			sum.x += v.throughput.x * v.emitted.x;
			sum.y += v.throughput.y * v.emitted.y;
			sum.z += v.throughput.z * v.emitted.z;
		}
		return sum;
	}

}

int main() {
	std::printf("[path_record] running...\n");

	// A local registry: the engine's own exists only after me::init (a window).
	me::Registry reg;

	const auto ground = add_shape(reg, Shape3DComponent::Plane, { 0.0f, 0.0f, 0.0f }, { 20.0f, 1.0f, 20.0f },
		me::Color{ 200, 200, 200 }, 1.0f, 0.0f);
	const auto ball = add_shape(reg, Shape3DComponent::Sphere, { 0.0f, 1.0f, 0.0f }, { 1.0f, 1.0f, 1.0f },
		me::Color{ 230, 180, 90 }, 0.3f, 1.0f);
	add_shape(reg, Shape3DComponent::Cube, { -2.5f, 0.5f, -1.0f }, { 0.5f, 0.5f, 0.5f }, me::Color{ 255, 200, 120 }, 1.0f, 0.0f, 5.0f);
	{
		auto lamp = reg.create_entity();
		TransformComponent t;
		t.position = { 2.0f, 4.0f, 2.0f };
		lamp.add_component(t);
		LightComponent l;
		l.intensity = 10.0f;
		l.radius = 0.2f;
		lamp.add_component(l);

		auto sun = reg.create_entity();
		TransformComponent st;
		st.rotation = { 50.0f, 30.0f, 0.0f };
		sun.add_component(st);
		sun.add_component(DirectionalLightComponent{});
	}
	me::systems::transform_update(reg);

	me::systems::RaytracerSystem rt;
	rt.max_bounces = 5;
	rt.prepare_cpu_scene(reg);

	CameraComponent camera;
	camera.target = { 0.0f, 0.6f, 0.0f };
	camera.fov = 50.0f;
	TransformComponent eye;
	eye.position = { 0.0f, 2.0f, 6.0f };
	me::systems::transform_update(reg);

	const int w = 64, h = 36;

	// Every recorded path adds up to its sample, and starts at the eye.
	int paths = 0, bounced = 0;
	for (int y = 0; y < h; y += 5) {
		for (int x = 0; x < w; x += 7) {
			for (int k = 0; k < 4; ++k) {
				const PathRecord r = rt.inspect_pixel(camera, eye, x, y, w, h, k);
				++paths;
				check(!r.empty(), "a path has at least one vertex");
				if (r.empty()) continue;
				check(near(recombined(r), r.radiance), "throughput x emitted over the vertices adds up to the sample");
				check(near(r.vertices[0].ray_origin, eye.position), "the path starts at the eye");
				check(near(r.vertices[0].throughput, { 1.0f, 1.0f, 1.0f }), "the camera ray carries a weight of 1");
				if (r.vertices.size() > 1) ++bounced;
			}
		}
	}
	check(bounced > paths / 4, "many paths bounce at least once");

	// The top row looks at the sky: one vertex, the sky's colour.
	{
		const PathRecord r = rt.inspect_pixel(camera, eye, w / 2, 0, w, h, 0);
		check(r.vertices.size() == 1 && r.vertices[0].hit == PathVertex::Hit::Sky, "the top row sees the sky");
		if (!r.empty()) check(near(r.vertices[0].emitted, r.radiance), "the sky's radiance is the sample");
	}

	// The bottom row lands on the ground, which samples the lamp (shadow ray toward it).
	{
		const PathRecord r = rt.inspect_pixel(camera, eye, w / 2, h - 1, w, h, 0);
		check(!r.empty() && r.vertices[0].hit == PathVertex::Hit::Surface && r.vertices[0].entity == ground,
			"the bottom row lands on the ground");
		bool lamp = false;
		if (!r.empty()) {
			for (const ShadowSample& sh : r.vertices[0].shadows) {
				if (sh.light != ShadowSample::Light::Point) continue;
				lamp = true;
				const Vector3 to_lamp = Vector3Normalize(Vector3Subtract({ 2.0f, 4.0f, 2.0f }, sh.origin));
				check(Vector3DotProduct(to_lamp, sh.direction) > 0.99f, "the lamp's shadow ray points at the lamp");
			}
		}
		check(lamp, "the ground samples the lamp");
	}

	// The middle of the image lands on the metal ball, which leaves specularly.
	{
		const PathRecord r = rt.inspect_pixel(camera, eye, w / 2, h / 2, w, h, 0);
		check(!r.empty() && r.vertices[0].entity == ball, "the centre lands on the ball");
		if (!r.empty() && r.vertices[0].next != PathVertex::Next::None)
			check(r.vertices[0].next == PathVertex::Next::Specular, "a metal leaves through its specular lobe");
	}

	// Inspecting is deterministic and changes nothing.
	{
		const PathRecord a = rt.inspect_pixel(camera, eye, 20, 25, w, h, 3);
		const PathRecord b = rt.inspect_pixel(camera, eye, 20, 25, w, h, 3);
		check(a.vertices.size() == b.vertices.size() && near(a.radiance, b.radiance), "the same sample traces the same path");
		const PathRecord c = rt.inspect_pixel(camera, eye, 20, 25, w, h, 4);
		check(!near(c.radiance, a.radiance) || c.vertices.size() != a.vertices.size() ||
			!near(c.vertices[0].ray_direction, a.vertices[0].ray_direction), "another sample takes another path");
	}

	std::printf("[path_record] %d paths checked\n", paths);
	if (s_failures == 0) {
		std::printf("[path_record] PASSED\n");
		return 0;
	}
	std::printf("[path_record] %d check(s) FAILED\n", s_failures);
	return 1;
}
