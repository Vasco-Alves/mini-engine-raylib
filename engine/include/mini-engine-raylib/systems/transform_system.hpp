#pragma once

#include <mini-ecs/registry.hpp>

namespace me::systems {
	// Checks all transforms and recalculates matrices if they moved
	void transform_update();
	// The same on a given registry instead of the engine's (headless tests and
	// tools that build a scene without me::init).
	void transform_update(me::Registry& registry);
}