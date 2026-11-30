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

// Controls, for driving a unit from a script (an AI's special moves, say).
//   SetCharacterButton(charIndex, button, "press"|"hold"|"block"|"release" [, seconds])
//   GetCharacterStance(charIndex)  -> "stand", "sprint", ... (the soldier state)
//   GetCharacterFacing(charIndex)  -> x, y, z
// A button override is applied just before the soldier's own update, after the AI or
// player controller has written the frame's buttons, by stepping the engine's own
// Trigger::Update (Steam 0x0043A950: ECX = trigger, dt in XMM1, bool pushed, RET 4) on
// a copy of the trigger it keeps, so presses, holds and taps read as the engine's own.
bool lua_input_available();
int lua_SetCharacterButton(lua_State* L);
int lua_GetCharacterStance(lua_State* L);
int lua_GetCharacterFacing(lua_State* L);

// Camera: SetCharacterCameraTrack(charIndex [, track]) switches a player's camera to the
// engine's death camera (it stops and turns to follow the unit, as a TrackDeathOnAttach
// prop does: Trackable::TrackDeath, Steam 0x00658640) or back to the chase camera
// (Tracker::SetTrackable, 0x0065AAF0).
bool lua_camera_available();
int lua_SetCharacterCameraTrack(lua_State* L);

// Hit reactions: SetCharacterHitReactions(charIndex, enabled) turns the unit's hit flinch
// (the 1 s upper-body overlay SoldierAnimator::SetDamageDir starts on every hit, Steam
// 0x00643470) off or back on. Damage, the HUD's hit marker and the death animation's
// direction are untouched. Kept per unit, so it ends with the unit's life.
bool lua_hit_reactions_available();
int lua_SetCharacterHitReactions(lua_State* L);

// Energy (the stamina bar sprinting, jumping, rolling and combo EnergyCosts use, sized by
// the ODF's EnergyBar): GetCharacterEnergy(charIndex) -> energy, max, exhausted;
// SetCharacterEnergy(charIndex, value) and AddCharacterEnergy(charIndex, amount) -> the
// new energy. Both go through the engine's own rules (EnergyBar::SetEnergy, Steam
// 0x00491650): below zero the bar runs dry, stopping at the class minimum; refilled to
// EnergyMinSprint it recovers; it never goes over EnergyBar. Release builds only
// (SoldierLayout::energyBar).
bool lua_energy_available();
int lua_GetCharacterEnergy(lua_State* L);
int lua_SetCharacterEnergy(lua_State* L);
int lua_AddCharacterEnergy(lua_State* L);

// Explosions and positions:
//   CreateExplosion(class, x, y, z [, owner]) sets off a loaded explosion class (an
//   explosion ODF the level loaded) at a point, credited to the owner character
//   (ExplosionClass::CreateExplosion, Steam 0x0051DC10).
//   GetCharacterPosition(charIndex) -> x, y, z of the unit's origin, i.e. its feet
//   (stock GetWorldPosition gives the collision centre).
bool lua_explosion_available();
int lua_CreateExplosion(lua_State* L);
int lua_GetCharacterPosition(lua_State* L);

// Objects (the same light userdata GameObjects stock functions take):
//   GetObjectsInRange(x, y, z, radius [, max]) -> { object, ... }: soldiers, vehicles,
//   buildings and props whose collision reaches into the sphere
//   (CollisionManager::GetObjectsInRange, Steam 0x0045E210, as explosions query).
//   DamageObject(object, amount [, owner]) damages it through Damageable::ApplyDamage
//   (0x004895E0), credited to the owner character: kills count for them.
//   PushObject(object, vx, vy, vz) adds a velocity to a soldier the way an explosion's
//   push does (ApplyPush); the soldier picks fly or tumble from the result.
//   GetCharacterAim(charIndex) -> x, y, z, the direction the unit aims (Controllable
//   mEyeDir), up and down included.
bool lua_objects_available();
int lua_GetObjectsInRange(lua_State* L);
int lua_DamageObject(lua_State* L);
int lua_PushObject(lua_State* L);
int lua_GetCharacterAim(lua_State* L);

// Launches:
//   LaunchCharacter(charIndex, vx, vy, vz [, thrower]) sets the soldier's velocity and
//   puts it in its flailing FLY state (EntitySoldier::Fly, 0x004EE200) whatever the
//   direction, then follows it until it lands. OnCharacterImpact(fn(char, object)) fires
//   once for each object it runs into on the way (from EntitySoldier::CollisionCallback,
//   0x004E5380; object nil for geometry with none, at most once), never for the thrower;
//   OnCharacterLanded(fn(char)) when it comes down. GetCharacterImpactInfo() inside them
//   -> x, y, z, speed.
bool lua_flight_available();
int lua_LaunchCharacter(lua_State* L);
int lua_GetCharacterImpactInfo(lua_State* L);
