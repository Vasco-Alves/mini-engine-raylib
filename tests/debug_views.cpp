// Headless tests for the debug views (Render mode's View): the heat scale, the
// BVH's counted query and RaytracerSystem::probe_pixel, on a small scene traced
// by the CPU backend. Checks that counting changes nothing a query finds, that
// the BVH spares most rays most of the scene, that the views see the normals,
// colours and costs they should, and that the Bounces view counts what the
// feature toggles and Max Bounces allow, as the path inspector does. No window,
// no GPU (render_bench --view compares the GPU's views with these).

#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/render/bvh.hpp>
#include <mini-engine-raylib/render/raytracing_math.hpp>
#include <mini-engine-raylib/systems/raytracer_system.hpp>
#include <mini-engine-raylib/systems/transform_system.hpp>
#include <mini-ecs/registry.hpp>

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace me::components;
using me::raytracing::BvhCost;
using me::raytracing::heat_color;
using me::systems::RaytracerSystem;
using me::systems::RenderQualityPreset;

namespace {

	int s_failures = 0;

	void check(bool ok, const char* what) {
		if (!ok) {
			std::printf("[debug_views] FAILED: %s\n", what);
			s_failures++;
		}
	}

	bool near(const Vector3& a, const Vector3& b, float tol) {
		return std::abs(a.x - b.x) <= tol && std::abs(a.y - b.y) <= tol && std::abs(a.z - b.z) <= tol;
	}

	me::entity::entity_id add_shape(me::Registry& reg, Shape3DComponent::Type type, Vector3 position, Vector3 scale,
		me::Color color, float roughness, float metallic) {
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
		e.add_component(m);
		return e.get_id();
	}

	Vector3 inverse(const Vector3& d) {
		return { 1.0f / (std::abs(d.x) > 1e-8f ? d.x : 1e-8f), 1.0f / (std::abs(d.y) > 1e-8f ? d.y : 1e-8f),
			1.0f / (std::abs(d.z) > 1e-8f ? d.z : 1e-8f) };
	}

}

