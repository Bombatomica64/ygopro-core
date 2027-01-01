/*
 * Copyright (c) 2010-2015, Argon Sun (Fluorohydride)
 * Copyright (c) 2016-2025, Edoardo Lolletti (edo9300) <edoardo762@gmail.com>
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef DUEL_H_
#define DUEL_H_

#include <deque>
#include <memory> //std::unique_ptr
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility> //std::forward
#include <vector>
#include "common.h"
#include "duel_heap.h"
#include "group.h"
#include "interpreter.h"
#include "lua_obj.h"
#include "ocgapi_types.h"
#include "RNG/Xoshiro256.hpp"

class card;
class effect;
class field;
struct duel_baseline;
struct loc_info;

struct card_data {
	uint32_t code{};
	uint32_t alias{};
	std::set<uint16_t> setcodes;
	uint32_t type{};
	uint32_t level{};
	uint32_t attribute{};
	uint64_t race{};
	int32_t attack{};
	int32_t defense{};
	uint32_t lscale{};
	uint32_t rscale{};
	uint32_t link_marker{};
	card_data(const OCG_CardData& data);
	card_data() = default;
};

class duel {
public:
	class duel_message {
	private:
		template<typename T>
		void write_internal(T data) {
			write(&data, sizeof(T));
		}
	public:
		std::vector<uint8_t> data;
		explicit duel_message(uint8_t _message);
		void write(const void* buff, size_t size);
		void write(loc_info loc);
		template<typename T, typename T2>
		ForceInline void write(T2 data) {
			write_internal<T>(static_cast<T>(data));
		}
	};
	std::vector<uint8_t> buff;
	std::vector<uint8_t> query_buffer;
	field* game_field{};
	interpreter* lua{};
	std::unordered_set<card*> cards;
	std::unordered_set<card*> assumes;
	std::unordered_set<group*> groups;
	std::unordered_set<effect*> effects;
	std::unordered_set<effect*> uncopy;

	std::unordered_map<uint32_t, card_data> data_cache;
	
	duel() = delete;
	explicit duel(const OCG_DuelOptions& options, bool& valid_lua_lib);
	~duel();
	void clear();
	// Brings the duel to the same state of a newly created one that already loaded the bootstrap scripts
	void reset(const OCG_DuelOptions& options);
	// The scripts explicitly loaded before adding any card are the ones that reset() has to preserve
	void end_bootstrap() {
		bootstrapping = false;
	}
	void record_bootstrap_script(const char* buffer, uint32_t length, const char* name);
	
	// Groups alive before the lua garbage collector is asked to help
	size_t max_groups{ 2048 };
	void redeal_hidden(uint8_t viewer, uint64_t seed, std::vector<uint32_t> known_hand);

	card* new_card(uint32_t code);
	template<typename... Args>
	owned_lua<group> new_group(Args&&... args) {
		auto pgroup = [&]() {
			auto* pgroup = new group(this, std::forward<Args>(args)...);
			groups.insert(pgroup);
			lua->register_group(pgroup);
			return owned_lua<group>{pgroup};
		}();
		if(groups.size() > max_groups) {
			lua->collect();
			// still in use: collecting again at every new group would free nothing
			if(groups.size() > max_groups / 2)
				max_groups = groups.size() * 2;
		}
		return pgroup;
	}
	effect* new_effect();
	void delete_card(card* pcard);
	void delete_group(group* pgroup);
	void delete_effect(effect* peffect);
	void restore_assumes();
	void generate_buffer();
	void write_buffer(const void* data, size_t size);
	void clear_buffer();
	void set_response(const void* resp, size_t len);
	int32_t get_next_integer(int32_t l, int32_t h);
	duel_message* new_message(uint8_t message);
	const card_data& read_card(uint32_t code);
	inline void handle_message(const char* message, OCG_LogTypes type) {
		const duel_heap::scope outside(static_cast<duel_heap*>(nullptr));
		handle_message_callback(handle_message_payload, message, type);
	}
	inline int read_script(const char* name) {
		++read_script_depth;
		const duel_heap::scope outside(static_cast<duel_heap*>(nullptr));
		const auto ret = read_script_callback(read_script_payload, this, name);
		--read_script_depth;
		return ret;
	}
private:
	struct bootstrap_script {
		std::string content;
		std::string name;
		bool has_name;
	};
	void set_options(const OCG_DuelOptions& options);
	void clear_objects();
	void rebuild(const OCG_DuelOptions& options);
	bool capture_baseline(const OCG_DuelOptions& options);
	void restore_baseline(const OCG_DuelOptions& options);
	bool retain_classes(const std::vector<uint32_t>& classes);

	std::unique_ptr<duel_baseline> baseline;
	std::vector<bootstrap_script> bootstrap_scripts;
	bool bootstrapping{ true };
	bool can_capture_baseline{ true };
	bool can_retain_classes{ true };
	size_t retained_classes{};
	int read_script_depth{};
	std::deque<duel_message> messages;
	RNG::Xoshiro256StarStar random;
	OCG_DataReader read_card_callback;
	OCG_ScriptReader read_script_callback;
	OCG_LogHandler handle_message_callback;
	OCG_DataReaderDone read_card_done_callback;
	void* read_card_payload;
	void* read_script_payload;
	void* handle_message_payload;
	void* read_card_done_payload;
};

#endif /* DUEL_H_ */
