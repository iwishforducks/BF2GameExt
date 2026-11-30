#pragma once

#include <stdint.h>

#include "lua_hooks.hpp"

// =============================================================================
// Holding one character on another's bone, from Lua.
//
//   AttachCharacterToBone(victim, holder, "bone", "animation" [, x, y, z]) -> true, or nil
//   DetachCharacter(victim [, vx, vy, vz])                                  -> true, or nil
//   GetCharacterHolder(victim)                                              -> holder, or nil
//   GetAttachedCharacter(holder)                                            -> victim, or nil
//   GetObjectCharacter(object)                                              -> character, or nil
//   KillCharacter(victim [, killer])                                        -> true, or nil
//   OnCharacterDetached(fn(victim, holderUnit)) + filters, Release; GetCharacterDetachReason()
//
// How it holds. The engine already has the primitive: EntitySoldier::SetPilotInfo
// (Controllable vtable +0x84) poses a soldier at a matrix someone else supplies and
// plays a full-body custom animation, which is how exposed vehicle pilots, the
// animated-prop AttachTrigger and the grappling hook carry soldiers. This module
// does what EntityPropAnimated::Update does for its attached soldier, every frame
// right after the victim's own EntitySoldier::Update:
//
//   world = inverse(victim bind bone_root) * offset * holder bone * holder matrix
//   SetPilotInfo(world, 0, animation, true, -1, -1, -1, dt)
//   LockInput(1)                     (the grappling hook's lock: no move, no fire)
//
// The holder's bone comes from its animated pose, which the engine keeps only for
// IsAcklay units (AcklayData; GetPose is null otherwise); without one the victim
// rides the holder's origin. On attach the victim's collision is re-registered as
// attached, as the prop does; on release it goes back to soft collision and
// Stand(), as the grappling hook does.
//
// The animation must be a custom soldier animation registered at load, i.e. named
// by some loaded ODF's PilotAnimation (a soldier ODF works too), SoldierAnimation
// or AttachTrigger. "X" plays each bank's <bank>_<weapon>_X clip.
//
// Releases. A victim is let go automatically when it dies (SetPilotInfo writes the
// soldier state directly and would otherwise drag a dead soldier back into the
// held pose), when its holder dies, and when either unit is gone. Every release,
// scripted or not, fires CharacterDetached.
//
// Multiplayer: nothing here is networked; it runs where it is called (the host).
//
//                                         modtools    Steam       GOG
//   EntitySoldier::Update                 -           0x004E8920  -
//   SoldierAnimationBank::FindAnimation   -           0x0063CAC0  -
//   RedPose lookup                        -           0x00726E00  -
//   collision remove / attached / soft    -           0x00463C60 / 0x00463C40 / 0x00463C00  -
//   collision IsInCollisionList           -           0x00464460  -
//   DamageOwner::DamageOwner              -           0x00488570  -
//   Damageable::InstantDeath              -           0x004889D0  -
// =============================================================================

void lua_attach_install(uintptr_t exe_base);
void lua_attach_uninstall();
bool lua_attach_available();

// New mission: forget every attachment (the units are gone with the old level).
void lua_attach_reset();

int lua_AttachCharacterToBone(lua_State* L);
int lua_DetachCharacter(lua_State* L);
int lua_GetCharacterHolder(lua_State* L);
int lua_GetAttachedCharacter(lua_State* L);
int lua_GetObjectCharacter(lua_State* L);
int lua_KillCharacter(lua_State* L);
int lua_GetCharacterDetachReason(lua_State* L);