int main() {
	std::printf("[debug_views] running...\n");

	// --- The heat scale: inferno's ends, clamped, brighter all the way up ---
	{
		const Vector3 lo = heat_color(0.0f), hi = heat_color(1.0f);
		check(near(lo, { 0.001462f, 0.000466f, 0.013866f }, 1e-6f), "the heat scale starts at inferno's darkest colour");
		check(near(hi, { 0.988362f, 0.998364f, 0.644924f }, 1e-6f), "the heat scale ends at inferno's brightest colour");
		check(near(heat_color(-3.0f), lo, 0.0f) && near(heat_color(7.0f), hi, 0.0f), "the heat scale clamps values outside 0..1");
		check(near(heat_color(std::numeric_limits<float>::quiet_NaN()), lo, 0.0f), "the heat scale shows NaN as 0");
		float previous = -1.0f;
		bool rising = true;
		for (int i = 0; i <= 256; ++i) {
			const float l = me::raytracing::luminance(heat_color(i / 256.0f));
			if (l <= previous) rising = false;
			previous = l;
		}
		check(rising, "every step up the heat scale is brighter");
	}

	// --- The scene: a floor, a mirror ball and a grid of 49 small balls behind it ---
	me::Registry reg;
	const auto floor = add_shape(reg, Shape3DComponent::Plane, { 0.0f, 0.0f, 0.0f }, { 20.0f, 1.0f, 20.0f },
		me::Color{ 200, 60, 40 }, 1.0f, 0.0f);
	const auto mirror = add_shape(reg, Shape3DComponent::Sphere, { 0.0f, 1.0f, 3.0f }, { 1.0f, 1.0f, 1.0f },
		me::Color{ 230, 230, 230 }, 0.0f, 1.0f);
	for (int i = 0; i < 7; ++i)
		for (int j = 0; j < 7; ++j)
			add_shape(reg, Shape3DComponent::Sphere, { i - 3.0f, 0.3f, -j * 1.0f }, { 0.3f, 0.3f, 0.3f },
				me::Color{ 40, 120, 220 }, 0.5f, 0.0f);
	const int shapes = 2 + 49;
	{
		auto lamp = reg.create_entity();
		TransformComponent t;
		t.position = { 2.0f, 5.0f, 2.0f };
		lamp.add_component(t);
		LightComponent l;
		l.intensity = 10.0f;
		lamp.add_component(l);
	}
	me::systems::transform_update(reg);

	// --- Counting changes nothing the query finds; the BVH spares most rays most shapes ---
	{
		me::raytracing::BVH bvh;
		bvh.build(reg);
		const Vector3 eye = { 0.0f, 2.0f, 8.0f };
		bool same = true, counted_hits = true;
		long long primitives = 0;
		int rays = 0;
		for (int y = 0; y < 36; ++y) {
			for (int x = 0; x < 64; ++x) {
				const Vector3 dir = Vector3Normalize({ (x - 31.5f) / 40.0f, -0.2f - (y - 17.5f) / 40.0f, -1.0f });
				const Vector3 inv = inverse(dir);
				BvhCost cost;
				const auto plain = bvh.traverse(eye, dir, inv, FLT_MAX);
				const auto counted = bvh.traverse(eye, dir, inv, FLT_MAX, cost);
				if (plain.has_value() != counted.has_value() ||
					(plain && (plain->entity != counted->entity || plain->hit_distance != counted->hit_distance)))
					same = false;
				if (counted && (cost.nodes < 1 || cost.primitives < 1)) counted_hits = false;
				primitives += cost.primitives;
				++rays;
			}
		}
		check(same, "a counted BVH query finds what the uncounted one does");
		check(counted_hits, "a ray that hits something has entered a node and tested a shape");
		const double mean = (double)primitives / rays;
		std::printf("[debug_views] %.1f shapes tested per camera ray, of %d\n", mean, shapes);
		check(mean < shapes / 4.0, "the BVH spares the camera rays most of the shapes");

		BvhCost none;
		bvh.traverse({ 0.0f, 100.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, inverse({ 0.0f, 1.0f, 0.0f }), FLT_MAX, none);
		check(none.total() == 0, "a ray that misses the scene's box costs nothing");
	}

	// --- What the views see, pixel by pixel ---
	RaytracerSystem rt;
	rt.max_bounces = 4;
	rt.prepare_cpu_scene(reg);

	CameraComponent camera;
	camera.target = { 0.0f, 0.5f, 0.0f };
	camera.fov = 50.0f;
	TransformComponent eye;
	eye.position = { 0.0f, 2.0f, 8.0f };
	const int w = 64, h = 36;
	const int sky_x = 32, sky_y = 0;      // above everything
	const int floor_x = 5, floor_y = 35;  // the floor near the camera
	const int mirror_x = 32, mirror_y = 20; // the mirror ball

	{
		const auto sky = rt.probe_pixel(camera, eye, sky_x, sky_y, w, h, 16);
		check(!sky.hit, "the sky pixel hits nothing");
		check(sky.paths == 16 && sky.bounces == 0.0f, "a path that escapes at once does not bounce");

		const auto ground = rt.probe_pixel(camera, eye, floor_x, floor_y, w, h, 64);
		check(ground.hit && ground.entity == floor, "the floor pixel hits the floor");
		check(near(ground.normal, { 0.0f, 1.0f, 0.0f }, 1e-4f), "the floor's normal points up (the Normals view)");
		const Vector3 linear = { std::pow(200 / 255.0f, 2.2f), std::pow(60 / 255.0f, 2.2f), std::pow(40 / 255.0f, 2.2f) };
		check(near(ground.base_color, linear, 1e-5f), "the floor's base colour, linear (the Albedo view)");
		check(ground.cost.nodes >= 1 && ground.cost.primitives >= 1, "finding the floor costs something (the BVH Cost view)");
		check(ground.bounces >= 0.5f && ground.bounces <= (float)rt.max_bounces,
			"the floor's paths bounce, up to Max Bounces (the Bounces view)");

		const auto ball = rt.probe_pixel(camera, eye, mirror_x, mirror_y, w, h, 16);
		check(ball.hit && ball.entity == mirror, "the centre pixel hits the mirror ball");

		const auto again = rt.probe_pixel(camera, eye, floor_x, floor_y, w, h, 64);
		check(again.bounces == ground.bounces && again.cost.total() == ground.cost.total(), "probing is deterministic");
	}

	// The Bounces view counts the rays the path inspector records: sample k's
	// path has its camera ray plus one vertex per bounce.
	{
		bool agree = true;
		for (int y = 0; y < h; y += 5) {
			for (int x = 0; x < w; x += 7) {
				const auto probe = rt.probe_pixel(camera, eye, x, y, w, h, 1);
				const auto record = rt.inspect_pixel(camera, eye, x, y, w, h, 0);
				if (probe.bounces != (float)(record.vertices.size() - 1)) agree = false;
			}
		}
		check(agree, "a sample's bounces are its recorded path's vertices after the camera ray");
	}

	// Max Bounces caps every path.
	{
		rt.max_bounces = 1;
		bool capped = true;
		for (int y = 0; y < h; y += 5)
			for (int x = 0; x < w; x += 7)
				if (rt.probe_pixel(camera, eye, x, y, w, h, 8).bounces > 1.0f) capped = false;
		check(capped, "no path bounces more than Max Bounces");
		rt.max_bounces = 4;
	}

	// Flat: no bounce at all. Lite: only mirrors bounce, so the rough floor
	// doesn't and the mirror ball does.
	{
		rt.apply_quality_preset(RenderQualityPreset::Flat);
		bool still = true;
		for (int y = 0; y < h; y += 5)
			for (int x = 0; x < w; x += 7)
				if (rt.probe_pixel(camera, eye, x, y, w, h, 4).bounces != 0.0f) still = false;
		check(still, "nothing bounces in the Flat preset");

		rt.apply_quality_preset(RenderQualityPreset::Lite);
		check(rt.probe_pixel(camera, eye, floor_x, floor_y, w, h, 8).bounces == 0.0f,
			"a rough floor doesn't bounce in the Lite preset");
		check(rt.probe_pixel(camera, eye, mirror_x, mirror_y, w, h, 8).bounces >= 1.0f,
			"a mirror bounces in the Lite preset");
	}

	if (s_failures == 0) std::printf("[debug_views] all checks passed\n");
	return s_failures == 0 ? 0 : 1;
}
