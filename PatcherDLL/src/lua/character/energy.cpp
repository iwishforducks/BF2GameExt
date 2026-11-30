#include "pch.h"
#include "character_internal.hpp"
#include "core/entity_layout.hpp"
#include "core/game_addrs.hpp"
#include "core/game_build.hpp"

// =============================================================================
// Energy: the stamina bar sprinting, jumping, rolling and combo EnergyCosts use, sized
// by the ODF's EnergyBar.
//
//   GetCharacterEnergy(charIndex)          -> energy, max, exhausted
//   SetCharacterEnergy(charIndex, value)   -> the new energy
//   AddCharacterEnergy(charIndex, amount)  -> the new energy
//
// Both writes go through the engine's own rules (EnergyBar::SetEnergy, Steam
// 0x00491650): below zero the bar runs dry, stopping at the class minimum; refilled to
// EnergyMinSprint it recovers; it never goes over EnergyBar. Release builds only
// (SoldierLayout::energyBar).
// =============================================================================

namespace charext {
namespace {

// EnergyBar / EnergyBarClass (EnergyBar.h).
struct EnergyBarClassView {
   float max;
   float min;        // how far below zero a cost can take the bar (<= 0)
   float overheat;   // the bar must refill to this after running dry (ODF EnergyMinSprint)
};
struct EnergyBarView {
   const EnergyBarClassView* cls;
   float                     energy;
   uint32_t                  flags;   // bit 0: overheated (ran dry; sprint and costs refused)
};

EnergyBarView* energy_bar_of(int charIndex)
{
   if (!g_soldier || !g_soldier->energyBar) return nullptr;
   const uintptr_t unit = unit_of(charIndex);
   if (!unit) return nullptr;
   EnergyBarView* bar = (EnergyBarView*)(unit + g_soldier->energyBar);
   __try {
      if (!bar->cls || !(bar->cls->max >= 0.0f) || bar->cls->min > 0.0f) return nullptr;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return nullptr;
   }
   return bar;
}

// EnergyBar::SetEnergy (Steam 0x00491650), line for line: below zero the bar runs dry
// (overheat) and stops at the class minimum; at or over the overheat threshold it
// recovers and stops at the maximum; in between the overheat flag is left as it is.
void energy_set(EnergyBarView* bar, float value)
{
   bar->energy = value;
   if (0.0f > value) {
      bar->flags |= 1;
      if (bar->cls->min > value) bar->energy = bar->cls->min;
   } else if (value >= bar->cls->overheat) {
      bar->flags &= ~1u;
      if (value > bar->cls->max) bar->energy = bar->cls->max;
   }
}

int push_energy(lua_State* L, const EnergyBarView* bar)
{
   g_lua.pushnumber(L, bar->energy);
   return 1;
}

bool energy_available()
{
   return g_soldier && g_soldier->energyBar != 0 && g_addr->char_array_base && g_addr->max_chars;
}

// GetCharacterEnergy(charIndex) -> energy, max, exhausted ; or nil
int lua_GetCharacterEnergy(lua_State* L)
{
   EnergyBarView* bar = energy_bar_of(arg_index(L, 1));
   if (!bar) { g_lua.pushnil(L); return 1; }
   g_lua.pushnumber(L, bar->energy);
   g_lua.pushnumber(L, bar->cls->max);
   g_lua.pushboolean(L, (bar->flags & 1) ? 1 : 0);
   return 3;
}

// SetCharacterEnergy(charIndex, value) -> new energy, or nil
int lua_SetCharacterEnergy(lua_State* L)
{
   EnergyBarView* bar = energy_bar_of(arg_index(L, 1));
   if (!bar || !g_lua.isnumber(L, 2)) { g_lua.pushnil(L); return 1; }
   energy_set(bar, (float)g_lua.tonumber(L, 2));
   return push_energy(L, bar);
}

// AddCharacterEnergy(charIndex, amount) -> new energy, or nil
int lua_AddCharacterEnergy(lua_State* L)
{
   EnergyBarView* bar = energy_bar_of(arg_index(L, 1));
   if (!bar || !g_lua.isnumber(L, 2)) { g_lua.pushnil(L); return 1; }
   energy_set(bar, bar->energy + (float)g_lua.tonumber(L, 2));
   return push_energy(L, bar);
}

} // namespace

void energy_register(lua_State* L)
{
   if (!energy_available()) return;
   lua_register_func(L, "GetCharacterEnergy", lua_GetCharacterEnergy);
   lua_register_func(L, "SetCharacterEnergy", lua_SetCharacterEnergy);
   lua_register_func(L, "AddCharacterEnergy", lua_AddCharacterEnergy);
}

} // namespace charext
