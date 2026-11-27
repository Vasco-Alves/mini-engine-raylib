#pragma once

// Adding things to the scene from outside the Hierarchy (the Content Browser,
// drops into the viewport): where new entities appear, and the undoable
// operations that create or extend them.

#include "editor/core/entity_commands.hpp"
#include "editor/core/icommands.hpp"

#include <mini-engine-raylib/assets/assets.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/ecs/script_component.hpp>

#include <raylib.h>
#include <raymath.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace editor {

	// Spawn points rounded to the Inspector's precision, with -0 made 0, so a
	// new entity reads "1.25", not "1.2499998" or "-0.000".
	inline Vector3 tidy_position(Vector3 p) {
		auto tidy = [](float v) {
			v = std::round(v * 1000.0f) / 1000.0f;
			return v == 0.0f ? 0.0f : v;
		};
		return { tidy(p.x), tidy(p.y), tidy(p.z) };
	}

	// Where new entities appear when they aren't dropped at a specific point:
	// on the ground (y = 0) under the centre of the editor view, so they show up
	// where you are looking rather than at a world origin that may be
	// off-screen. `eye` and `target` are the editor camera's position and
	// look-at point. Falls back to a point a few units in front of the camera
	// when the view doesn't meet the ground nearby (horizon, sky).
	inline Vector3 view_spawn_point(Vector3 eye, Vector3 target) {
		Vector3 fwd = Vector3Subtract(target, eye);
		const float len = Vector3Length(fwd);
		fwd = (len > 1e-6f) ? Vector3Scale(fwd, 1.0f / len) : Vector3{ 0.0f, 0.0f, -1.0f };
		if (fwd.y < -0.05f) {
			const float t = -eye.y / fwd.y;
			if (t > 0.0f && t < 60.0f) return tidy_position(Vector3Add(eye, Vector3Scale(fwd, t)));
		}
		return tidy_position(Vector3Add(eye, Vector3Scale(fwd, 8.0f)));
	}

	// Adds a model at `position` as one undoable step (a Tag named after the
	// file, a Transform and the Model). Returns the new entity.
	inline me::entity::entity_id spawn_model(me::Registry& reg, CommandHistory& history,
		const std::string& vfs_path, Vector3 position) {
		const std::string name = std::filesystem::path(vfs_path).stem().string();
		auto cmd = std::make_unique<CreateEntityCommand>(reg, name);
		cmd->at(tidy_position(position)).with([vfs_path](me::Entity e) {
			e.add_component(me::components::Model3DComponent{ me::assets::load_model(vfs_path.c_str()), me::Color::white });
		});
		auto* raw = cmd.get();
		history.AddCommand(std::move(cmd));
		return raw->created_id();
	}

	// Attaches a Lua script to an entity as one undoable step. Returns false
	// when the entity already runs that script.
	inline bool attach_script(me::Registry& reg, CommandHistory& history,
		me::entity::entity_id entity, const std::string& vfs_path) {
		std::vector<std::string> paths;
		if (auto* sc = reg.try_get_component<me::components::ScriptComponent>(entity))
			for (const auto& inst : sc->scripts) paths.push_back(inst.path);
		if (std::find(paths.begin(), paths.end(), vfs_path) != paths.end()) return false;
		paths.push_back(vfs_path);

		me::ecs::json arr = me::ecs::json::array();
		for (const auto& p : paths) arr.push_back({ {"path", p} });
		history.AddCommand(std::make_unique<ReplaceComponentCommand>(
			reg, entity, "Script", me::ecs::json{ {"scripts", arr} }));
		return true;
	}

} // namespace editor
