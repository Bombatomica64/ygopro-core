/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <cstdio> //std::snprintf
#include <cstring> //std::memcpy, std::memcmp
#include <utility> //std::move
#include "group.h"
#include "lua_baseline.h"
#include "scriptlib.h"

/*
	Checking thousands of values through the lua api takes longer than setting up the duel itself, so
	when the headers of a known lua version are available its data structures are compared directly.
	They are only ever read, any change goes through the api.
*/
#if !defined(OCGCORE_NO_LUA_INTERNALS) && defined(__has_include) && LUA_VERSION_NUM == 504
#if LUA_VERSION_RELEASE_NUM >= 50406 && __has_include("lobject.h")
#define OCGCORE_LUA_INTERNALS
#include "lobject.h"
#endif
#endif

lua_baseline::identity lua_baseline::identify(lua_State* L, int index) {
	identity ret{ 0, lua_type(L, index) };
	switch(ret.type) {
	case LUA_TNIL:
		break;
	case LUA_TBOOLEAN:
		ret.bits = static_cast<uint64_t>(lua_toboolean(L, index));
		break;
	case LUA_TNUMBER:
		if(lua_isinteger(L, index)) {
			ret.bits = static_cast<uint64_t>(lua_tointeger(L, index));
			ret.type |= 0x100; // 1 and 1.0 are distinct values
		} else {
			const auto number = lua_tonumber(L, index);
			std::memcpy(&ret.bits, &number, sizeof(number) < sizeof(ret.bits) ? sizeof(number) : sizeof(ret.bits));
		}
		break;
	case LUA_TSTRING:
		ret.bits = reinterpret_cast<uintptr_t>(lua_tostring(L, index));
		break;
	default:
		ret.bits = reinterpret_cast<uintptr_t>(lua_topointer(L, index));
		break;
	}
	return ret;
}
#ifdef OCGCORE_LUA_INTERNALS
static bool is_same_payload(int type, const Value& lhs, const void* rhs) {
	// these are fully described by their type, the rest is garbage
	if(novariant(type) == LUA_TNIL || novariant(type) == LUA_TBOOLEAN)
		return true;
	return std::memcmp(&lhs, rhs, sizeof(Value)) == 0;
}
class lua_baseline::table_image {
	std::vector<Node> nodes;
	std::vector<TValue> array;
	const Node* node_ptr{};
	const TValue* array_ptr{};

