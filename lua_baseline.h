/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef LUA_BASELINE_H_
#define LUA_BASELINE_H_

#include <cstddef>
#include <cstdint>
#include <memory> //std::unique_ptr
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct lua_State;

/*
	Snapshot of the whole mutable lua state (every table, metatable and closure upvalue that
	scripts can reach), used to roll a warm lua_State back to the point where only the
	bootstrap scripts had been loaded.

	Scripts do keep state outside of the duel objects (s.global_check, Auxiliary.ToResetFuncTable,
	file level locals such as chain.lua's data_table, functions overridden by a card script...),
	so reusing a lua_State without rolling it back would leak that state in the next duel.
*/
class lua_baseline {
public:
	// The caller must guarantee that no group is alive, as the weak references table is recreated empty
	// "untracked" is the registry reference of a table that has to be left alone
	lua_baseline(lua_State* L, int weak_lua_references, int untracked);
	~lua_baseline();
	// Rolls back everything, card classes in "loaded_classes" are dropped from the global table first
	void restore(lua_State* L, const std::vector<uint32_t>& loaded_classes);
	/*
		Makes the card classes in "loaded_classes" part of the snapshot.
		Must be called after having loaded them on top of a just restored state, fails if
		loading them had side effects other than creating the classes themselves.
	*/
	bool extend(lua_State* L, const std::vector<uint32_t>& loaded_classes);
private:
	// Describes the expected content of a table, defined in the source file as it can depend on lua's internals
	class table_image;
	// Bitwise identity of a lua value, collectable values are anchored by the snapshot
	struct identity {
		uint64_t bits;
		int32_t type;
		bool operator==(const identity& other) const {
			return bits == other.bits && type == other.type;
		}
	};
	struct tracked_table {
		int self; // index in the store
		const void* self_ptr;
		int content; // index in the store of the copy of the table
		int metatable; // index in the store, or 0
		const void* metatable_ptr;
		std::unique_ptr<table_image> image;
	};
	struct tracked_upvalue {
		int function; // index in the store
		int upvalue;
		int value; // index in the store
		const void* location; // where the value is stored, if known
		identity id;
	};
	static identity identify(lua_State* L, int index);
	static void reconcile(lua_State* L, int table, int content);
	static void push_class_name(lua_State* L, uint32_t code);
	bool is_unchanged(lua_State* L, int store, const tracked_table& entry) const;
	bool is_unchanged(lua_State* L, int store, const tracked_upvalue& entry) const;
	int save(lua_State* L, int store);
	int visit(lua_State* L, int store, int index);
	void track_visited(lua_State* L, int store);
	void capture(lua_State* L, int store, int untracked);

	// Tables and functions are visited once, and "queue" has the ones not tracked yet
	std::unordered_map<const void*, int> seen;
	std::unordered_set<const void*> seen_upvalues;
	std::vector<int> queue;
	int store_size{};

	std::vector<tracked_table> tables; // the first one is the global table
	std::vector<tracked_upvalue> upvalues;
	int weak_lua_references;
	int store_ref;
	int registry_copy; // index in the store
	int registry_size;
	int stack_top;
};

#endif /* LUA_BASELINE_H_ */
