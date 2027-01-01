/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "duel_heap.h"
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace {

constexpr size_t HEADER = 16; // in front of every cell: its size class
constexpr size_t FIRST_CELL = (sizeof(duel_heap) + 63) & ~size_t{ 63 };

// Multiples of 16 up to 512, then four sizes per doubling
constexpr size_t class_of(size_t size) {
	if(size <= 512)
		return size == 0 ? 0 : (size - 1) / 16;
	const auto log = static_cast<size_t>(std::bit_width(size - 1)) - 1; // 2^log < size <= 2^(log + 1)
	return 32 + (log - 9) * 4 + ((size - 1 - (size_t{ 1 } << log)) >> (log - 2));
}
constexpr size_t class_size(size_t index) {
	if(index < 32)
		return (index + 1) * 16;
	const auto log = 9 + (index - 32) / 4;
	return (size_t{ 1 } << log) + ((index - 32) % 4 + 1) * (size_t{ 1 } << (log - 2));
}
static_assert(class_size(class_of(1)) == 16 && class_size(class_of(512)) == 512 && class_size(class_of(513)) == 640);
static_assert(class_size(class_of(1024)) == 1024 && class_size(class_of(1025)) == 1280 && class_size(class_of(1281)) == 1536);

#if defined(__linux__)
struct block_pool {
	std::mutex mutex;
	char* base = nullptr;
	size_t count = 0;
	// fixed size, as the pool can't use the allocator it serves
	uint16_t released[duel_heap::MAX_BLOCKS];
	size_t released_count = 0;
};
constinit block_pool pool{};

thread_local bool probing = false;
thread_local size_t probed = 0;

// Some compilers (ftlc) come with containers that don't go through the operator new below: half of the duel would be left out
bool containers_use_our_new() {
	static const bool ret = [] {
		probing = true;
		probed = 0;
		{
			std::vector<int> v(100);
			std::map<int, int> m{ { 1, 1 } };
			std::unordered_map<int, int> u{ { 1, 1 } };
			std::string s(100, 'a');
			asm volatile("" : : "r"(v.data()), "r"(&m), "r"(&u), "r"(s.data()) : "memory"); // or the compiler may skip them all
		}
		probing = false;
		return probed >= 4;
	}();
	return ret;
}
#endif

}

duel_heap* duel_heap::of(const void* ptr) {
#if defined(__linux__)
	const auto offset = static_cast<size_t>(static_cast<const char*>(ptr) - pool.base);
	if(pool.base && offset < BLOCK_SIZE * MAX_BLOCKS)
		return reinterpret_cast<duel_heap*>(pool.base + offset / BLOCK_SIZE * BLOCK_SIZE);
#endif
	return nullptr;
}

duel_heap* duel_heap::acquire() {
#if defined(__linux__)
	if(!containers_use_our_new())
		return nullptr;
	std::lock_guard lock(pool.mutex);
	if(!pool.base) {
		auto* base = mmap(nullptr, BLOCK_SIZE * MAX_BLOCKS, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if(base == MAP_FAILED)
			return nullptr;
		pool.base = static_cast<char*>(base);
	}
	size_t index;
	if(pool.released_count > 0)
		index = pool.released[--pool.released_count];
	else if(pool.count < MAX_BLOCKS)
		index = pool.count++;
	else
		return nullptr;
	auto* block = pool.base + index * BLOCK_SIZE;
	if(mmap(block, BLOCK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
		pool.released[pool.released_count++] = static_cast<uint16_t>(index);
		return nullptr;
	}
	auto* heap = new (block) duel_heap; // the pages are zeroed
	heap->top = FIRST_CELL;
	return heap;
#else
	return nullptr;
#endif
}

void duel_heap::release(duel_heap* heap) {
#if defined(__linux__)
	if(!heap)
		return;
	std::lock_guard lock(pool.mutex);
	mmap(heap, BLOCK_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0); // gives the memory back
	pool.released[pool.released_count++] = static_cast<uint16_t>((reinterpret_cast<char*>(heap) - pool.base) / BLOCK_SIZE);
#endif
}

void* duel_heap::allocate(size_t size) {
	const auto index = class_of(size);
	if(index < CLASSES) {
		if(auto* cell = free_cells[index]) {
			free_cells[index] = cell->next;
			return cell;
		}
		const auto total = HEADER + class_size(index);
		if(total <= BLOCK_SIZE - top) {
			auto* cell = reinterpret_cast<char*>(this) + top;
			top += total;
			std::memcpy(cell, &index, sizeof(index));
			return cell + HEADER;
		}
	}
	overflowed = true;
	return nullptr;
}

void duel_heap::free(void* ptr) {
	size_t index;
	std::memcpy(&index, static_cast<char*>(ptr) - HEADER, sizeof(index));
	auto* cell = static_cast<free_cell*>(ptr);
	cell->next = free_cells[index];
	free_cells[index] = cell;
}

void duel_heap::save(void* out) const {
	std::memcpy(out, static_cast<const void*>(this), top);
}

void duel_heap::load(const void* in, size_t size) {
	std::memcpy(static_cast<void*>(this), in, size);
}

// The program's allocator: as usual, except on a thread that is working inside a duel.

void* operator new(size_t size) {
#if defined(__linux__)
	if(probing)
		++probed;
#endif
	if(duel_heap::current) {
		if(auto* ptr = duel_heap::current->allocate(size))
			return ptr;
	}
	for(;;) {
		if(auto* ptr = std::malloc(size ? size : 1))
			return ptr;
		const auto handler = std::get_new_handler();
		if(!handler)
			throw std::bad_alloc();
		handler();
	}
}

void operator delete(void* ptr) noexcept {
	if(auto* heap = duel_heap::of(ptr))
		heap->free(ptr);
	else
		std::free(ptr);
}
void operator delete(void* ptr, size_t) noexcept {
	operator delete(ptr);
}
