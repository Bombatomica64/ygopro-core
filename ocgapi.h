/*
 * Copyright (c) 2019, Dylam De La Torre, (DyXel)
 * Copyright (c) 2019-2025, Edoardo Lolletti (edo9300) <edoardo762@gmail.com>
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef OCGAPI_H
#define OCGAPI_H
#include "ocgapi_types.h"

#ifdef __cplusplus
#define EXTERN_C extern "C"
#else
#define EXTERN_C
#endif

#if defined(OCGCORE_EXPORT_FUNCTIONS)
#if defined(_WIN32)
#define OCGAPI EXTERN_C __declspec(dllexport)
#else
#define OCGAPI EXTERN_C __attribute__ ((visibility ("default")))
#endif
#else
#define OCGAPI EXTERN_C
#endif

/*** CORE INFORMATION ***/
OCGAPI void OCG_GetVersion(int* major, int* minor);

/*** DUEL CREATION AND DESTRUCTION ***/
OCGAPI int OCG_CreateDuel(OCG_Duel* out_ocg_duel, const OCG_DuelOptions* options_ptr);
OCGAPI void OCG_DestroyDuel(OCG_Duel ocg_duel);
/*
	Equivalent to destroying the duel, creating a new one with the passed options and loading again all
	the scripts that were passed to OCG_LoadScript before the first card was added, but way faster since
	the lua state is kept and rolled back. Cards have to be added again and OCG_StartDuel called again.
	- The scripts mentioned above (constant.lua, utility.lua...) MUST NOT be loaded again by the caller.
	- The first reset of a duel is slow, as it's the one preparing the state later resets roll back to. The same
	  happens when scriptReader, payload2, flags, team1, team2 or enableUnsafeLibraries change between resets.
	- Must not be called from inside one of the callbacks.
	Returns an OCG_DuelCreationStatus, on failure the duel is left untouched.
*/
#define OCG_HAS_RESET_DUEL 1
OCGAPI int OCG_ResetDuel(OCG_Duel ocg_duel, const OCG_DuelOptions* options_ptr);
OCGAPI void OCG_DuelNewCard(OCG_Duel ocg_duel, const OCG_NewCardInfo* info_ptr);
OCGAPI void OCG_StartDuel(OCG_Duel ocg_duel);

/*
	Save and restore a duel at any point between two calls. The state only fits the very same duel it was taken from, and only
	until that duel is destroyed. OCG_DuelSaveSize returns 0 if the duel can't be saved (platforms other than linux, compilers
	whose containers ignore a replaced operator new, or a duel that outgrew its memory). Pointers returned by OCG_DuelGetMessage and the queries are not valid after a load.
*/
#define OCG_HAS_SAVE_DUEL 1
OCGAPI uint32_t OCG_DuelSaveSize(OCG_Duel ocg_duel);
OCGAPI void OCG_DuelSave(OCG_Duel ocg_duel, void* out);
OCGAPI void OCG_DuelLoad(OCG_Duel ocg_duel, const void* state, uint32_t size);
/*
	Deals again, at random, everything `viewer` can't see: the order of both decks, and which of the opponent's unseen cards are
	in hand, set on the field or still in the deck. Also changes the seed of the duel, so future coins, dice and draws differ.
	`known_hand` lists the passcodes `viewer` knows to be in the opponent's hand: those cards stay there.
	Meant for looking ahead without cheating: save, redeal, play on, load. Call it only while `viewer` is asked for a main phase
	action, a battle phase action or a chain: the lists behind the other questions point to the cards that would be moved.
	The opponent's decklist itself is not hidden. A set card stays if something already refers to it (a target, an equip) or if
	it was set as another kind of card (a monster in the spell & trap zone).
*/
OCGAPI void OCG_DuelRedealHidden(OCG_Duel ocg_duel, uint8_t viewer, uint64_t seed, const uint32_t* known_hand, uint32_t known_count);

/*** DUEL PROCESSING AND QUERYING ***/
OCGAPI int OCG_DuelProcess(OCG_Duel ocg_duel);
OCGAPI void* OCG_DuelGetMessage(OCG_Duel ocg_duel, uint32_t* length);
OCGAPI void OCG_DuelSetResponse(OCG_Duel ocg_duel, const void* buffer, uint32_t length);
OCGAPI int OCG_LoadScript(OCG_Duel ocg_duel, const char* buffer, uint32_t length, const char* name);

OCGAPI uint32_t OCG_DuelQueryCount(OCG_Duel ocg_duel, uint8_t team, uint32_t loc);
OCGAPI void* OCG_DuelQuery(OCG_Duel ocg_duel, uint32_t* length, const OCG_QueryInfo* info_ptr);
OCGAPI void* OCG_DuelQueryLocation(OCG_Duel ocg_duel, uint32_t* length, const OCG_QueryInfo* info_ptr);
OCGAPI void* OCG_DuelQueryField(OCG_Duel ocg_duel, uint32_t* length);

#undef OCGAPI
#undef EXTERN_C

#endif /* OCGAPI_H */
