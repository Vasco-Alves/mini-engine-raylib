#pragma once

// Undoable structural operations: add/remove component, create/delete/duplicate
// entity. All of them drive off the engine component registry (me::ecs), so any
// component the engine can serialize is automatically supported.
//
// These commands store raw entity ids. mini-ecs recycles a destroyed entity's
// id (with a new generation) once the frame's deferred deletions run, so an
// id means "the entity there when this command last ran": the history relies
// on replaying strictly in order to find the same entity at it again. An
// entity restored by Undo gets a new id; each command updates its own stored
// id so its Redo stays paired. (Component edits hold generation-checked
// me::Entity handles instead, which turn into no-ops once stale.)

#include "editor/core/icommands.hpp"

#include <mini-ecs/registry.hpp>
#include <mini-engine-raylib/ecs/component_registry.hpp>
#include <mini-engine-raylib/ecs/components.hpp>

#include <raymath.h>

#include <algorithm>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace editor {

	// =========================================================================
	// ADD COMPONENT (by registry meta name, e.g. "Material")
	// =========================================================================
	class AddComponentCommand : public ICommand {
	public:
		AddComponentCommand(me::Registry& reg, me::entity::entity_id entity, std::string meta_name)
			: m_Reg(&reg), m_Entity(entity), m_Meta(me::ecs::find(meta_name)) {}

		void Execute() override {
			if (!m_Meta || !m_Reg->is_alive(m_Entity)) return;
			// Loading an empty json object constructs the component with defaults.
			if (!m_Meta->has(*m_Reg, m_Entity)) m_Meta->load(*m_Reg, m_Entity, me::ecs::json::object());
		}

		void Undo() override {
			if (!m_Meta || !m_Reg->is_alive(m_Entity)) return;
			if (m_Meta->has(*m_Reg, m_Entity)) m_Meta->remove(*m_Reg, m_Entity);
		}

	private:
		me::Registry* m_Reg;
		me::entity::entity_id m_Entity;
		const me::ecs::ComponentMeta* m_Meta;
	};

	// =========================================================================
	// REMOVE COMPONENT — snapshots the component so Undo can restore it
	// (asset-backed components reload their native handles from the saved paths)
	// =========================================================================
	class RemoveComponentCommand : public ICommand {
	public:
		RemoveComponentCommand(me::Registry& reg, me::entity::entity_id entity, std::string meta_name)
			: m_Reg(&reg), m_Entity(entity), m_Meta(me::ecs::find(meta_name)) {
			if (m_Meta && m_Reg->is_alive(m_Entity) && m_Meta->has(*m_Reg, m_Entity))
				m_Saved = m_Meta->save(*m_Reg, m_Entity);
		}

		void Execute() override {
			if (!m_Meta || !m_Reg->is_alive(m_Entity)) return;
			if (m_Meta->has(*m_Reg, m_Entity)) m_Meta->remove(*m_Reg, m_Entity);
		}

		void Undo() override {
			if (!m_Meta || m_Saved.is_null() || !m_Reg->is_alive(m_Entity)) return;
			if (!m_Meta->has(*m_Reg, m_Entity)) m_Meta->load(*m_Reg, m_Entity, m_Saved);
		}

	private:
		me::Registry* m_Reg;
		me::entity::entity_id m_Entity;
		const me::ecs::ComponentMeta* m_Meta;
		me::ecs::json m_Saved; // null until the ctor captured a live component
	};

	// =========================================================================
	// DELETE ENTITIES — one or several (a multi-selection) as one step.
	// Snapshots every component and hierarchy link; children outside the set
	// are orphaned to the root, as they always were. Undo recreates the set
	// (new ids), links it back among itself and to the entities that survived,
	// in the original sibling order, and re-claims the orphans. Deleting a
	// parent together with its child therefore restores the pair intact.
	// =========================================================================
	class DeleteEntitiesCommand : public ICommand {
	public:
		DeleteEntitiesCommand(me::Registry& reg, const std::vector<me::entity::entity_id>& entities)
			: m_Reg(&reg) {
			for (auto e : entities)
				if (e != me::entity::null && reg.is_alive(e) &&
					std::find(m_Entities.begin(), m_Entities.end(), e) == m_Entities.end())
					m_Entities.push_back(e);
		}

		void Execute() override {
			// Snapshot once, on the first Execute (Redo reuses it, re-keyed by Undo).
			if (!m_Snapshotted) snapshot();

			// Unlink everything first, then destroy: unlinking reads parents and
			// children that may themselves be in the set.
			for (auto e : m_Entities) {
				auto* t = transform(e);
				if (!t) continue;
				if (auto* p = transform(t->parent)) p->remove_child(e);
				for (auto child : t->children)
					if (auto* ct = transform(child)) ct->parent = me::entity::null;
			}
			for (auto e : m_Entities)
				if (m_Reg->is_alive(e)) m_Reg->destroy_entity(e);
		}

		void Undo() override {
			// 1. Recreate the entities and their components.
			std::unordered_map<me::entity::entity_id, me::entity::entity_id> remap;
			for (const auto& s : m_Saved) {
				const auto id = m_Reg->create_entity().get_id();
				remap[s.id] = id;
				for (const auto& m : me::ecs::components())
					if (s.components.contains(m.name)) m.load(*m_Reg, id, s.components[m.name]);
			}
			auto resolve = [&](me::entity::entity_id id) {
				if (auto it = remap.find(id); it != remap.end()) return it->second;
				return (id != me::entity::null && m_Reg->is_alive(id)) ? id : me::entity::null;
			};

			// 2. Transform::load only reads the local TRS: rebuild the links.
			//    Each restored entity first gets its children back, in their old
			//    order (restored ones and the orphans that survived)...
			for (const auto& s : m_Saved) {
				if (auto* t = transform(remap[s.id])) {
					t->parent = me::entity::null;
					t->children.clear();
				}
			}
			for (const auto& s : m_Saved) {
				const auto id = remap[s.id];
				auto* t = transform(id);
				if (!t) continue;
				for (auto c : s.children) {
					const auto child = resolve(c);
					auto* ct = transform(child);
					if (!ct) continue;
					// An orphan reparented since would sit under two parents.
					if (ct->parent != me::entity::null && ct->parent != id)
						if (auto* other = transform(ct->parent)) other->remove_child(child);
					ct->parent = id;
					t->children.push_back(child);
				}
			}
			// ...then the ones whose parent survived go back to their old slot
			//    among its children (ascending, so earlier slots fill first).
			std::vector<const Saved*> by_slot;
			for (const auto& s : m_Saved) by_slot.push_back(&s);
			std::sort(by_slot.begin(), by_slot.end(),
				[](const Saved* a, const Saved* b) { return a->index_in_parent < b->index_in_parent; });
			for (const Saved* s : by_slot) {
				if (remap.count(s->parent)) continue; // linked by its restored parent above
				const auto parent = resolve(s->parent);
				auto* pt = transform(parent);
				auto* t = transform(remap[s->id]);
				if (!pt || !t) continue;
				t->parent = parent;
				const size_t at = std::min(s->index_in_parent, pt->children.size());
				pt->children.insert(pt->children.begin() + (std::ptrdiff_t)at, remap[s->id]);
			}

			// 3. A Redo deletes the restored entities: re-key the snapshot.
			for (auto& s : m_Saved) {
				if (auto it = remap.find(s.parent); it != remap.end()) s.parent = it->second;
				for (auto& c : s.children)
					if (auto it = remap.find(c); it != remap.end()) c = it->second;
			}
			m_Entities.clear();
			for (auto& s : m_Saved) {
				s.id = remap[s.id];
				m_Entities.push_back(s.id);
			}
		}

	private:
		struct Saved {
			me::entity::entity_id id;
			me::ecs::json components;
			me::entity::entity_id parent = me::entity::null;
			size_t index_in_parent = 0;
			std::vector<me::entity::entity_id> children;
		};

		me::components::TransformComponent* transform(me::entity::entity_id id) {
			if (id == me::entity::null || !m_Reg->is_alive(id)) return nullptr;
			return m_Reg->try_get_component<me::components::TransformComponent>(id);
		}

		void snapshot() {
			m_Snapshotted = true;
			for (auto e : m_Entities) {
				if (!m_Reg->is_alive(e)) continue;
				Saved s;
				s.id = e;
				s.components = me::ecs::json::object();
				for (const auto& m : me::ecs::components())
					if (m.has(*m_Reg, e)) s.components[m.name] = m.save(*m_Reg, e);
				if (auto* t = transform(e)) {
					s.parent = t->parent;
					s.children = t->children;
					if (auto* p = transform(t->parent)) {
						auto it = std::find(p->children.begin(), p->children.end(), e);
						s.index_in_parent = (size_t)(it - p->children.begin());
					}
				}
				m_Saved.push_back(std::move(s));
			}
		}

		me::Registry* m_Reg;
		std::vector<me::entity::entity_id> m_Entities;
		std::vector<Saved> m_Saved;
		bool m_Snapshotted = false;
	};

	// =========================================================================
	// DUPLICATE ENTITY — clone every component via the registry. The clone joins
	// the source's parent but never claims the source's children (a raw Transform
	// copy would alias them, leaving two parents fighting over one child).
	// =========================================================================
	class DuplicateEntityCommand : public ICommand {
	public:
		DuplicateEntityCommand(me::Registry& reg, me::entity::entity_id source)
			: m_Reg(&reg), m_Source(source) {}

		void Execute() override {
			if (!m_Reg->is_alive(m_Source)) return;

			auto clone = m_Reg->create_entity();
			m_Clone = clone.get_id();
			me::ecs::clone_entity(*m_Reg, m_Source, m_Clone);

			if (auto* t = m_Reg->try_get_component<me::components::TransformComponent>(m_Clone)) {
				t->children.clear(); // never steal the source's children
				if (t->parent != me::entity::null) {
					auto* p = m_Reg->try_get_component<me::components::TransformComponent>(t->parent);
					if (p) p->add_child(m_Clone);
					else   t->parent = me::entity::null;
				}
			}

			if (auto* tag = m_Reg->try_get_component<me::components::TagComponent>(m_Clone))
				tag->name += " (Clone)";
			else
				m_Reg->add_component<me::components::TagComponent>(m_Clone, { "Entity (Clone)" });
		}

		void Undo() override {
			if (m_Clone == me::entity::null || !m_Reg->is_alive(m_Clone)) return;
			if (auto* t = m_Reg->try_get_component<me::components::TransformComponent>(m_Clone)) {
				if (t->parent != me::entity::null)
					if (auto* p = m_Reg->try_get_component<me::components::TransformComponent>(t->parent))
						p->remove_child(m_Clone);
				for (auto child : t->children)
					if (auto* ct = m_Reg->try_get_component<me::components::TransformComponent>(child))
						ct->parent = me::entity::null;
			}
			m_Reg->destroy_entity(m_Clone);
		}

		me::entity::entity_id clone_id() const { return m_Clone; }

	private:
		me::Registry* m_Reg;
		me::entity::entity_id m_Source;
		me::entity::entity_id m_Clone = me::entity::null;
	};

	// =========================================================================
	// REPARENT — hierarchy drag-drop and "Unparent" (null parent = root). The
	// entity stays where it is in the world: its local position, rotation and
	// scale are recomputed against the new parent (the shear a rotated,
	// unevenly scaled parent would need is dropped). Undo puts it back under
	// its old parent, in its old place among the siblings.
	// =========================================================================
	class ReparentCommand : public ICommand {
	public:
		ReparentCommand(me::Registry& reg, me::entity::entity_id entity, me::entity::entity_id new_parent)
			: m_Reg(&reg), m_Entity(entity), m_NewParent(new_parent) {
			auto* t = transform(entity);
			if (!t) return;
			m_OldParent = t->parent;
			m_Old = { t->position, t->rotation, t->rotation_quat, t->scale };
			if (auto* p = transform(t->parent)) {
				auto it = std::find(p->children.begin(), p->children.end(), entity);
				m_OldIndex = (size_t)(it - p->children.begin());
			}

			// The entity's world matrix, expressed in the new parent's space.
			Matrix local = t->model_matrix;
			if (auto* p = transform(new_parent)) local = MatrixMultiply(t->model_matrix, MatrixInvert(p->model_matrix));
			Vector3 position, scale;
			Quaternion rotation;
			MatrixDecompose(local, &position, &rotation, &scale);
			rotation = QuaternionNormalize(rotation);
			const Vector3 euler = QuaternionToEuler(rotation);
			m_New = { position, { euler.x * RAD2DEG, euler.y * RAD2DEG, euler.z * RAD2DEG }, rotation, scale };
		}

		void Execute() override { apply(m_NewParent, m_New, (size_t)-1); }
		void Undo() override { apply(m_OldParent, m_Old, m_OldIndex); }

	private:
		struct Local {
			Vector3 position{ 0.0f, 0.0f, 0.0f };
			Vector3 rotation{ 0.0f, 0.0f, 0.0f }; // Euler degrees (the Inspector's)
			Quaternion rotation_quat{ 0.0f, 0.0f, 0.0f, 1.0f };
			Vector3 scale{ 1.0f, 1.0f, 1.0f };
		};

		me::components::TransformComponent* transform(me::entity::entity_id id) {
			if (id == me::entity::null || !m_Reg->is_alive(id)) return nullptr;
			return m_Reg->try_get_component<me::components::TransformComponent>(id);
		}

		// `index`: where among the parent's children (past the end = last).
		void apply(me::entity::entity_id parent, const Local& s, size_t index) {
			auto* t = transform(m_Entity);
			if (!t) return;

			if (auto* p = transform(t->parent)) p->remove_child(m_Entity);
			t->parent = me::entity::null;
			if (auto* p = transform(parent)) {
				t->parent = parent;
				const size_t at = std::min(index, p->children.size());
				p->children.insert(p->children.begin() + (std::ptrdiff_t)at, m_Entity);
			}
			t->position = s.position;
			t->rotation = s.rotation;
			t->rotation_quat = s.rotation_quat;
			t->scale = s.scale;
			t->is_dirty = true;
		}

		me::Registry* m_Reg;
		me::entity::entity_id m_Entity;
		me::entity::entity_id m_NewParent;
		me::entity::entity_id m_OldParent = me::entity::null;
		size_t m_OldIndex = (size_t)-1;
		Local m_Old;
		Local m_New;
	};

	// =========================================================================
	// REPLACE COMPONENT STATE — swaps a component's serialized snapshot (used
	// for Script attach/detach, where entries change inside one component).
	// A null snapshot means "component absent".
	// =========================================================================
	class ReplaceComponentCommand : public ICommand {
	public:
		ReplaceComponentCommand(me::Registry& reg, me::entity::entity_id entity,
			std::string meta_name, me::ecs::json after)
			: m_Reg(&reg), m_Entity(entity), m_Meta(me::ecs::find(meta_name)), m_After(std::move(after)) {
			if (m_Meta && m_Reg->is_alive(entity) && m_Meta->has(*m_Reg, entity))
				m_Before = m_Meta->save(*m_Reg, entity);
		}

		void Execute() override { apply(m_After); }
		void Undo() override { apply(m_Before); }

	private:
		void apply(const me::ecs::json& state) {
			if (!m_Meta || !m_Reg->is_alive(m_Entity)) return;
			if (m_Meta->has(*m_Reg, m_Entity)) m_Meta->remove(*m_Reg, m_Entity);
			if (!state.is_null()) m_Meta->load(*m_Reg, m_Entity, state);
		}

		me::Registry* m_Reg;
		me::entity::entity_id m_Entity;
		const me::ecs::ComponentMeta* m_Meta;
		me::ecs::json m_Before; // null = component was absent
		me::ecs::json m_After;  // null = remove the component
	};

	// =========================================================================
	// CREATE ENTITY: Tag + Transform, optionally parented and placed, carrying
	// a 3D primitive and/or any other components, so "Create Cube", "Create
	// Point Light" or dropping a model into the viewport is one undo step.
	// =========================================================================
	class CreateEntityCommand : public ICommand {
	public:
		CreateEntityCommand(me::Registry& reg, std::string name,
			me::entity::entity_id parent = me::entity::null,
			std::optional<me::components::Shape3DComponent::Type> primitive = std::nullopt)
			: m_Reg(&reg), m_Name(std::move(name)), m_Parent(parent), m_Primitive(primitive) {}

		// Placement (relative to the parent, if any). Set before the command runs.
		CreateEntityCommand& at(Vector3 position, Vector3 rotation_deg = { 0.0f, 0.0f, 0.0f }) {
			m_Position = position;
			m_Rotation = rotation_deg;
			return *this;
		}

		// More components, added on every Execute so Redo rebuilds the same entity
		// (asset-backed components reload their asset each time).
		CreateEntityCommand& with(std::function<void(me::Entity)> setup) {
			m_Setup = std::move(setup);
			return *this;
		}

		void Execute() override {
			auto e = m_Reg->create_entity();
			m_Created = e.get_id();
			e.add_component(me::components::TagComponent{ m_Name });

			me::components::TransformComponent tc{ m_Position, m_Rotation, {1,1,1} };
			if (m_Parent != me::entity::null && m_Reg->is_alive(m_Parent)) {
				if (auto* p = m_Reg->try_get_component<me::components::TransformComponent>(m_Parent)) {
					tc.parent = m_Parent;
					p->add_child(m_Created);
				}
			}
			e.add_component(tc);
			if (m_Primitive)
				e.add_component(me::components::Shape3DComponent{ *m_Primitive, me::Color::white });
			if (m_Setup) m_Setup(e);
		}

		void Undo() override {
			if (m_Created == me::entity::null || !m_Reg->is_alive(m_Created)) return;
			if (auto* t = m_Reg->try_get_component<me::components::TransformComponent>(m_Created)) {
				if (t->parent != me::entity::null)
					if (auto* p = m_Reg->try_get_component<me::components::TransformComponent>(t->parent))
						p->remove_child(m_Created);
				for (auto child : t->children) // children the user parented under it since
					if (auto* ct = m_Reg->try_get_component<me::components::TransformComponent>(child))
						ct->parent = me::entity::null;
			}
			m_Reg->destroy_entity(m_Created);
		}

		me::entity::entity_id created_id() const { return m_Created; }

	private:
		me::Registry* m_Reg;
		std::string m_Name;
		me::entity::entity_id m_Parent;
		std::optional<me::components::Shape3DComponent::Type> m_Primitive;
		Vector3 m_Position = { 0.0f, 0.0f, 0.0f };
		Vector3 m_Rotation = { 0.0f, 0.0f, 0.0f };
		std::function<void(me::Entity)> m_Setup;
		me::entity::entity_id m_Created = me::entity::null;
	};

} // namespace editor
