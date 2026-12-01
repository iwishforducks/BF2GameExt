#include "pch.h"
#include "lua_character.hpp"
#include "character_internal.hpp"
#include "core/entity_layout.hpp"
#include "core/game_addrs.hpp"
#include "core/game_build.hpp"
#include "core/resolve.hpp"
#include "util/install_log.hpp"

#include <detours.h>

// See lua_character.hpp. This file resolves the engine calls the character modules use,
// installs the soldier hooks and hands each frame, reset and registration to the
// modules in a fixed order.

namespace charext {

FindAnimFn     s_findAnim     = nullptr;
PoseFindFn     s_poseFind     = nullptr;
VoidThisFn     s_collRemove   = nullptr;
VoidThisFn     s_collAttached = nullptr;
VoidThisFn     s_collSoft     = nullptr;
BoolThisFn     s_collInList   = nullptr;
DamageOwnerFn  s_damageOwner  = nullptr;
InstantDeathFn s_instantDeath = nullptr;

uintptr_t           s_triggerUpdate     = 0;
TrackDeathFn        s_trackDeath        = nullptr;
SetTrackableFn      s_setTrackable      = nullptr;
CreateExplosionFn   s_createExplosion   = nullptr;
uintptr_t           s_explosionList     = 0;
uintptr_t           s_objectsInRange    = 0;
ApplyDamageFn       s_applyDamage       = nullptr;
FlyFn               s_fly               = nullptr;
CollisionCallbackFn s_collisionCallback = nullptr;
SetDamageDirFn      s_setDamageDir      = nullptr;

namespace {

UpdateFn s_update    = nullptr; // Detours trampoline
bool     s_installed = false;

// EntitySoldier::SetupCameraTrackMatrix(PblMatrix&, float): thiscall on the soldier's
// Trackable, RET 8. Trackable::CheckFirstPerson(int player): thiscall, RET 4. Both Detours
// trampolines, for camera.cpp.
using SetupCameraFn      = void(__fastcall*)(uintptr_t trackable, void* edx, float* matrix, float dt);
using CheckFirstPersonFn = bool(__fastcall*)(uintptr_t trackable, void* edx, int player);
SetupCameraFn      s_setupCamera      = nullptr;
CheckFirstPersonFn s_checkFirstPerson = nullptr;

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------

// Button overrides go in before the soldier's own update; everything that follows the
// unit (held victims, hidden bodies, flights, hit reactions) after it.
bool __fastcall hooked_soldier_update(uintptr_t unit, void* /*edx*/, float dt)
{
   controls_tick_before(unit, dt);
   camera_tick_before(unit, dt);
   const bool alive = s_update(unit, nullptr, dt);
   attach_tick(unit, dt);
   damage_tick(unit);
   flight_tick(unit, dt);
   hit_reactions_tick(unit);
   camera_tick(unit);
   return alive;
}

void __fastcall hooked_setup_camera(uintptr_t trackable, void* edx, float* matrix, float dt)
{
   if (camera_matrix_override(trackable, matrix, dt)) return;
   s_setupCamera(trackable, edx, matrix, dt);
}

bool __fastcall hooked_check_first_person(uintptr_t trackable, void* edx, int player)
{
   const int answer = camera_first_person(trackable);
   if (answer >= 0) return answer != 0;
   return s_checkFirstPerson(trackable, edx, player);
}

bool __fastcall hooked_soldier_collision(uintptr_t entity, void* edx, const void* result, uintptr_t other,
                                         void* restrictor)
{
   const bool r = s_collisionCallback(entity, edx, result, other, restrictor);
   flight_note_contact(entity + kControllable, other);
   return r;
}

void __fastcall hooked_set_damage_dir(uintptr_t animator, void* edx, int dir)
{
   if (hit_reactions_blocked(animator, dir)) return;
   s_setDamageDir(animator, edx, dir);
}

// ---------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------

bool guard(const uint8_t* code, uintptr_t va, const char* what, const char* bytes, const char* mask)
{
   for (size_t i = 0; mask[i]; ++i)
      if (mask[i] == 'x' && code[i] != (uint8_t)bytes[i]) {
         install_log("[LuaCharacter] NOT installed: unexpected code at 0x%08X (%s)", (unsigned)va, what);
         return false;
      }
   return true;
}

} // namespace

bool installed()
{
   return s_installed;
}

} // namespace charext

