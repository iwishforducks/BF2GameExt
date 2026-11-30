#include "pch.h"
#include "character_internal.hpp"
#include "core/entity_layout.hpp"
#include "core/game_addrs.hpp"
#include "core/game_build.hpp"
#include "core/resolve.hpp"
#include "game/Battlefront2/Source/Character.h"

#include <cmath>
#include <cstring>

// Helpers the character modules share: character slots and units, and Lua arguments.

namespace charext {

// ---------------------------------------------------------------------------
// Characters
// ---------------------------------------------------------------------------

uintptr_t character_slot(int index)
{
   if (!g_addr->char_array_base || !g_addr->max_chars || index < 0) return 0;
   const uintptr_t base  = *(uintptr_t*)resolve(g_addr->char_array_base);
   const int       count = *(int*)resolve(g_addr->max_chars);
   if (!base || index >= count) return 0;
   return base + (uintptr_t)index * layout::Character::kSize;
}

uintptr_t unit_of(int index)
{
   const uintptr_t slot = character_slot(index);
   return slot ? *(uintptr_t*)(slot + layout::Character::kUnit) : 0;
}

int index_of(uintptr_t unit)
{
   if (!unit || !g_addr->char_array_base || !g_addr->max_chars) return -1;
   const uintptr_t base  = *(uintptr_t*)resolve(g_addr->char_array_base);
   const int       count = *(int*)resolve(g_addr->max_chars);
   if (!base) return -1;
   for (int i = 0; i < count; ++i)
      if (*(uintptr_t*)(base + (uintptr_t)i * layout::Character::kSize + layout::Character::kUnit) == unit) return i;
   return -1;
}

int soldier_state(uintptr_t unit)
{
   return *(int*)(unit + g_soldier->mState);
}

bool is_dead_guarded(uintptr_t unit)
{
   __try {
      return soldier_state(unit) == kStateDead;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// A DamageOwner for a character, or the engine's empty one (DamageOwner(0, 0, 0, 0, 0,
// 1.0f), as the soldier's CollisionCallback builds it): an all-zero one would carry a
// 0 damage multiplier.
void make_owner(void* owner, int ownerIndex)
{
   const uintptr_t unit = ownerIndex >= 0 ? unit_of(ownerIndex) : 0;
   if (!unit) {
      s_damageOwner(owner, nullptr, nullptr, nullptr, 0, nullptr, nullptr, 1.0f);
      return;
   }
   const uintptr_t slot = character_slot(ownerIndex);
   s_damageOwner(owner, nullptr, (void*)slot, (void*)(unit - kControllable), *(int*)(slot + layout::Character::kTeam),
                 *(void**)(unit + g_soldier->classPtr), nullptr, 1.0f);
}

// The unit's origin (its feet).
void unit_position(uintptr_t unit, float* out)
{
   const uintptr_t geometry = unit - kControllable + kGeometry;
   const float* m = (const float*)vslot<PtrThisFn>(geometry, kSlotGetMatrix)(geometry, nullptr);
   out[0] = m[12];
   out[1] = m[13];
   out[2] = m[14];
}

// The holder's axes (row-major: rows 0-2 are its x/y/z in world space).
bool holder_axes(uintptr_t holder, float* out)
{
   __try {
      const uintptr_t geometry = holder - kControllable + kGeometry;
      std::memcpy(out, vslot<PtrThisFn>(geometry, kSlotGetMatrix)(geometry, nullptr), sizeof(float) * 16);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// ApplyPush(dir, speed, set): set replaces the velocity, else it is added the way an
// explosion's push is. The soldier picks its own state from the result (FLY above 3 m/s
// off the ground, TUMBLE when fast); units with Acklay data, and non-soldiers, ignore it.
bool push_guarded(uintptr_t object, const float* v, bool set)
{
   __try {
      const float speed = length3(v);
      if (speed < 0.001f) return true;
      const float dir[3] = {v[0] / speed, v[1] / speed, v[2] / speed};
      vslot<PushFn>(object, kSlotApplyPush)(object, nullptr, dir, speed, set);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

float length3(const float* v)
{
   return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

// ---------------------------------------------------------------------------
// Lua arguments
// ---------------------------------------------------------------------------

int arg_index(lua_State* L, int n)
{
   return g_lua.isnumber(L, n) ? g_lua.tointeger(L, n) : -1;
}

float arg_float(lua_State* L, int n)
{
   return g_lua.isnumber(L, n) ? g_lua.tonumber(L, n) : 0.0f;
}

uintptr_t arg_object(lua_State* L, int n)
{
   return (uintptr_t)g_lua.touserdata(L, n);
}

int push_index_or_nil(lua_State* L, int index)
{
   if (index >= 0) g_lua.pushnumber(L, (float)index);
   else g_lua.pushnil(L);
   return 1;
}

} // namespace charext
