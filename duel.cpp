/*
 * Copyright (c) 2010-2015, Argon Sun (Fluorohydride)
 * Copyright (c) 2017-2025, Edoardo Lolletti (edo9300) <edoardo762@gmail.com>
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <algorithm> //std::none_of, std::sort
#include <array>
#include <cstring> //std::memcpy
#include <utility> //std::exchange, std::move
#include "card.h"
#include "duel.h"
#include "effect.h"
#include "field.h"
#include "interpreter.h"

/*
	What a duel looks like after having loaded the bootstrap scripts. Those scripts (e.g. proc_workaround.lua)
	register global effects, that have to be there in the next duels as well.
*/
struct duel_baseline {
	OCG_DuelOptions options;
	field_info infos;
	int32_t temp_card_ref;
	std::vector<effect> effects; // sorted by id
};
duel::duel(const OCG_DuelOptions& options, bool& valid_lua_lib) :
	random({ options.seed[0], options.seed[1], options.seed[2], options.seed[3] })
{
	set_options(options);
	lua = new interpreter(this, options, valid_lua_lib);
	if(!valid_lua_lib)
		return;
	game_field = new field(this, options);
	game_field->temp_card = new_card(0);
}
duel::~duel() {
	clear_objects();
}
void duel::set_options(const OCG_DuelOptions& options) {
	random = RNG::Xoshiro256StarStar({ options.seed[0], options.seed[1], options.seed[2], options.seed[3] });
	read_card_callback = options.cardReader;
	read_script_callback = options.scriptReader;
	handle_message_callback = options.logHandler;
	read_card_done_callback = options.cardReaderDone;
	read_card_payload = options.payload1;
	read_script_payload = options.payload2;
	handle_message_payload = options.payload3;
	read_card_done_payload = options.payload4;
}
void duel::clear_objects() {
	for(auto& pcard : cards)
		delete pcard;
	for(auto& pgroup : groups) {
		pgroup->container.clear();
		pgroup->is_iterator_dirty = true;
	}
	for(auto& peffect : effects)
		delete peffect;
	delete game_field;
	delete lua;
	// TODO: this should actually be an assertion as no group should outlive the lua state
	for(auto& pgroup : groups)
		delete pgroup;
	cards.clear();
	groups.clear();
	effects.clear();
	max_groups = 2048;
	game_field = nullptr;
	lua = nullptr;
}
static bool operator==(const OCG_Player& lhs, const OCG_Player& rhs) {
	return lhs.startingLP == rhs.startingLP && lhs.startingDrawCount == rhs.startingDrawCount && lhs.drawCountPerTurn == rhs.drawCountPerTurn;
}
// Description of the parts of the field that can be changed by registering global effects
static std::vector<uint64_t> get_field_signature(const field& game_field) {
	std::vector<uint64_t> ret;
	const auto& effects = game_field.effects;
	const auto& core = game_field.core;
	for(auto* container : { &effects.aura_effect, &effects.ignition_effect, &effects.activate_effect, &effects.trigger_o_effect,
							&effects.trigger_f_effect, &effects.quick_o_effect, &effects.quick_f_effect, &effects.continuous_effect }) {
		ret.push_back(container->size());
		for(const auto& [code, peffect] : *container)
			ret.push_back((static_cast<uint64_t>(code) << 32) | peffect->id);
	}
	for(auto* container : { &effects.pheff, &effects.cheff, &effects.rechargeable, &effects.spsummon_count_eff }) {
		std::set<uint32_t> ids;
		for(auto* peffect : *container)
			ids.insert(peffect->id);
		ret.push_back(ids.size());
		ret.insert(ret.end(), ids.begin(), ids.end());
	}
	ret.insert(ret.end(), { effects.indexer.size(), effects.oath.size(), effects.disable_check_set.size(), effects.grant_effect.unsorted.size() });
	ret.insert(ret.end(), { core.global_flag, core.duel_options, core.effect_count_code.size(), core.effect_count_code_duel.size(),
			   core.effect_count_code_chain.size(), core.units.size(), core.subunits.size(), core.reseted_effects.size() });
	ret.insert(ret.end(), { core.summon_counter.size(), core.normalsummon_counter.size(), core.spsummon_counter.size(),
			   core.flipsummon_counter.size(), core.attack_counter.size(), core.chain_counter.size() });
	ret.insert(ret.end(), { core.queue_event.size(), core.instant_event.size(), core.point_event.size(), core.single_event.size() });
	const auto& temp_card = *game_field.temp_card;
	ret.insert(ret.end(), { temp_card.cardid, temp_card.data.code, temp_card.indexer.size(), temp_card.relations.size(), temp_card.relate_effect.size(), temp_card.status });
	for(const auto& player : game_field.player)
		ret.insert(ret.end(), { static_cast<uint64_t>(player.lp), static_cast<uint64_t>(player.start_lp), static_cast<uint64_t>(player.start_count), static_cast<uint64_t>(player.draw_count) });
	return ret;
}
void duel::record_bootstrap_script(const char* buffer, uint32_t length, const char* name) {
	if(!bootstrapping || read_script_depth != 0 || !buffer)
		return;
	bootstrap_scripts.push_back({ std::string(buffer, length), name ? name : "", name != nullptr });
}
void duel::reset(const OCG_DuelOptions& options) {
	bootstrapping = false;
	if(options.cardReader != read_card_callback || options.payload1 != read_card_payload)
		data_cache.clear();
	const bool can_restore = [&] {
		if(!baseline)
			return false;
		const auto& old = baseline->options;
		return old.flags == options.flags && old.team1 == options.team1 && old.team2 == options.team2
			&& old.scriptReader == options.scriptReader && old.payload2 == options.payload2
			&& old.enableUnsafeLibraries == options.enableUnsafeLibraries;
	}();
	messages.clear();
	buff.clear();
	query_buffer.clear();
	assumes.clear();
	uncopy.clear();
	set_options(options);
	if(can_restore) {
		// Every retained class makes the following resets slightly slower, start over from time to time if the decks keep changing
		static constexpr size_t MAX_RETAINED_CLASSES = 1024;
		const auto new_classes = std::exchange(lua->loaded_classes, {});
		if(!can_retain_classes || retained_classes + new_classes.size() <= MAX_RETAINED_CLASSES) {
			lua->loaded_classes = new_classes;
			restore_baseline(options);
			if(!can_retain_classes || new_classes.empty())
				return;
			if(retain_classes(new_classes)) {
				retained_classes += new_classes.size();
				return;
			}
			can_retain_classes = false;
		}
	}
	rebuild(options);
	if(!can_capture_baseline)
		return;
	can_capture_baseline = capture_baseline(options);
	if(!can_capture_baseline)
		rebuild(options);
}
void duel::rebuild(const OCG_DuelOptions& options) {
	baseline.reset();
	retained_classes = 0;
	messages.clear();
	set_options(options);
	clear_objects();
	bool valid_lua_lib = true; // already checked when the duel was created
	lua = new interpreter(this, options, valid_lua_lib);
	game_field = new field(this, options);
	game_field->temp_card = new_card(0);
	for(const auto& script : bootstrap_scripts)
		lua->load_script(script.content.data(), static_cast<int>(script.content.size()), script.has_name ? script.name.data() : nullptr);
}
// Returns false if the bootstrap scripts did something that can't be replicated, in that case every reset has to go through rebuild
bool duel::capture_baseline(const OCG_DuelOptions& options) {
	if(random.state() != RNG::Xoshiro256StarStar::StateType{ options.seed[0], options.seed[1], options.seed[2], options.seed[3] })
		return false;
	const auto* temp_card = game_field->temp_card;
	if(!messages.empty() || !groups.empty() || cards.size() != 1)
		return false;
	auto candidate = std::make_unique<duel_baseline>();
	candidate->options = options;
	candidate->infos = game_field->infos;
	candidate->temp_card_ref = temp_card->ref_handle;
	for(const auto* peffect : effects) {
		if(peffect->owner != temp_card || (peffect->handler && peffect->handler != temp_card) || peffect->active_handler)
			return false;
		candidate->effects.push_back(*peffect);
	}
	std::sort(candidate->effects.begin(), candidate->effects.end(), [](const effect& e1, const effect& e2) { return e1.id < e2.id; });
	lua->collect(true);
	lua->capture_baseline();
	const auto signature = get_field_signature(*game_field);
	baseline = std::move(candidate);
	restore_baseline(options);
	return messages.empty() && signature == get_field_signature(*game_field);
}
/*
	The classes used by the previous duel are kept, so that their scripts don't have to be executed again by the next ones.
	That's only possible if executing them has no side effects, otherwise that has to happen when the first card using them is created.
*/
bool duel::retain_classes(const std::vector<uint32_t>& classes) {
	const auto& infos = game_field->infos;
	const auto random_state = random.state();
	const auto effect_count = effects.size();
	if(!lua->retain_classes(classes))
		return false;
	return effects.size() == effect_count && cards.size() == 1 && messages.empty() && random.state() == random_state
		&& infos.event_id == baseline->infos.event_id && infos.field_id == baseline->infos.field_id
		&& infos.card_id == baseline->infos.card_id && infos.copy_id == baseline->infos.copy_id
		&& std::none_of(groups.begin(), groups.end(), [](const group* pgroup) { return pgroup->weak_ref_handle != 0; });
}
void duel::restore_baseline(const OCG_DuelOptions& options) {
	for(auto& pcard : cards) {
		lua->set_ref_object(pcard->ref_handle, &lua->deleted);
		delete pcard;
	}
	for(auto& peffect : effects) {
		lua->set_ref_object(peffect->ref_handle, &lua->deleted);
		delete peffect;
	}
	delete game_field;
	cards.clear();
	effects.clear();
	for(auto& pgroup : lua->release_groups(std::exchange(groups, {})))
		groups.insert(pgroup);
	lua->restore_baseline(std::exchange(lua->loaded_classes, {}));

	game_field = new field(this, options);
	auto* temp_card = new card(this);
	cards.insert(temp_card);
	game_field->temp_card = temp_card;
	temp_card->ref_handle = baseline->temp_card_ref;
	temp_card->cardid = game_field->infos.card_id;
	lua->set_ref_object(temp_card->ref_handle, temp_card);
	for(const auto& saved : baseline->effects) {
		auto* peffect = new effect(saved);
		effects.insert(peffect);
		lua->set_ref_object(peffect->ref_handle, peffect);
		peffect->owner = temp_card;
		if(!peffect->handler)
			continue;
		peffect->handler = temp_card;
		game_field->add_effect(peffect, saved.effect_owner);
	}
	game_field->infos = baseline->infos;
	lua->collect_after_reset();
}
#if defined(__GNUC__) || defined(__clang_analyzer__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
void duel::clear() {
	static constexpr OCG_DuelOptions default_options{ {},0,{8000,5,1},{8000,5,1} };
	for(auto& pcard : cards)
		delete pcard;
	for(auto& peffect : effects) {
		lua->unregister_effect(peffect);
		delete peffect;
	}
	delete game_field;
	//force full garbage collection to clean the groups
	lua->collect(true);
	cards.clear();
	/*
		TODO: how to properly handle groups that are still around after the field was destroyed?
		If they're still here, it means they're still living as global variables somewhere, for now we
		deal with them by clearing their containers that could have been pointing to now deleted cards
	*/
	for(auto& pgroup : groups) {
		pgroup->container.clear();
		pgroup->is_iterator_dirty = true;
	}
	effects.clear();
	game_field = new field(this, default_options);
	game_field->temp_card = new_card(0);
}
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
card* duel::new_card(uint32_t code) {
	card* pcard = new card(this);
	cards.insert(pcard);
	if(code)
		pcard->data = read_card(code);
	pcard->data.code = code;
	lua->register_card(pcard);
	return pcard;
}
effect* duel::new_effect() {
	effect* peffect = new effect(this);
	effects.insert(peffect);
	lua->register_effect(peffect);
	return peffect;
}
void duel::delete_card(card* pcard) {
	cards.erase(pcard);
	delete pcard;
}
void duel::delete_group(group* pgroup) {
	groups.erase(pgroup);
	delete pgroup;
}
void duel::delete_effect(effect* peffect) {
	lua->unregister_effect(peffect);
	effects.erase(peffect);
	delete peffect;
}
void duel::generate_buffer() {
	for(auto& message : messages) {
		uint32_t size = static_cast<uint32_t>(message.data.size());
		if(size == 0)
			continue;
		write_buffer(&size, sizeof(size));
		write_buffer(message.data.data(), size);
	}
	messages.clear();
}
void duel::restore_assumes() {
	for(auto& pcard : assumes)
		pcard->assume.clear();
	assumes.clear();
}
void duel::write_buffer(const void* data, size_t size) {
	if(size == 0)
		return;
	const auto vec_size = buff.size();
	buff.resize(vec_size + size);
	std::memcpy(&buff[vec_size], data, size);
}
void duel::clear_buffer() {
	buff.clear();
}
void duel::set_response(const void* resp, size_t len) {
	game_field->returns.data.resize(len);
	if(len == 0)
		return;
	std::memcpy(game_field->returns.data.data(), resp, len);
}
/*
	Two hidden cards trade places as objects, so each keeps its own effects, and takes over from the other everything that
	belongs to the place: where it is, how it lies there, since when, whether it was set this turn.
*/
void duel::redeal_hidden(uint8_t viewer, uint64_t seed, std::vector<uint32_t> known_hand) {
	uint64_t mix = seed;
	RNG::Xoshiro256StarStar::StateType state;
	for(auto& word : state) { // splitmix64
		uint64_t z = (mix += 0x9E3779B97F4A7C15ULL);
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		word = z ^ (z >> 31);
	}
	random = RNG::Xoshiro256StarStar(state);
	auto random_below = [&](size_t n) { return static_cast<size_t>(get_next_integer(0, static_cast<int32_t>(n) - 1)); };

	// What is played from here on is thrown away by the next load, garbage included: collecting it is wasted time.
	max_groups = 65536;
	lua->relax_gc();

	auto& core = game_field->core;
	auto& own_deck = game_field->player[viewer].list_main;
	auto& other = game_field->player[1 - viewer];
	if(!core.deck_reversed) {
		for(size_t i = own_deck.size(); i > 1; --i)
			std::swap(own_deck[i - 1], own_deck[random_below(i)]);
		game_field->reset_sequence(viewer, LOCATION_DECK);
	}

	auto is_tied = [&](card* pcard) { // something already refers to this very card
		if(!pcard->relations.empty() || !pcard->relate_effect.empty() || !pcard->counters.empty() || !pcard->equiping_cards.empty() || pcard->equiping_target
		   || !pcard->effect_target_cards.empty() || !pcard->effect_target_owner.empty() || !pcard->xyz_materials.empty())
			return true;
		// an effect put on it during the duel (Soul Exchange on a set monster) would go with it to its new place
		for(const auto* effects : { &pcard->single_effect, &pcard->field_effect, &pcard->equip_effect, &pcard->target_effect, &pcard->xmaterial_effect }) {
			for(const auto& [code, peffect] : *effects) {
				if(peffect->owner != pcard || peffect->reset_flag)
					return true;
			}
		}
		return std::any_of(core.current_chain.begin(), core.current_chain.end(), [&](const chain& ch) {
			return ch.triggering_effect->get_handler() == pcard || (ch.target_cards && ch.target_cards->has_card(pcard));
		});
	};
	enum kind { MONSTER, FIELD_SPELL, SPELL_TRAP, ANY };
	auto kind_of = [](const card* pcard) {
		return (pcard->data.type & TYPE_MONSTER) ? MONSTER : (pcard->data.type & TYPE_FIELD) ? FIELD_SPELL : SPELL_TRAP;
	};
	std::vector<card*> cards_in; // the card in each place; places that only take one kind of card come first
	std::vector<kind> takes;
	auto add_place = [&](card* pcard, kind k) {
		if(pcard && pcard->owner == 1 - viewer && !is_tied(pcard)) {
			cards_in.push_back(pcard);
			takes.push_back(k);
		}
	};
	for(auto* zone : { &other.list_mzone, &other.list_szone }) {
		for(auto* pcard : *zone) {
			// a card set as something it isn't (a monster in the spell & trap zone) stays too: the others can't be there
			const bool as_itself = pcard && (kind_of(pcard) == MONSTER) == (zone == &other.list_mzone);
			if(as_itself && pcard->is_position(POS_FACEDOWN) && !pcard->is_extra_deck_monster())
				add_place(pcard, kind_of(pcard));
		}
	}
	for(auto* pcard : other.list_hand) {
		if(const auto known = std::find(known_hand.begin(), known_hand.end(), pcard->data.code); known != known_hand.end())
			known_hand.erase(known);
		else if(!pcard->is_position(POS_FACEUP) && !pcard->is_affected_by_effect(EFFECT_PUBLIC))
			add_place(pcard, ANY);
	}
	if(!core.deck_reversed) {
		for(auto* pcard : other.list_main)
			add_place(pcard, ANY);
	}
	auto dealt = cards_in;
	for(size_t i = 0; i < dealt.size(); ++i) {
		// uniform among the cards not dealt yet that fit here
		size_t fitting = 0, chosen = i;
		for(size_t j = i; j < dealt.size(); ++j) {
			if((takes[i] == ANY || kind_of(dealt[j]) == takes[i]) && random_below(++fitting) == 0)
				chosen = j;
		}
		std::swap(dealt[i], dealt[chosen]);
	}

	struct place {
		card_state current, previous;
		card::sendto_param_t sendto_param;
		uint32_t status, fieldid, fieldid_r, unique_fieldid;
		uint16_t turnid;
	};
	std::vector<place> places;
	for(auto* pcard : cards_in) {
		places.push_back({ pcard->current, pcard->previous, pcard->sendto_param, pcard->status, pcard->fieldid, pcard->fieldid_r, pcard->unique_fieldid, pcard->turnid });
	}
	for(size_t i = 0; i < dealt.size(); ++i) {
		if(dealt[i] != cards_in[i])
			cards_in[i]->cancel_field_effect();
	}
	for(size_t i = 0; i < dealt.size(); ++i) {
		auto* pcard = dealt[i];
		if(pcard == cards_in[i])
			continue;
		const auto& to = places[i];
		auto& list = to.current.location == LOCATION_MZONE ? other.list_mzone : to.current.location == LOCATION_SZONE ? other.list_szone
			: to.current.location == LOCATION_HAND ? other.list_hand : other.list_main;
		list[to.current.sequence] = pcard;
		pcard->current = to.current;
		pcard->previous = to.previous;
		pcard->sendto_param = to.sendto_param;
		pcard->status = to.status;
		pcard->fieldid = to.fieldid;
		pcard->fieldid_r = to.fieldid_r;
		pcard->unique_fieldid = to.unique_fieldid;
		pcard->turnid = to.turnid;
	}
	for(size_t i = 0; i < dealt.size(); ++i) {
		auto* pcard = dealt[i];
		if(pcard == cards_in[i])
			continue;
		pcard->apply_field_effect();
		if(pcard->get_status(STATUS_EFFECT_ENABLED)) {
			pcard->set_status(STATUS_EFFECT_ENABLED, FALSE);
			pcard->enable_field_effect(true);
		}
	}
}
// uniform integer distribution
int32_t duel::get_next_integer(int32_t l, int32_t h) {
	assert(l <= h);
	const uint64_t range = int64_t(h) - int64_t(l) + 1;
	const uint64_t lim = random.max() % range;
	uint64_t n;
	do {
		n = random();
	} while(n <= lim);
	return static_cast<int32_t>((n % range) + l);
}
duel::duel_message* duel::new_message(uint8_t message) {
	return &(messages.emplace_back(message));
}
const card_data& duel::read_card(uint32_t code) {
	if(auto search = data_cache.find(code); search != data_cache.end())
		return search->second;
	OCG_CardData data{};
	{
		const duel_heap::scope outside(static_cast<duel_heap*>(nullptr));
		read_card_callback(read_card_payload, code, &data);
	}
	auto ret = &(data_cache.emplace(code, data).first->second);
	read_card_done_callback(read_card_done_payload, &data);
	return *ret;
}
duel::duel_message::duel_message(uint8_t message) {
	write<uint8_t>(message);
}
void duel::duel_message::write(const void* buff, size_t size) {
	if(size == 0)
	   return;
	const auto vec_size = data.size();
	data.resize(vec_size + size);
	std::memcpy(&data[vec_size], buff, size);
}
void duel::duel_message::write(loc_info loc) {
	write<uint8_t>(loc.controler);
	write<uint8_t>(loc.location);
	write<uint32_t>(loc.sequence);
	write<uint32_t>(loc.position);
}

card_data::card_data(const OCG_CardData& data) {
#define COPY(val) do { val = data.val; } while(0)
	COPY(code);
	COPY(alias);
	COPY(type);
	COPY(level);
	COPY(attribute);
	COPY(race);
	COPY(attack);
	COPY(defense);
	COPY(lscale);
	COPY(rscale);
	COPY(link_marker);
#undef COPY
	if(data.setcodes == nullptr)
		return;
	uint16_t sc = 0;
	uint16_t* ptr = data.setcodes;
	for(;;) {
		std::memcpy(&sc, ptr++, sizeof(uint16_t));
		if(sc == 0)
			break;
		setcodes.insert(sc);
	}
}