using namespace charext;

void lua_character_install(uintptr_t base)
{
   if (g_build != GameBuild::Steam) {
      if (g_build != GameBuild::Unknown)
         install_log("[LuaCharacter] NOT installed: character functions are mapped on Steam only");
      return;
   }
   const GameAddrs* a = g_addr;
   if (!a->soldier_update || !a->soldier_anim_find || !a->pbl_hash_table_find || !a->collision_remove ||
       !a->collision_add_attached || !a->collision_add_soft || !a->collision_in_list || !a->damage_owner_ctor ||
       !a->damageable_instant_death || !a->char_array_base || !a->max_chars || !g_soldier) {
      install_log("[LuaCharacter] NOT installed: addresses missing for this build");
      return;
   }
   auto at = [&](uintptr_t va) { return static_cast<uint8_t*>(resolve(base, va)); };

   // PUSH EBP / MOV EBP,ESP / AND ESP,-16 / SUB ESP,0x1D8 / PUSH ESI / PUSH EDI / MOV EDI,ECX
   if (!guard(at(a->soldier_update), a->soldier_update, "EntitySoldier::Update",
              "\x55\x8B\xEC\x83\xE4\xF0\x81\xEC\xD8\x01\x00\x00\x56\x57\x8B\xF9", "xxxxxxxxxxxxxxxx") ||
       // PUSH ESI / MOV ESI,[count] / XOR EAX,EAX / TEST ESI,ESI / JLE / MOV EDX,table / CMP [EDX],ECX
       !guard(at(a->soldier_anim_find), a->soldier_anim_find, "SoldierAnimationBank::FindAnimation",
              "\x56\x8B\x35\x00\x00\x00\x00\x33\xC0\x85\xF6\x7E\x11\xBA\x00\x00\x00\x00\x39\x0A",
              "xxx????xxxxxxx????xx") ||
       // PUSH EBP / MOV EBP,ESP / MOV EDX,[EBP+0xC] / SAR EDX,1
       !guard(at(a->pbl_hash_table_find), a->pbl_hash_table_find, "RedPose lookup", "\x55\x8B\xEC\x8B\x55\x0C\xD1\xFA",
              "xxxxxxxx") ||
       // JMP rel32 thunks
       !guard(at(a->collision_remove), a->collision_remove, "RemoveFromCollisionManager", "\xE9", "x") ||
       !guard(at(a->collision_add_attached), a->collision_add_attached, "AddAttachedToCollisionManager", "\xE9", "x") ||
       !guard(at(a->collision_add_soft), a->collision_add_soft, "AddSoftToCollisionManager", "\xE9", "x") ||
       // PUSH EBP / MOV EBP,ESP / MOV EAX,[EBP+8] / MOV [ECX],EAX / MOV EAX,[EBP+0xC] / MOV [ECX+4],EAX
       !guard(at(a->damage_owner_ctor), a->damage_owner_ctor, "DamageOwner::DamageOwner",
              "\x55\x8B\xEC\x8B\x45\x08\x89\x01\x8B\x45\x0C\x89\x41\x04", "xxxxxxxxxxxxxx") ||
       // PUSH EBP / MOV EBP,ESP / PUSH EBX / PUSH ESI / MOV ESI,ECX / MOV EAX,[ESI+0xBC]
       !guard(at(a->damageable_instant_death), a->damageable_instant_death, "Damageable::InstantDeath",
              "\x55\x8B\xEC\x53\x56\x8B\xF1\x8B\x86\xBC\x00\x00\x00", "xxxxxxxxxxxxx"))
      return;

   s_findAnim     = reinterpret_cast<FindAnimFn>(at(a->soldier_anim_find));
   s_poseFind     = reinterpret_cast<PoseFindFn>(at(a->pbl_hash_table_find));
   s_collRemove   = reinterpret_cast<VoidThisFn>(at(a->collision_remove));
   s_collAttached = reinterpret_cast<VoidThisFn>(at(a->collision_add_attached));
   s_collSoft     = reinterpret_cast<VoidThisFn>(at(a->collision_add_soft));
   s_collInList   = reinterpret_cast<BoolThisFn>(at(a->collision_in_list));
   s_damageOwner  = reinterpret_cast<DamageOwnerFn>(at(a->damage_owner_ctor));
   s_instantDeath = reinterpret_cast<InstantDeathFn>(at(a->damageable_instant_death));
   s_update       = reinterpret_cast<UpdateFn>(at(a->soldier_update));
   // PUSH EBP / MOV EBP,ESP / PUSH ESI / MOV ESI,ECX / PUSH EDI / MOV EDI,[ESI]
   // (Trigger::Update; SetCharacterButton is left out without it)
   if (a->trigger_update && guard(at(a->trigger_update), a->trigger_update, "Trigger::Update",
                                  "\x55\x8B\xEC\x56\x8B\xF1\x57\x8B\x3E", "xxxxxxxxx"))
      s_triggerUpdate = (uintptr_t)at(a->trigger_update);
   // PUSH EBP / MOV EBP,ESP / PUSH [EBP+0xC] / MOV EDX,[EBP+8] / CALL   (Trackable::TrackDeath)
   // PUSH EBP / MOV EBP,ESP / PUSH ECX / PUSH ESI / MOV ESI,EDX / PUSH EDI / MOV EDI,ECX
   //                                                                    (Tracker::SetTrackable)
   // PUSH EBP / MOV EBP,ESP / AND ESP,-16 / MOV EAX,FS:[0]   (ExplosionClass::CreateExplosion)
   if (a->explosion_create && a->explosion_class_list &&
       guard(at(a->explosion_create), a->explosion_create, "ExplosionClass::CreateExplosion",
             "\x55\x8B\xEC\x83\xE4\xF0\x64\xA1\x00\x00\x00\x00", "xxxxxxxxxxxx")) {
      s_createExplosion = reinterpret_cast<CreateExplosionFn>(at(a->explosion_create));
      s_explosionList   = (uintptr_t)at(a->explosion_class_list);
   }
   if (a->trackable_track_death && a->tracker_set_trackable &&
       guard(at(a->trackable_track_death), a->trackable_track_death, "Trackable::TrackDeath",
             "\x55\x8B\xEC\xFF\x75\x0C\x8B\x55\x08\xE8", "xxxxxxxxxx") &&
       guard(at(a->tracker_set_trackable), a->tracker_set_trackable, "Tracker::SetTrackable",
             "\x55\x8B\xEC\x51\x56\x8B\xF2\x57\x8B\xF9", "xxxxxxxxxx")) {
      s_trackDeath   = reinterpret_cast<TrackDeathFn>(at(a->trackable_track_death));
      s_setTrackable = reinterpret_cast<SetTrackableFn>(at(a->tracker_set_trackable));
   }
   // PUSH EBP / MOV EBP,ESP / AND ESP,-16 / SUB ESP,0xB8 / PUSH ESI / MOV ESI,ECX
   //                                         (EntitySoldier::SetupCameraTrackMatrix)
   // PUSH EBP / MOV EBP,ESP / PUSH ESI / MOV ESI,ECX / PUSH EDI / MOV EAX,[ESI] / CALL [EAX+0x24]
   //                                         (Trackable::CheckFirstPerson)
   // PUSH EBP / MOV EBP,ESP / AND ESP,-16 / SUB ESP,0x168 / PUSH ESI / PUSH EDI / MOV EDI,[EBP+0xC]
   // / MOV ESI,ECX                           (CameraTrackSetting::SetupCameraTrackMatrix)
   if (s_trackDeath && a->soldier_setup_camera_track && a->trackable_check_first_person &&
       a->camera_track_setting_setup &&
       guard(at(a->soldier_setup_camera_track), a->soldier_setup_camera_track, "EntitySoldier::SetupCameraTrackMatrix",
             "\x55\x8B\xEC\x83\xE4\xF0\x81\xEC\xB8\x00\x00\x00\x56\x8B\xF1", "xxxxxxxxxxxxxxx") &&
       guard(at(a->trackable_check_first_person), a->trackable_check_first_person, "Trackable::CheckFirstPerson",
             "\x55\x8B\xEC\x56\x8B\xF1\x57\x8B\x06\xFF\x50\x24", "xxxxxxxxxxxx") &&
       guard(at(a->camera_track_setting_setup), a->camera_track_setting_setup,
             "CameraTrackSetting::SetupCameraTrackMatrix",
             "\x55\x8B\xEC\x83\xE4\xF0\x81\xEC\x68\x01\x00\x00\x56\x57\x8B\x7D\x0C\x8B\xF1",
             "xxxxxxxxxxxxxxxxxxx")) {
      s_setupCamera      = reinterpret_cast<SetupCameraFn>(at(a->soldier_setup_camera_track));
      s_checkFirstPerson = reinterpret_cast<CheckFirstPersonFn>(at(a->trackable_check_first_person));
      s_trackSetup       = (uintptr_t)at(a->camera_track_setting_setup);
   }

   // PUSH EBP / MOV EBP,ESP / CMP [sInstance],0 / JE / MOV EAX,[EBP+0x10] / MOVAPS XMM2,XMM1
   //                                               (CollisionManager::GetObjectsInRange)
   if (a->collision_objects_in_range &&
       guard(at(a->collision_objects_in_range), a->collision_objects_in_range, "CollisionManager::GetObjectsInRange",
             "\x55\x8B\xEC\x83\x3D\x00\x00\x00\x00\x00\x74\x22\x8B\x45\x10\x0F\x28\xD1", "xxxxx????xxxxxxxxx"))
      s_objectsInRange = (uintptr_t)at(a->collision_objects_in_range);
   // PUSH EBP / MOV EBP,ESP / PUSH ECX / PUSH ESI / MOV ESI,ECX / PUSH imm32 / PUSH 0 / PUSH -1
   //                                               (Damageable::ApplyDamage(desc, flags))
   if (a->damageable_apply_damage_desc &&
       guard(at(a->damageable_apply_damage_desc), a->damageable_apply_damage_desc, "Damageable::ApplyDamage",
             "\x55\x8B\xEC\x51\x56\x8B\xF1\x68\x00\x00\x00\x00\x6A\x00\x6A\xFF", "xxxxxxxx????xxxx"))
      s_applyDamage = reinterpret_cast<ApplyDamageFn>(at(a->damageable_apply_damage_desc));
   // PUSH 9 / CALL SetState (EntitySoldier::Fly), and
   // PUSH EBP / MOV EBP,ESP / AND ESP,-16 / SUB ESP,0x108 / PUSH ESI / MOV ESI,[EBP+0xC] / PUSH EDI
   // / MOV EDI,ECX (EntitySoldier::CollisionCallback)
   if (a->soldier_fly && a->soldier_collision_callback &&
       guard(at(a->soldier_fly), a->soldier_fly, "EntitySoldier::Fly", "\x6A\x09\xE8", "xxx") &&
       guard(at(a->soldier_collision_callback), a->soldier_collision_callback, "EntitySoldier::CollisionCallback",
             "\x55\x8B\xEC\x83\xE4\xF0\x81\xEC\x08\x01\x00\x00\x56\x8B\x75\x0C\x57\x8B\xF9",
             "xxxxxxxxxxxxxxxxxxx")) {
      s_fly               = reinterpret_cast<FlyFn>(at(a->soldier_fly));
      s_collisionCallback = reinterpret_cast<CollisionCallbackFn>(at(a->soldier_collision_callback));
   }

   // PUSH EBP / MOV EBP,ESP / PUSH ESI / MOV ESI,[EBP+8] / PUSH EDI / MOV EDI,ECX /
   // MOV [EDI+0x8C],ESI   (SoldierAnimator::SetDamageDir)
   if (a->soldier_animator_set_damage_dir &&
       guard(at(a->soldier_animator_set_damage_dir), a->soldier_animator_set_damage_dir,
             "SoldierAnimator::SetDamageDir",
             "\x55\x8B\xEC\x56\x8B\x75\x08\x57\x8B\xF9\x89\xB7\x8C\x00\x00\x00", "xxxxxxxxxxxxxxxx"))
      s_setDamageDir = reinterpret_cast<SetDamageDirFn>(at(a->soldier_animator_set_damage_dir));

   DetourTransactionBegin();
   DetourUpdateThread(GetCurrentThread());
   LONG r = DetourAttach(&(PVOID&)s_update, hooked_soldier_update);
   if (r == NO_ERROR && s_collisionCallback) r = DetourAttach(&(PVOID&)s_collisionCallback, hooked_soldier_collision);
   if (r == NO_ERROR && s_setDamageDir) r = DetourAttach(&(PVOID&)s_setDamageDir, hooked_set_damage_dir);
   if (r == NO_ERROR && s_setupCamera) r = DetourAttach(&(PVOID&)s_setupCamera, hooked_setup_camera);
   if (r == NO_ERROR && s_checkFirstPerson) r = DetourAttach(&(PVOID&)s_checkFirstPerson, hooked_check_first_person);
   if (r != NO_ERROR || DetourTransactionCommit() != NO_ERROR) {
      if (r != NO_ERROR) DetourTransactionAbort();
      s_update            = nullptr;
      s_collisionCallback = nullptr;
      s_fly               = nullptr;
      s_setDamageDir      = nullptr;
      s_setupCamera       = nullptr;
      s_checkFirstPerson  = nullptr;
      s_trackSetup        = 0;
      install_log("[LuaCharacter] NOT installed: detouring failed (%ld)", (long)r);
      return;
   }
   s_installed    = true;
   s_cameraHooked = s_setupCamera && s_checkFirstPerson;
   install_log("[LuaCharacter] installed (EntitySoldier::Update 0x%08X)", (unsigned)a->soldier_update);
}