	static size_t array_size(const Table* table) {
		size_t size = table->alimit;
		// alimit can be just an hint for the length operator, the real size is the next power of 2
		if(!isrealasize(table) && size != 0) {
			size_t real_size = 1;
			while(real_size < size)
				real_size *= 2;
			size = real_size;
		}
		return size;
	}
	static bool is_same_node(const Node& lhs, const Node& rhs) {
		const bool is_nil = ttisnil(&lhs.i_val);
		if(is_nil != static_cast<bool>(ttisnil(&rhs.i_val)))
			return false;
		// keys without a value are leftovers, that could be marked as dead or be overwritten
		return is_nil || (rawtt(&lhs.i_val) == rawtt(&rhs.i_val) && is_same_payload(rawtt(&lhs.i_val), lhs.u.value_, &rhs.u.value_)
						  && keytt(&lhs) == keytt(&rhs) && is_same_payload(keytt(&lhs), keyval(&lhs), &keyval(&rhs)));
	}
	static bool is_same_value(const TValue& lhs, const TValue& rhs) {
		const bool is_nil = ttisnil(&lhs);
		if(is_nil != static_cast<bool>(ttisnil(&rhs)))
			return false;
		return is_nil || (rawtt(&lhs) == rawtt(&rhs) && is_same_payload(rawtt(&lhs), lhs.value_, &rhs.value_));
	}
public:
	static bool needs_stack() { return false; }
	void record(lua_State* L, int index) {
		const auto* table = static_cast<const Table*>(lua_topointer(L, index));
		node_ptr = table->node;
		array_ptr = table->array;
		nodes.resize(sizenode(table));
		std::memcpy(static_cast<void*>(nodes.data()), node_ptr, nodes.size() * sizeof(Node));
		array.resize(array_size(table));
		if(!array.empty())
			std::memcpy(static_cast<void*>(array.data()), array_ptr, array.size() * sizeof(TValue));
	}
	bool matches(lua_State*, int, const void* ptr, const void* metatable) const {
		const auto* table = static_cast<const Table*>(ptr);
		if(table->metatable != metatable || table->node != node_ptr || static_cast<size_t>(sizenode(table)) != nodes.size()
		   || table->array != array_ptr || array_size(table) != array.size())
			return false;
		// The padding could differ as well, so this is only a shortcut
		static constexpr size_t BLOCK = 16;
		for(size_t i = 0; i < nodes.size(); i += BLOCK) {
			const auto count = nodes.size() - i < BLOCK ? nodes.size() - i : BLOCK;
			if(std::memcmp(&nodes[i], &node_ptr[i], count * sizeof(Node)) == 0)
				continue;
			for(size_t j = i; j < i + count; ++j) {
				if(!is_same_node(nodes[j], node_ptr[j]))
					return false;
			}
		}
		for(size_t i = 0; i < array.size(); ++i) {
			if(!is_same_value(array[i], array_ptr[i]))
				return false;
		}
		return true;
	}
};
#else
class lua_baseline::table_image {
	struct slot {
		identity key;
		identity value;
	};
	std::vector<slot> slots; // in iteration order
public:
	static bool needs_stack() { return true; }
	void record(lua_State* L, int index) {
		slots.clear();
		lua_pushnil(L);
		while(lua_next(L, index)) {
			slots.push_back({ identify(L, -2), identify(L, -1) });
			lua_pop(L, 1);
		}
	}
	bool matches(lua_State* L, int index, const void*, const void* metatable) const {
		const void* current_metatable = nullptr;
		if(lua_getmetatable(L, index)) {
			current_metatable = lua_topointer(L, -1);
			lua_pop(L, 1);
		}
		if(current_metatable != metatable)
			return false;
		auto it = slots.begin();
		const auto end = slots.end();
		lua_pushnil(L);
		while(lua_next(L, index)) {
			if(it == end || !(identify(L, -1) == it->value) || !(identify(L, -2) == it->key)) {
				lua_pop(L, 2);
				return false;
			}
			++it;
			lua_pop(L, 1);
		}
		return it == end;
	}
};
#endif
void lua_baseline::reconcile(lua_State* L, int table, int content) {
	// Overwrite or drop what is there (assigning existing fields while iterating is allowed)...
	lua_pushnil(L);
	while(lua_next(L, table)) {
		lua_pushvalue(L, -2);
		lua_rawget(L, content);
		if(!(identify(L, -1) == identify(L, -2))) {
			lua_pushvalue(L, -3);
			lua_insert(L, -2);
			lua_rawset(L, table);
			lua_pop(L, 1);
		} else
			lua_pop(L, 2);
	}
	// ...then add back what was removed
	lua_pushnil(L);
	while(lua_next(L, content)) {
		lua_pushvalue(L, -2);
		if(lua_rawget(L, table) == LUA_TNIL) {
			lua_pushvalue(L, -3);
			lua_pushvalue(L, -3);
			lua_rawset(L, table);
		}
		lua_pop(L, 2);
	}
}
void lua_baseline::push_class_name(lua_State* L, uint32_t code) {
	char name[32];
	std::snprintf(name, sizeof(name), "c%u", code);
	lua_pushstring(L, name);
}
bool lua_baseline::is_unchanged(lua_State* L, int store, const tracked_table& entry) const {
	if(!table_image::needs_stack())
		return entry.image->matches(L, 0, entry.self_ptr, entry.metatable_ptr);
	lua_rawgeti(L, store, entry.self);
	const auto ret = entry.image->matches(L, lua_gettop(L), entry.self_ptr, entry.metatable_ptr);
	lua_pop(L, 1);
	return ret;
}
bool lua_baseline::is_unchanged(lua_State* L, int store, const tracked_upvalue& entry) const {
#ifdef OCGCORE_LUA_INTERNALS
	const auto* value = static_cast<const TValue*>(entry.location);
	return rawtt(value) == entry.id.type && is_same_payload(entry.id.type, value->value_, &entry.id.bits);
#else
	lua_rawgeti(L, store, entry.function);
	lua_getupvalue(L, -1, entry.upvalue);
	const auto ret = identify(L, -1) == entry.id;
	lua_pop(L, 2);
	return ret;
#endif
}
lua_baseline::lua_baseline(lua_State* L, int weak_lua_references_, int untracked) : weak_lua_references(weak_lua_references_) {
	luaL_checkstack(L, 20, nullptr);
	stack_top = lua_gettop(L);
	lua_newtable(L);
	const auto store = lua_gettop(L);
	lua_pushvalue(L, store);
	store_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	capture(L, store, untracked);
	lua_settop(L, stack_top);
}
lua_baseline::~lua_baseline() = default;
//Moves the value on the top of the stack in the store, -1 +0
int lua_baseline::save(lua_State* L, int store) {
	lua_rawseti(L, store, ++store_size);
	return store_size;
}
//Returns the index in the store of the value (or of its metatable for userdatas), 0 if there's nothing to track
int lua_baseline::visit(lua_State* L, int store, int index) {
	switch(lua_type(L, index)) {
	case LUA_TUSERDATA:
		// The object itself is immutable from lua, but the metatable is a regular table
		if(!lua_getmetatable(L, index))
			return 0;
		break;
	case LUA_TTABLE:
	case LUA_TFUNCTION:
		lua_pushvalue(L, index);
		break;
	default:
		return 0;
	}
	const auto ptr = lua_topointer(L, -1);
	if(auto it = seen.find(ptr); it != seen.end()) {
		lua_pop(L, 1);
		return it->second;
	}
	const auto id = save(L, store);
	seen.emplace(ptr, id);
	queue.push_back(id);
	return id;
}
void lua_baseline::track_visited(lua_State* L, int store) {
	for(size_t i = 0; i < queue.size(); ++i) {
		const auto self = queue[i];
		lua_rawgeti(L, store, self);
		const auto object = lua_gettop(L);
		if(lua_istable(L, object)) {
			tracked_table entry{ self, lua_topointer(L, object), 0, 0, nullptr, std::make_unique<table_image>() };
			if(lua_getmetatable(L, object)) {
				entry.metatable_ptr = lua_topointer(L, -1);
				entry.metatable = visit(L, store, -1);
				lua_pop(L, 1);
			}
			lua_newtable(L);
			const auto content = lua_gettop(L);
			lua_pushnil(L);
			while(lua_next(L, object)) {
				visit(L, store, -2);
				visit(L, store, -1);
				lua_pushvalue(L, -2);
				lua_insert(L, -2);
				lua_rawset(L, content);
			}
			entry.content = save(L, store);
			entry.image->record(L, object);
			tables.push_back(std::move(entry));
		} else {
			for(int n = 1; lua_getupvalue(L, object, n); ++n) {
				const auto* upvalue_id = lua_upvalueid(L, object, n);
				if(!seen_upvalues.insert(upvalue_id).second) {
					lua_pop(L, 1);
					continue;
				}
				visit(L, store, -1);
#ifdef OCGCORE_LUA_INTERNALS
				// No function is running, so every upvalue is closed and its location won't change
				const auto* location = lua_iscfunction(L, object) ? static_cast<const TValue*>(upvalue_id) : static_cast<const UpVal*>(upvalue_id)->v.p;
				identity id{ 0, rawtt(location) };
				std::memcpy(&id.bits, &location->value_, sizeof(Value));
#else
				const void* location = nullptr;
				const auto id = identify(L, -1);
#endif
				upvalues.push_back({ self, n, save(L, store), location, id });
			}
		}
		lua_settop(L, object - 1);
	}
	queue.clear();
}
void lua_baseline::capture(lua_State* L, int store, int untracked) {
	// These are not script visible and have their own handling
	seen.emplace(lua_topointer(L, store), 0);
	for(const auto ref : { weak_lua_references, untracked }) {
		lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
		seen.emplace(lua_topointer(L, -1), 0);
		lua_pop(L, 1);
	}

	lua_pushglobaltable(L);
	visit(L, store, -1);
	lua_pop(L, 1);
	// Every integer slot past this point is a reference taken by a duel
	registry_size = static_cast<int>(lua_rawlen(L, LUA_REGISTRYINDEX));
	lua_newtable(L);
	const auto registry = lua_gettop(L);
	for(int i = 1; i <= registry_size; ++i) {
		if(i == weak_lua_references)
			continue;
		lua_rawgeti(L, LUA_REGISTRYINDEX, i);
		lua_rawseti(L, registry, i);
	}
	registry_copy = save(L, store);
	lua_pushnil(L);
	while(lua_next(L, LUA_REGISTRYINDEX)) {
		visit(L, store, -1);
		lua_pop(L, 1);
	}
	lua_pushliteral(L, "");
	if(lua_getmetatable(L, -1)) {
		visit(L, store, -1);
		lua_pop(L, 1);
	}
	lua_pop(L, 1);
	track_visited(L, store);
}
bool lua_baseline::extend(lua_State* L, const std::vector<uint32_t>& loaded_classes) {
	luaL_checkstack(L, 20, nullptr);
	const auto top = lua_gettop(L);
	lua_rawgeti(L, LUA_REGISTRYINDEX, store_ref);
	const auto store = lua_gettop(L);
	auto& globals = tables.front();
	for(const auto& entry : tables) {
		if(&entry != &globals && !is_unchanged(L, store, entry)) {
			lua_settop(L, top);
			return false;
		}
	}
	for(const auto& entry : upvalues) {
		if(!is_unchanged(L, store, entry)) {
			lua_settop(L, top);
			return false;
		}
	}
	// The global table must have the new classes and nothing else
	lua_pushglobaltable(L);
	const auto global_table = lua_gettop(L);
	lua_rawgeti(L, store, globals.content);
	const auto content = lua_gettop(L);
	for(const auto code : loaded_classes) {
		push_class_name(L, code);
		lua_pushvalue(L, -1);
		lua_rawget(L, global_table);
		if(!lua_istable(L, -1)) {
			lua_settop(L, top);
			return false;
		}
		lua_rawset(L, content);
	}
	size_t count = 0;
	bool same = true;
	lua_pushnil(L);
	while(lua_next(L, global_table)) {
		lua_pushvalue(L, -2);
		lua_rawget(L, content);
		same = same && identify(L, -1) == identify(L, -2);
		++count;
		lua_pop(L, 2);
	}
	lua_pushnil(L);
	while(lua_next(L, content)) {
		--count;
		lua_pop(L, 1);
	}
	if(!same || count != 0) {
		lua_settop(L, top);
		return false;
	}
	globals.image->record(L, global_table);
	for(const auto code : loaded_classes) {
		push_class_name(L, code);
		lua_rawget(L, global_table);
		visit(L, store, -1);
		lua_pop(L, 1);
	}
	track_visited(L, store); // could reallocate "tables"
	lua_settop(L, top);
	return true;
}
void lua_baseline::restore(lua_State* L, const std::vector<uint32_t>& loaded_classes) {
	luaL_checkstack(L, 20, nullptr);
	lua_settop(L, stack_top);
	lua_rawgeti(L, LUA_REGISTRYINDEX, store_ref);
	const auto store = lua_gettop(L);

	// Drop all the references taken by the duel, and bring back the original ones (this includes the free list used by luaL_ref)
	for(auto i = static_cast<int>(lua_rawlen(L, LUA_REGISTRYINDEX)); i > registry_size; --i) {
		lua_pushnil(L);
		lua_rawseti(L, LUA_REGISTRYINDEX, i);
	}
	lua_rawgeti(L, store, registry_copy);
	for(int i = 1; i <= registry_size; ++i) {
		if(i == weak_lua_references)
			continue;
		lua_rawgeti(L, -1, i);
		lua_rawseti(L, LUA_REGISTRYINDEX, i);
	}
	lua_pop(L, 1);
	lua_newtable(L);
	lua_rawgeti(L, LUA_REGISTRYINDEX, weak_lua_references);
	lua_getmetatable(L, -1);
	lua_setmetatable(L, -3);
	lua_pop(L, 1);
	lua_rawseti(L, LUA_REGISTRYINDEX, weak_lua_references);

	lua_pushglobaltable(L);
	for(const auto code : loaded_classes) {
		push_class_name(L, code);
		lua_pushnil(L);
		lua_rawset(L, -3);
	}
	lua_pop(L, 1);

	for(const auto& entry : tables) {
		if(is_unchanged(L, store, entry))
			continue;
		lua_rawgeti(L, store, entry.self);
		const auto table = lua_gettop(L);
		if(entry.metatable)
			lua_rawgeti(L, store, entry.metatable);
		else
			lua_pushnil(L);
		lua_setmetatable(L, table);
		lua_rawgeti(L, store, entry.content);
		reconcile(L, table, table + 1);
		// the internal layout could have changed
		entry.image->record(L, table);
		lua_settop(L, store);
	}
	for(const auto& entry : upvalues) {
		if(is_unchanged(L, store, entry))
			continue;
		lua_rawgeti(L, store, entry.function);
		lua_rawgeti(L, store, entry.value);
		lua_setupvalue(L, -2, entry.upvalue);
		lua_settop(L, store);
	}
	lua_settop(L, stack_top);
}
