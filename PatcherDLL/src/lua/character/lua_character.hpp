#pragma once

#include <stdint.h>

#include "lua/lua_hooks.hpp"

// =============================================================================
// Character functions for Lua: holding characters on bones, kills, damage, launches,
// controls, cameras, energy and queries. Steam only.
//
// One file per feature in lua/character/, each with its own notes:
//   attach.cpp         AttachCharacterToBone, DetachCharacter, GetCharacterHolder,
//                      GetAttachedCharacter, GetCharacterDetachReason (+ CharacterDetached)
//   camera.cpp         SetCharacterCameraMode, GetCharacterCameraMode, SetCharacterCameraTrack
//   controls.cpp       SetCharacterButton
//   damage.cpp         KillCharacter, DamageObject, PushObject, CreateExplosion
//   energy.cpp         GetCharacterEnergy, SetCharacterEnergy, AddCharacterEnergy
//   flight.cpp         LaunchCharacter, GetCharacterImpactInfo (+ CharacterImpact/Landed)
//   hit_reactions.cpp  SetCharacterHitReactions
//   queries.cpp        GetObjectCharacter, GetCharacterStance, GetCharacterFacing,
//                      GetCharacterPosition, GetCharacterAim, GetObjectsInRange
// lua_character.cpp resolves the engine calls they share and owns the hooks:
// EntitySoldier::Update (every feature that follows a unit runs from it, in a fixed
// order), EntitySoldier::CollisionCallback (flights), SoldierAnimator::SetDamageDir
// (hit reactions), and EntitySoldier::SetupCameraTrackMatrix and Trackable::CheckFirstPerson
// (cameras). character_common.cpp has the shared character and Lua helpers.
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
//   EntitySoldier::SetupCameraTrackMatrix -           0x004F2290  -
//   Trackable::CheckFirstPerson           -           0x00658830  -
//   CameraTrackSetting::SetupCameraTrackMatrix -      0x00659090  -
// =============================================================================

void lua_character_install(uintptr_t exe_base);
void lua_character_uninstall();

// The hooks are in: the character functions get registered.
bool lua_character_available();
// LaunchCharacter's events can fire (its optional addresses resolved too).
bool lua_flight_available();

// New mission: forget every attachment, override, flight and hidden body (the units
// are gone with the old level).
void lua_character_reset();

// Registers every character function this build supports; nothing before install.
void lua_character_register(lua_State* L);
