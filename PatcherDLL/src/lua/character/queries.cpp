#include "pch.h"
#include "character_internal.hpp"

#include <cstring>

// =============================================================================
// Queries.
//
//   GetObjectCharacter(object)      -> the character whose unit that object is, or nil
//   GetCharacterStance(charIndex)   -> "stand", "sprint", ... (the soldier state)
//   GetCharacterFacing(charIndex)   -> x, y, z of the unit's forward axis
//   GetCharacterPosition(charIndex) -> x, y, z of the unit's origin, i.e. its feet
//                                      (stock GetWorldPosition gives the collision centre)
//   GetCharacterAim(charIndex)      -> x, y, z, the direction the unit aims (Controllable
//                                      mEyeDir), up and down included
//   GetObjectsInRange(x, y, z, radius [, max]) -> { object, ... }: soldiers, vehicles,
//     buildings and props whose collision reaches into the sphere
//     (CollisionManager::GetObjectsInRange, Steam 0x0045E210, as explosions query)
//
// Objects are the same light userdata GameObjects stock functions take.
// =============================================================================

namespace charext {
namespace {

// Controllable::mEyeDir, the aim direction (aim assist reads it there too).
constexpr uint32_t kAimDir = 0xE8;
// Collision types for GetObjectsInRange: soft (soldiers), rigid (vehicles), static
// (buildings, props) and attached.
constexpr int kRangeFilter = 0x02 | 0x08 | 0x10 | 0x20;

const char* const kStances[] = {
   "stand", "crouch", "prone", "sprint", "jump", "roll", "jet_jump", "jet_hover", "fall", "fly",
   "tumble", "bounce", "fly_recover", "tumble_recover", "choke", "dead", "hero_flee", "pilot",
   "passenger", "slide",
};

int stance_guarded(uintptr_t unit)
{
   __try {
      return soldier_state(unit);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return -1;
   }
}

bool aim_guarded(uintptr_t unit, float* out)
{
   __try {
      std::memcpy(out, (const void*)(unit + kAimDir), sizeof(float) * 3);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// CollisionManager::GetObjectsInRange in its own convention (see game_addrs.hpp).
int objects_in_range(const float* centre, float radius, uintptr_t* results, int max)
{
   const uintptr_t fn     = s_objectsInRange;
   const int       filter = kRangeFilter;
   int count = 0;
   __asm {
      push  filter
      push  0
      push  max
      movss xmm1, radius
      mov   edx, results
      mov   ecx, centre
      call  fn
      add   esp, 12
      mov   count, eax
   }
   return count;
}

int range_guarded(const float* centre, float radius, uintptr_t* out, int max)
{
   __try {
      return objects_in_range(centre, radius, out, max);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return 0;
   }
}

// GetObjectCharacter(object) -> the character whose unit that object is, or nil
int lua_GetObjectCharacter(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const uintptr_t object = (uintptr_t)g_lua.touserdata(L, 1);
   return push_index_or_nil(L, object ? index_of(object + kControllable) : -1);
}

// GetCharacterStance(charIndex) -> "stand", "sprint", ... or nil
int lua_GetCharacterStance(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const uintptr_t unit = unit_of(arg_index(L, 1));
   const int state = unit ? stance_guarded(unit) : -1;
   if (state < 0 || state >= (int)(sizeof(kStances) / sizeof(kStances[0]))) { g_lua.pushnil(L); return 1; }
   g_lua.pushlstring(L, kStances[state], std::strlen(kStances[state]));
   return 1;
}

// GetCharacterFacing(charIndex) -> x, y, z of the unit's forward axis, or nil
int lua_GetCharacterFacing(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const uintptr_t unit = unit_of(arg_index(L, 1));
   float m[16];
   if (!unit || !holder_axes(unit, m)) { g_lua.pushnil(L); return 1; }
   g_lua.pushnumber(L, m[8]);
   g_lua.pushnumber(L, m[9]);
   g_lua.pushnumber(L, m[10]);
   return 3;
}

// GetCharacterPosition(charIndex) -> x, y, z of the unit's origin (its feet), or nil
int lua_GetCharacterPosition(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const uintptr_t unit = unit_of(arg_index(L, 1));
   float m[16];
   if (!unit || !holder_axes(unit, m)) { g_lua.pushnil(L); return 1; }
   g_lua.pushnumber(L, m[12]);
   g_lua.pushnumber(L, m[13]);
   g_lua.pushnumber(L, m[14]);
   return 3;
}

// GetCharacterAim(charIndex) -> x, y, z of where the unit is aiming, or nil
int lua_GetCharacterAim(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const uintptr_t unit = unit_of(arg_index(L, 1));
   float d[3];
   if (!unit || !aim_guarded(unit, d)) { g_lua.pushnil(L); return 1; }
   const float len = length3(d);
   if (len < 0.0001f) { g_lua.pushnil(L); return 1; }
   g_lua.pushnumber(L, d[0] / len);
   g_lua.pushnumber(L, d[1] / len);
   g_lua.pushnumber(L, d[2] / len);
   return 3;
}

// GetObjectsInRange(x, y, z, radius [, max]) -> { object, ... }, or nil
int lua_GetObjectsInRange(lua_State* L)
{
   if (!installed() || !s_objectsInRange) { g_lua.pushnil(L); return 1; }
   if (!g_lua.isnumber(L, 1) || !g_lua.isnumber(L, 2) || !g_lua.isnumber(L, 3) || !g_lua.isnumber(L, 4)) {
      g_lua.pushnil(L);
      return 1;
   }
   const float centre[3] = {arg_float(L, 1), arg_float(L, 2), arg_float(L, 3)};
   const float radius    = arg_float(L, 4);
   int max = g_lua.isnumber(L, 5) ? g_lua.tointeger(L, 5) : 32;
   if (max < 1) max = 1;
   if (max > 128) max = 128;
   uintptr_t found[128] = {};
   const int count = radius > 0.0f ? range_guarded(centre, radius, found, max) : 0;
   g_lua.newtable(L);
   for (int i = 0; i < count && i < max; ++i) {
      g_lua.pushnumber(L, (float)(i + 1));
      g_lua.pushlightuserdata(L, (void*)found[i]);
      g_lua.settable(L, -3);
   }
   return 1;
}

} // namespace

void queries_register(lua_State* L)
{
   lua_register_func(L, "GetObjectCharacter",   lua_GetObjectCharacter);
   lua_register_func(L, "GetCharacterStance",   lua_GetCharacterStance);
   lua_register_func(L, "GetCharacterFacing",   lua_GetCharacterFacing);
   lua_register_func(L, "GetCharacterPosition", lua_GetCharacterPosition);
   lua_register_func(L, "GetCharacterAim",      lua_GetCharacterAim);
   if (s_objectsInRange) lua_register_func(L, "GetObjectsInRange", lua_GetObjectsInRange);
}

} // namespace charext