void lua_character_uninstall()
{
   if (!s_installed) return;
   DetourTransactionBegin();
   DetourUpdateThread(GetCurrentThread());
   DetourDetach(&(PVOID&)s_update, hooked_soldier_update);
   if (s_collisionCallback) DetourDetach(&(PVOID&)s_collisionCallback, hooked_soldier_collision);
   if (s_setDamageDir) DetourDetach(&(PVOID&)s_setDamageDir, hooked_set_damage_dir);
   if (s_setupCamera) DetourDetach(&(PVOID&)s_setupCamera, hooked_setup_camera);
   if (s_checkFirstPerson) DetourDetach(&(PVOID&)s_checkFirstPerson, hooked_check_first_person);
   DetourTransactionCommit();
   s_installed    = false;
   s_cameraHooked = false;
   lua_character_reset();
}

bool lua_character_available()
{
   return s_installed;
}

bool lua_flight_available()
{
   return flight_available();
}

void lua_character_reset()
{
   attach_reset();
   camera_reset();
   controls_reset();
   damage_reset();
   flight_reset();
   hit_reactions_reset();
}

void lua_character_register(lua_State* L)
{
   if (!s_installed) return;
   attach_register(L);
   camera_register(L);
   controls_register(L);
   damage_register(L);
   energy_register(L);
   flight_register(L);
   hit_reactions_register(L);
   queries_register(L);
}
