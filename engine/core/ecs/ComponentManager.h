// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef COMPONENTMANAGER_H
#define COMPONENTMANAGER_H

#include <any>
#include <exception>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include "ComponentArray.h"
#include "Signature.h"
#include "Log.h"

namespace doriax {

	using ComponentId = unsigned char;


	// Dense index per component type, so an array lookup is a vector subscript instead
	// of hashing typeid().name() on every call.
	class DORIAX_API ComponentTypeRegistry {
	public:
		static size_t indexOf(const char* mangledName);
	};

	template<typename T>
	inline size_t componentTypeIndex(){
		// Cached per module; the shared registry keeps the value equal across them.
		static const size_t index = ComponentTypeRegistry::indexOf(typeid(T).name());
		return index;
	}

	// Index per C++ script class, from 1
	class DORIAX_API ScriptTypeRegistry {
	public:
		static size_t indexOf(const char* mangledName);
	};

	template<typename T>
	inline size_t scriptTypeIndex(){
		static const size_t index = ScriptTypeRegistry::indexOf(typeid(T).name());
		return index;
	}


	class DORIAX_API ComponentManager {
	private:
		struct ComponentEntry {
			std::shared_ptr<ComponentArrayBase> array;
			ComponentId id = 0;
		};

		// Indexed by componentTypeIndex<T>(); unregistered types keep an empty slot.
		std::vector<ComponentEntry> entries{};
		ComponentId nextComponentIdId{};
		// the same arrays by component id
		std::vector<ComponentArrayBase*> arrays{};
		// arrays a destroy left removed slots in, room for all
		std::vector<ComponentArrayBase*> pendingArrays{};
		Signature pending{};

		const ComponentEntry* findEntry(size_t index) const {
			if (index >= entries.size() || !entries[index].array){
				return nullptr;
			}
			return &entries[index];
		}

	public:
		template<typename T>
		void registerComponent() {
			const size_t index = componentTypeIndex<T>();

			if (index >= entries.size()){
				entries.resize(index + 1);
			}

			if (entries[index].array){
				Log::error("Registering component type more than once");
				return;
			}
			if (nextComponentIdId >= Signature().size()){
				Log::error("Cannot register more than %zu component types", Signature().size());
				throw std::out_of_range("Too many component types");
			}

			// Ids stay sequential: they are signature bit positions.
			std::shared_ptr<ComponentArrayBase> array = std::make_shared<ComponentArray<T>>();
			// so a destroy never allocates to note an array
			pendingArrays.reserve(arrays.size() + 1);
			arrays.push_back(array.get());
			entries[index].array = std::move(array);
			entries[index].id = nextComponentIdId;

			++nextComponentIdId;
		}

		template<typename T>
		ComponentId getComponentId() const{
			if (const ComponentEntry* entry = findEntry(componentTypeIndex<T>())){
				return entry->id;
			}

			// Not a default: 0 is the first component's signature bit.
			Log::error("Component not registered before use");
			throw std::out_of_range("Component not registered before use");
		}

		// Raw pointer: copying the shared_ptr cost an atomic pair per access. Never
		// null, since every caller dereferences it right away.
		template<typename T>
		ComponentArray<T>* getComponentArray() const {
			if (const ComponentEntry* entry = findEntry(componentTypeIndex<T>())){
				return static_cast<ComponentArray<T>*>(entry->array.get());
			}

			Log::error("Component not registered before use");
			throw std::out_of_range("Component not registered before use");
		}

		template<typename T>
		void addComponent(Entity entity) {
			getComponentArray<T>()->insert(entity);
		}

		template<typename T>
		void addComponent(Entity entity, const T& component) {
			getComponentArray<T>()->insert(entity, component);
		}

		template<typename T>
		void addComponent(Entity entity, T&& component) {
			using Component = std::remove_cv_t<std::remove_reference_t<T>>;
			getComponentArray<Component>()->insert(entity, std::forward<T>(component));
		}

		// what it held, freed by the array's release()
		template<typename T>
		void* removeComponent(Entity entity) {
			return getComponentArray<T>()->remove(entity);
		}

		template<typename T>
		T* findComponent(Entity entity) const {
			return getComponentArray<T>()->findComponent(entity);
		}

		template<typename T>
		T& getComponent(Entity entity) const {
			return getComponentArray<T>()->getComponent(entity);
		}

		template<typename T>
	    T* findComponentFromIndex(size_t index) const{
		    return getComponentArray<T>()->findComponentFromIndex(index);
	    }

		template<typename T>
	    T& getComponentFromIndex(size_t index) const {
		    return getComponentArray<T>()->getComponentFromIndex(index);
	    }

		size_t getArrayCount() const {
			return entries.size();
		}

		// visits the arrays of its signature only; returns the
		// components that could not go, the first error kept;
		// holders of what the others held go to releasing, which
		// has room for one per array
		Signature entityDestroyed(Entity entity, Signature signature, std::exception_ptr& error,
				std::vector<std::pair<ComponentArrayBase*, void*>>& releasing) {
			Signature kept;
			// [] over test(): no range check on this path
			for (size_t id = 0; id < arrays.size() && signature.any(); id++) {
				if (!signature[id]){
					continue;
				}
				signature[id] = false;
				ComponentArrayBase* array = arrays[id];
				// noted first: a crash guard can jump out of the call
				if (!pending[id]){
					pending[id] = true;
					pendingArrays.push_back(array);
				}
				try{
					if (void* holder = array->entityDestroyed(entity)){
						releasing.emplace_back(array, holder);
					}
				}catch (...){
					if (!error){
						error = std::current_exception();
					}
					kept[id] = true;
				}
			}
			return kept;
		}

		void compact() {
			for (ComponentArrayBase* array : pendingArrays){
				array->compact();
			}
			pendingArrays.clear();
			pending.reset();
		}
	};

}

#endif //COMPONENTMANAGER_H
