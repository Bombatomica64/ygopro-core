/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef DUEL_HEAP_H_
#define DUEL_HEAP_H_

#include <cstddef>
#include <cstdint>

/*
	Every duel lives in its own block of memory: the duel, its cards and effects, the lua state, all of it. Copying the used
	part of the block away and back saves and restores a duel in the middle of anything, lua coroutines included, because
	every pointer is valid again once the bytes are back at the same address.
	A duel is used by one thread at a time, so a block needs no locks.
*/
class duel_heap {
public:
	static constexpr size_t BLOCK_SIZE = size_t{ 256 } << 20;
	static constexpr size_t MAX_BLOCKS = 4096;

	// nullptr when the system has no more room: the duel then uses the normal heap and can't be saved
	static duel_heap* acquire();
	static void release(duel_heap* heap);
	// The block an address belongs to, nullptr if none
	static duel_heap* of(const void* ptr);

	void* allocate(size_t size);
	void free(void* ptr);

	size_t used() const { return top; }
	bool can_save() const { return !overflowed; }
	void save(void* out) const;
	void load(const void* in, size_t size);

	// What is allocated on this thread while the scope is alive goes to the block of the duel
	class scope {
	public:
		explicit scope(const void* duel) : scope(duel_heap::of(duel)) {}
		explicit scope(duel_heap* heap) : previous(current) { current = heap; }
		~scope() { current = previous; }
		scope(const scope&) = delete;
		scope& operator=(const scope&) = delete;
	private:
		duel_heap* previous;
	};
	static inline thread_local duel_heap* current = nullptr;

private:
	static constexpr size_t CLASSES = 128;
	struct free_cell { free_cell* next; };
	size_t top;
	bool overflowed;
	free_cell* free_cells[CLASSES];
};

#endif /* DUEL_HEAP_H_ */
