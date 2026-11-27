#pragma once

// The icon that says what an entity "is" (camera, light, model, primitive,
// sound...), judged by its most telling component. Shared by the hierarchy
// rows and the inspector header so both read the same at a glance.

#include "editor/ui/ui.hpp"

#include <mini-ecs/registry.hpp>
#include <mini-engine-raylib/ecs/components.hpp>
#include <mini-engine-raylib/ecs/audio_components.hpp>
#include <mini-engine-raylib/ecs/script_component.hpp>

namespace editor::ui {

	struct EntityIcon {
		const char* glyph;
		ImVec4 color;
	};

	inline EntityIcon entity_icon(me::Registry& reg, me::entity::entity_id e) {
		using namespace me::components;
		const ImVec4 teal(0.36f, 0.78f, 0.76f, 1.0f);
		if (reg.try_get_component<CameraComponent>(e)) return { ICON_FA_VIDEO, col::info };
		if (reg.try_get_component<DirectionalLightComponent>(e)) return { ICON_FA_SUN, col::warning };
		if (reg.try_get_component<LightComponent>(e)) return { ICON_FA_LIGHTBULB, col::warning };
		if (reg.try_get_component<Model3DComponent>(e)) return { ICON_FA_CUBES, col::accent_text };
		if (auto* s = reg.try_get_component<Shape3DComponent>(e)) {
			switch (s->type) {
			case Shape3DComponent::Sphere: return { ICON_FA_GLOBE, col::text_dim };
			case Shape3DComponent::Plane:  return { ICON_FA_SQUARE, col::text_dim };
			default:                       return { ICON_FA_CUBE, col::text_dim };
			}
		}
		if (reg.try_get_component<BackgroundMusicComponent>(e)) return { ICON_FA_MUSIC, teal };
		if (reg.try_get_component<AudioSourceComponent>(e)) return { ICON_FA_VOLUME_HIGH, teal };
		if (reg.try_get_component<AudioListenerComponent>(e)) return { ICON_FA_HEADPHONES, teal };
		if (reg.try_get_component<ScriptComponent>(e)) return { ICON_FA_CODE, col::success };
		return { ICON_FA_CIRCLE_DOT, col::text_faint };
	}

} // namespace editor::ui
