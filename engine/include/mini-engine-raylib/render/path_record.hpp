#pragma once

// What the path inspector records: one sample of one pixel, traced by the CPU
// path tracer ray by ray (RaytracerSystem::inspect_pixel). Each vertex says
// where a ray landed, what the surface did with it, which lights it sampled
// and what it added to the pixel, so a path can be drawn over the image and
// read step by step.

#include <raylib.h>

#include <cstdint>
#include <vector>

namespace me::raytracing {

	// A light sample taken at a path vertex (next event estimation) and the
	// shadow ray that tested it.
	struct ShadowSample {
		enum class Light : uint8_t { Point, Directional, Emitter };
		Light   light = Light::Point;
		int     index = 0;        // which light of its kind
		Vector3 origin{};         // the shading point, nudged off the surface
		Vector3 direction{};      // unit, toward the sampled point of the light
		float   length = 0.0f;    // to that point (directional lights: none, FLT_MAX)
		Vector3 visibility{};     // what got through: 0 when blocked, tinted by glass
		Vector3 radiance{};       // what it adds here: light x BRDF x cosine x visibility
	};

	// One vertex of the path: where a ray ended and what happened there.
	struct PathVertex {
		enum class Hit : uint8_t { Sky, Emitter, Surface, Glass };  // what the ray found
		enum class Next : uint8_t { None, Diffuse, Specular, Mirror, Reflect, Refract }; // how the path went on
		Hit      hit = Hit::Sky;
		Next     next = Next::None;
		Vector3  ray_origin{};    // the ray that arrived here
		Vector3  ray_direction{};
		Vector3  position{};      // where it landed (not for Sky)
		Vector3  normal{};        // facing the ray
		float    distance = 0.0f;
		uint32_t entity = 0;      // what it hit (0 for the sky)
		Vector3  base_color{};    // the surface, in linear space
		float    roughness = 0.0f;
		float    metallic = 0.0f;
		float    transmission = 0.0f;
		Vector3  throughput{};    // the path's weight on arrival
		Vector3  emitted{};       // light added here, before that weight: direct + ambient,
		                          // or the sky's or an emitter's radiance
		bool     counted = true;  // false for an emitter the previous vertex's light sampling already counted
		Vector3  weight{};        // f x cos / pdf the next ray carries (when Next isn't None)
		float    pdf = 0.0f;      // density of the chosen direction under its lobe (0: a mirror's single direction)
		float    p_spec = 0.0f;   // chance the bounce took the specular lobe
		float    survival = 1.0f; // Russian roulette: chance the path went on (1: no roulette here)
		bool     roulette_stop = false; // the roulette ended the path here
		bool     below_surface = false; // the bounce drawn pointed into the surface: the path ended here
		std::vector<ShadowSample> shadows;
	};

	struct PathRecord {
		int x = -1, y = -1;       // the pixel
		int sample = 0;           // which of its samples (0-based)
		Vector3 radiance{};       // the sample: the sum of throughput x emitted over the vertices
		Vector3 clamped{};        // after the firefly clamp, as the image accumulates it
		bool max_bounces = false; // the path was still going when it reached Max Bounces
		std::vector<PathVertex> vertices;
		bool empty() const { return vertices.empty(); }
	};

} // namespace me::raytracing
