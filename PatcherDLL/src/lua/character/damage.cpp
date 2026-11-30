#include "pch.h"
#include "character_internal.hpp"
#include "core/entity_layout.hpp"
#include "core/pbl_hash.hpp"
#include "game/Battlefront2/Source/Character.h"

#include <cstring>
#include <vector>

// =============================================================================
// Kills, damage, pushes and explosions.
//
//   KillCharacter(victim [, killer [, hide]]) -> true, or nil
//     Kills through Damageable::InstantDeath, credited to the killer; a held victim is
//     let go first (CharacterDetached, reason "killed"). With hide the body leaves the
//     scene at once, as a gib death leaves it.
//   DamageObject(object, amount [, owner]) damages it through Damageable::ApplyDamage
//     (Steam 0x004895E0), credited to the owner character: kills count for them.
//   PushObject(object, vx, vy, vz) adds a velocity to a soldier the way an explosion's
//     push does (ApplyPush); the soldier picks fly or tumble from the result.
//   CreateExplosion(class, x, y, z [, owner]) sets off a loaded explosion class (an
//     explosion ODF the level loaded) at a point, credited to the owner character
//     (ExplosionClass::CreateExplosion, Steam 0x0051DC10).
//
// Objects are the same light userdata GameObjects stock functions take.
// =============================================================================

