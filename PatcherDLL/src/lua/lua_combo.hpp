#pragma once

#include <stdint.h>

#include "lua_hooks.hpp"

// =============================================================================
// Combo access from Lua: read and force a melee soldier's combo state, and
// callbacks for entering a state and for a combo attack landing.
//
//   GetCharacterComboState(charIndex)          -> state, previousState
//   SetCharacterComboState(charIndex, "STATE") -> true, or nil
//   GetComboAttackHitId()                      -> attack id inside OnComboAttackHit
//   OnComboStateEnter(fn(charIndex, unit))     + Name/Team/Class filters, Release
//   OnComboAttackHit(fn(attacker, victim))     + Name/Team/Class filters, Release
//
// Where the engine keeps it. Every melee weapon instance (WeaponMelee) is the
// per-soldier combo runtime: m_pCombo points at the shared, read-only Combo, and
// m_eComboState is an index into Combo::m_aState. States and AttackIds survive
// only as PblHashes, so the names are recorded while the .combo file is parsed:
// the PblHash constructor call in Combo::ReadConfig's State("NAME") case and the
// one in Attack::_ReadConfig's AttackId case go through a wrapper here.
//
// Forcing a state. SetCharacterComboState queues the request and the weapon's
// next WeaponMelee::Update applies it, before the stock update runs, with the
// engine's own sequence from WeaponMelee::Deselect: ExitState, EnterState,
// previous state = new state, previous duration = 0, ReleaseDamageData. Not
// applying it on the spot matters: OnComboAttackHit runs inside
// WeaponMelee::UpdateFire, which is still walking the old state's attacks and
// damage record. The state is replicated (WeaponMelee::Write/Read send
// m_eComboState), so call it on the host.
//
// Events. Both are engine events of the <Character,GameObject> family, so they
// filter, release and stub out on network clients exactly like the stock On*
// callbacks. OnComboStateEnter fires after WeaponMelee::EnterState with the
// character and its unit; GetCharacterComboState gives the state and the one
// before it. OnComboAttackHit fires in WeaponMelee::UpdateFire once per victim
// per attack (the engine's own de-duplication), after the victim failed to
// deflect and just before ApplyDamage; GetComboAttackHitId gives the attack's
// AttackId.
//
//                                         modtools    Steam       GOG
//   Combo::ReadConfig State hash call     -           0x00475239  -
//   Attack::_ReadConfig AttackId call     -           0x00472770  -
//   WeaponMelee::EnterState               -           0x0068BC30  -
//   WeaponMelee::ExitState                -           0x0068BEF0  -
//   WeaponMelee::ReleaseDamageData        -           0x0068BC00  -
//   WeaponMelee::Update                   -           0x00689290  -
//   WeaponMelee::UpdateFire hit site      -           0x0068CFBF  -
//   WeaponMelee vtable                    -           0x007B1578  -
//
// Steam only for now: GOG needs port_gog.py run against a GOG exe, and modtools
// has its own layout. On other builds the functions and events are left out.
// =============================================================================

void lua_combo_install(uintptr_t exe_base);
void lua_combo_uninstall();

// Lua functions, registered from lua_funcs.cpp.
int lua_GetCharacterComboState(lua_State* L);
int lua_SetCharacterComboState(lua_State* L);
int lua_GetComboAttackHitId(lua_State* L);

// True once the hooks are in; register_lua_functions() only adds the functions
// then.
bool lua_combo_available();

// Called when a new mission's functions are registered: drops queued requests
// and per-weapon bookkeeping from the previous mission.
void lua_combo_reset();
