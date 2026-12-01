#pragma once

// Shared by the lua/character/ modules only; the rest of the DLL includes lua_character.hpp.
//
// lua_character.cpp resolves the engine calls below and owns the soldier hooks; each
// feature file keeps its own state and Lua functions and is reached through the
// tick/reset/register entry points at the bottom.

#include <stdint.h>

#include "lua/lua_hooks.hpp"

namespace charext {

// ---------------------------------------------------------------------------
// Layout (Steam; read off the instructions named)
// ---------------------------------------------------------------------------

// The soldier's Controllable is 0x240 into the EntitySoldier (EntityPropAnimated adds
// 0x240 to its attached soldier before calling SetPilotInfo). Character::mUnit points
// at it; the GameObject/entity is the start of the soldier.
constexpr uint32_t kControllable = 0x240;
// Entity sub-object whose vtable has GetMatrix (+0x40) and GetPose (+0x44): stock
// Lua GetEntityMatrix calls both on [entity+0xC]. The collision calls take it too.
constexpr uint32_t kGeometry       = 0x0C;
constexpr uint32_t kSlotGetMatrix  = 0x40;
constexpr uint32_t kSlotGetPose    = 0x44;
// ApplyPush(const PblVector3& dir, float speed, bool set) at +0x8C: WeaponMelee's hit
// push calls it there (CALL [EAX+0x8C] at 0x0068D00D); the soldier's is 0x004E1690.
constexpr uint32_t kSlotApplyPush   = 0x8C;
// Controllable vtable: SetPilotInfo at +0x84 (EntityPropAnimated).
constexpr uint32_t kSlotSetPilotInfo = 0x84;
// Damageable sub-object (UpdateFire: LEA ECX,[ESI+0x140] before ApplyDamage).
constexpr uint32_t kDamageable = 0x140;

constexpr int kStateDead = 15; // EntitySoldier::DEAD

// ---------------------------------------------------------------------------
// Engine calls (resolved by lua_character.cpp at install; null where a guard failed)
// ---------------------------------------------------------------------------

using VoidThisFn     = void(__fastcall*)(uintptr_t self, void* edx);
using BoolThisFn     = bool(__fastcall*)(uintptr_t self, void* edx);
using PtrThisFn      = const void*(__fastcall*)(uintptr_t self, void* edx);
using PtrArgFn       = void(__fastcall*)(uintptr_t self, void* edx, const void* arg);
using UpdateFn       = bool(__fastcall*)(uintptr_t self, void* edx, float dt);
using PushFn         = void(__fastcall*)(uintptr_t self, void* edx, const float* dir, float speed, bool set);
// Trackable::TrackDeath(int player, Character* killer), thiscall, RET 8.
using TrackDeathFn   = void(__fastcall*)(uintptr_t trackable, void* edx, int player, void* killer);
// Tracker::SetTrackable(Trackable*, int player): __fastcall(ECX, EDX).
using SetTrackableFn = void(__fastcall*)(uintptr_t trackable, int player);
// ExplosionClass::CreateExplosion(const PblVector3&, const DamageOwner&, bool, int), RET 0x10.
using CreateExplosionFn = void(__fastcall*)(void* cls, void* edx, const float* pos, const void* owner, bool flying,
                                            int collType);
// Damageable::ApplyDamage(const DamageDesc&, unsigned flags), thiscall, RET 8.
using ApplyDamageFn = bool(__fastcall*)(uintptr_t damageable, void* edx, const void* desc, uint32_t flags);
// EntitySoldier::Fly() on the entity: SetState(FLY), the flailing state explosions knock
// soldiers into.
using FlyFn = void(__fastcall*)(uintptr_t entity, void* edx);
// EntitySoldier::CollisionCallback(const CollisionResult*, CollisionObject* other,
// Restrictor*) on the entity, RET 0xC (Detours trampoline).
using CollisionCallbackFn = bool(__fastcall*)(uintptr_t entity, void* edx, const void* result, uintptr_t other,
                                              void* restrictor);
// SoldierAnimator::SetDamageDir(DAMAGEDIR), thiscall, RET 4 (Detours trampoline).
using SetDamageDirFn = void(__fastcall*)(uintptr_t animator, void* edx, int dir);
using FindAnimFn     = int(__fastcall*)(uint32_t hash);
using PoseFindFn     = const float*(__cdecl*)(const void* table, int size, uint32_t hash);
using PilotInfoFn    = void(__fastcall*)(uintptr_t self, void* edx, const float* matrix, const float* velocity,
                                      int animation, int animate, float frame1, float frame2, float blend, float dt);
using DamageOwnerFn  = void*(__fastcall*)(void* self, void* edx, void* character, void* object, int team,
                                        void* entityClass, void* weaponClass, float scale);
using InstantDeathFn = void(__fastcall*)(uintptr_t self, void* edx, const void* owner, int checkProtection);

// Always resolved once installed.
extern FindAnimFn     s_findAnim;
extern PoseFindFn     s_poseFind;
extern VoidThisFn     s_collRemove;
extern VoidThisFn     s_collAttached;
extern VoidThisFn     s_collSoft;
extern BoolThisFn     s_collInList;
extern DamageOwnerFn  s_damageOwner;
extern InstantDeathFn s_instantDeath;

// Optional: each feature that needs one is left out without it.
extern uintptr_t           s_triggerUpdate;     // Trigger::Update (SetCharacterButton)
extern TrackDeathFn        s_trackDeath;        // camera follow mode (SetCharacterCameraTrack)
extern SetTrackableFn      s_setTrackable;
// CameraTrackSetting::SetupCameraTrackMatrix: ECX = settings, dt in XMM3, then (Trackable*,
// PblMatrix&, target, aim, moveTension, aimTension, ignore) pushed, RET 0x1C. Owned by
// camera.cpp, set by lua_character.cpp; s_cameraHooked once the two camera hooks are in.
extern uintptr_t           s_trackSetup;        // camera orbit mode
extern bool                s_cameraHooked;      // SetCharacterCameraMode
extern CreateExplosionFn   s_createExplosion;   // CreateExplosion
extern uintptr_t           s_explosionList;
// CollisionManager::GetObjectsInRange: ECX = centre, EDX = out, radius in XMM1, then
// (max, ignore, filter) pushed; the caller pops them.
extern uintptr_t           s_objectsInRange;    // GetObjectsInRange
extern ApplyDamageFn       s_applyDamage;       // DamageObject
extern FlyFn               s_fly;               // LaunchCharacter
extern CollisionCallbackFn s_collisionCallback; // LaunchCharacter's impacts (trampoline)
extern SetDamageDirFn      s_setDamageDir;      // SetCharacterHitReactions (trampoline)

// True once the soldier hooks are in; every character function answers nil before.
bool installed();

template <class F>
F vslot(uintptr_t object, uint32_t slot)
{
   return reinterpret_cast<F>((*reinterpret_cast<void***>(object))[slot / 4]);
}

// ---------------------------------------------------------------------------
// Characters (character_common.cpp)
// ---------------------------------------------------------------------------

uintptr_t character_slot(int index);
uintptr_t unit_of(int index);
int       index_of(uintptr_t unit);
int       soldier_state(uintptr_t unit);
bool      is_dead_guarded(uintptr_t unit);
// A DamageOwner for a character, or the engine's empty one.
void      make_owner(void* owner, int ownerIndex);
// The unit's origin (its feet).
void      unit_position(uintptr_t unit, float* out);
// The unit's matrix (row-major: rows 0-2 are its x/y/z in world space, row 3 its origin).
bool      holder_axes(uintptr_t holder, float* out);
// ApplyPush(dir, speed, set) on an entity.
bool      push_guarded(uintptr_t object, const float* v, bool set);
float     length3(const float* v);

// Lua arguments.
int       arg_index(lua_State* L, int n);
float     arg_float(lua_State* L, int n);
uintptr_t arg_object(lua_State* L, int n);
int       push_index_or_nil(lua_State* L, int index);

// ---------------------------------------------------------------------------
// Features. tick runs from the soldier's update hook (before: ahead of the stock
// update; else after it), reset on a new mission, register when the Lua state is built.
// ---------------------------------------------------------------------------

// attach.cpp: AttachCharacterToBone and friends.
void attach_tick(uintptr_t unit, float dt);
bool attach_holds(uintptr_t victim);           // the unit is held by someone
uintptr_t attach_holder_of(uintptr_t victim);  // its holder (Controllable), or 0
void attach_release_killed(uintptr_t victim);  // let go of it for KillCharacter
void attach_reset();
void attach_register(lua_State* L);

// controls.cpp: SetCharacterButton.
void controls_tick_before(uintptr_t unit, float dt);
void controls_reset();
void controls_register(lua_State* L);

// camera.cpp: SetCharacterCameraMode, GetCharacterCameraMode, SetCharacterCameraTrack.
void camera_tick_before(uintptr_t unit, float dt);   // orbit: the look input turns the camera
void camera_tick(uintptr_t unit);                    // a mode ends with its unit
// From the EntitySoldier::SetupCameraTrackMatrix hook: true if this module wrote the matrix.
bool camera_matrix_override(uintptr_t trackable, float* matrix, float dt);
// From the Trackable::CheckFirstPerson hook: 1 first person, 0 third, -1 the engine decides.
int  camera_first_person(uintptr_t trackable);
void camera_reset();
void camera_register(lua_State* L);

// damage.cpp: KillCharacter, DamageObject, PushObject, CreateExplosion.
void damage_tick(uintptr_t unit);
void damage_reset();
void damage_register(lua_State* L);

// energy.cpp: Get/Set/AddCharacterEnergy.
void energy_register(lua_State* L);

// flight.cpp: LaunchCharacter, GetCharacterImpactInfo.
void flight_tick(uintptr_t unit, float dt);
void flight_note_contact(uintptr_t unit, uintptr_t other);   // from the collision hook
bool flight_available();
void flight_reset();
void flight_register(lua_State* L);

// hit_reactions.cpp: SetCharacterHitReactions.
void hit_reactions_tick(uintptr_t unit);
bool hit_reactions_blocked(uintptr_t animator, int dir);     // from the SetDamageDir hook
void hit_reactions_reset();
void hit_reactions_register(lua_State* L);

// queries.cpp: GetObjectCharacter, GetCharacterStance/Facing/Position/Aim, GetObjectsInRange.
void queries_register(lua_State* L);

} // namespace charext