namespace charext {
namespace {

// DamageDesc: DamageOwner (0x1C), mBaseValue, mHealthScale[8], mShieldScale.
constexpr size_t kDamageDescBytes = 0x44;

// ---------------------------------------------------------------------------
// Hidden bodies (KillCharacter's hide)
// ---------------------------------------------------------------------------

// SetPilotInfo with bAnimate = false takes the soldier out of the scene and the
// collision manager without touching its state: the way a closed cockpit hides its
// pilot. The engine's own gib death leaves a dead soldier out of the scene the same
// way, and nothing adds it back before it is deleted.
void hide_body(uintptr_t unit)
{
   const uintptr_t geometry = unit - kControllable + kGeometry;
   float matrix[16];
   std::memcpy(matrix, vslot<PtrThisFn>(geometry, kSlotGetMatrix)(geometry, nullptr), sizeof(matrix));
   static const float kZero[3] = {0.0f, 0.0f, 0.0f};
   vslot<PilotInfoFn>(unit, kSlotSetPilotInfo)(unit, nullptr, matrix, kZero, -1, 0, -1.0f, -1.0f, -1.0f, 0.0f);
}

bool hide_guarded(uintptr_t unit)
{
   __try {
      hide_body(unit);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// InstantDeath only zeroes the health: the death itself happens in the victim's next
// update. A killed-and-hidden victim is hidden at once and again after that update,
// in case the death path touched it.
struct HiddenBody {
   uintptr_t unit;
   int       updatesLeft;
};
std::vector<HiddenBody> s_hidden;

void check_hidden(uintptr_t unit)
{
   for (size_t i = 0; i < s_hidden.size(); ++i) {
      if (s_hidden[i].unit != unit) continue;
      const bool dead = is_dead_guarded(unit);
      if (dead) hide_guarded(unit);
      if (dead || --s_hidden[i].updatesLeft <= 0) s_hidden.erase(s_hidden.begin() + (ptrdiff_t)i);
      return;
   }
}

bool kill_guarded(int victimIndex, int killerIndex)
{
   __try {
      const uintptr_t victim = unit_of(victimIndex);
      if (!victim || soldier_state(victim) == kStateDead) return false;

      alignas(4) uint8_t owner[0x1C] = {};   // DamageOwner, 7 dwords (InstantDeath copies them)
      const uintptr_t killer = killerIndex >= 0 ? unit_of(killerIndex) : 0;
      if (killer) {
         const uintptr_t slot = character_slot(killerIndex);
         s_damageOwner(owner, nullptr, (void*)slot, (void*)(killer - kControllable),
                       *(int*)(slot + layout::Character::kTeam), *(void**)(killer + g_soldier->classPtr), nullptr,
                       1.0f);
      }
      s_instantDeath(victim - kControllable + kDamageable, nullptr, owner, 0);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// KillCharacter(victim [, killer [, hide]]) -> true, or nil
int lua_KillCharacter(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const int  victimIndex = arg_index(L, 1);
   const int  killerIndex = arg_index(L, 2);
   const bool hide        = g_lua.gettop(L) >= 3 && g_lua.toboolean(L, 3);
   const uintptr_t victim = unit_of(victimIndex);
   attach_release_killed(victim);
   if (!kill_guarded(victimIndex, killerIndex)) { g_lua.pushnil(L); return 1; }
   if (hide && hide_guarded(victim)) s_hidden.push_back(HiddenBody{victim, 4});
   g_lua.pushboolean(L, 1);
   return 1;
}

// ---------------------------------------------------------------------------
// Damage and pushes
// ---------------------------------------------------------------------------

bool damage_guarded(uintptr_t object, float amount, int ownerIndex)
{
   __try {
      alignas(4) uint8_t desc[kDamageDescBytes] = {};
      make_owner(desc, ownerIndex);
      float* value = (float*)(desc + 0x1C);
      value[0] = amount;
      for (int k = 1; k <= 9; ++k) value[k] = 1.0f;   // every health type and shields at full
      s_applyDamage(object + kDamageable, nullptr, desc, 0xFFFFFFFFu);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// DamageObject(object, amount [, owner]) -> true, or nil
int lua_DamageObject(lua_State* L)
{
   if (!installed() || !s_applyDamage) { g_lua.pushnil(L); return 1; }
   const uintptr_t object = arg_object(L, 1);
   if (!object || !g_lua.isnumber(L, 2) || !damage_guarded(object, arg_float(L, 2), arg_index(L, 3))) {
      g_lua.pushnil(L);
      return 1;
   }
   g_lua.pushboolean(L, 1);
   return 1;
}

// PushObject(object, vx, vy, vz) -> true, or nil
int lua_PushObject(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const uintptr_t object = arg_object(L, 1);
   const float v[3] = {arg_float(L, 2), arg_float(L, 3), arg_float(L, 4)};
   if (!object || !push_guarded(object, v, false)) { g_lua.pushnil(L); return 1; }
   g_lua.pushboolean(L, 1);
   return 1;
}

// ---------------------------------------------------------------------------
// Explosions
// ---------------------------------------------------------------------------

void* find_explosion_class(uint32_t hash)
{
   __try {
      for (uintptr_t node = *(uintptr_t*)s_explosionList; node; node = *(uintptr_t*)(node + 4)) {
         const uintptr_t cls = *(uintptr_t*)(node + 0xC);
         if (!cls) break;
         if (*(uint32_t*)(cls + 0x18) == hash) return (void*)cls;
      }
   } __except (EXCEPTION_EXECUTE_HANDLER) {
   }
   return nullptr;
}

bool explode_guarded(void* cls, const float* pos, int ownerIndex)
{
   __try {
      alignas(4) uint8_t owner[0x1C] = {};   // DamageOwner
      make_owner(owner, ownerIndex);
      s_createExplosion(cls, nullptr, pos, owner, false, 0);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// CreateExplosion(class, x, y, z [, owner]) -> true, or nil
int lua_CreateExplosion(lua_State* L)
{
   if (!installed() || !s_createExplosion) { g_lua.pushnil(L); return 1; }
   const char* name = g_lua.tolstring(L, 1, nullptr);
   if (!name || !*name || !g_lua.isnumber(L, 2) || !g_lua.isnumber(L, 3) || !g_lua.isnumber(L, 4)) {
      g_lua.pushnil(L);
      return 1;
   }
   const float pos[3]   = {arg_float(L, 2), arg_float(L, 3), arg_float(L, 4)};
   const int   ownerIdx = arg_index(L, 5);
   void* cls = find_explosion_class(pbl_hash(name));
   if (!cls || !explode_guarded(cls, pos, ownerIdx)) { g_lua.pushnil(L); return 1; }
   g_lua.pushboolean(L, 1);
   return 1;
}

} // namespace

void damage_tick(uintptr_t unit)
{
   if (!s_hidden.empty()) check_hidden(unit);
}

void damage_reset()
{
   s_hidden.clear();
}

void damage_register(lua_State* L)
{
   lua_register_func(L, "KillCharacter", lua_KillCharacter);
   lua_register_func(L, "PushObject",    lua_PushObject);
   if (s_applyDamage) lua_register_func(L, "DamageObject", lua_DamageObject);
   if (s_createExplosion) lua_register_func(L, "CreateExplosion", lua_CreateExplosion);
}

} // namespace charext
