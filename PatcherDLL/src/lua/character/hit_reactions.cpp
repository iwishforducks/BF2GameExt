#include "pch.h"
#include "character_internal.hpp"
#include "core/entity_layout.hpp"

#include <vector>

// =============================================================================
// Hit reactions.
//
//   SetCharacterHitReactions(charIndex, enabled) -> true, or nil
//
// Turns the unit's hit flinch (the 1 s upper-body overlay SoldierAnimator::SetDamageDir
// starts on every hit, Steam 0x00643470) off or back on. Damage, the HUD's hit marker
// and the death animation's direction are untouched. Kept per unit, so it ends with the
// unit's life.
// =============================================================================

namespace charext {
namespace {

// SoldierAnimator::m_eLastHitDir (the death animation's direction).
constexpr uint32_t kAnimLastHitDir = 0x8C;

// Units whose hit flinch is off. Kept by unit, not character, and dropped once the unit
// dies or the character moves on, so the next life flinches again.
struct NoFlinch {
   uintptr_t unit;
   int       charIndex;
};
std::vector<NoFlinch> s_noFlinch;

int find_no_flinch(uintptr_t unit)
{
   for (size_t i = 0; i < s_noFlinch.size(); ++i)
      if (s_noFlinch[i].unit == unit) return (int)i;
   return -1;
}

bool flinch_blocked(uintptr_t animator)
{
   for (const NoFlinch& n : s_noFlinch) {
      __try {
         if (*(uintptr_t*)(n.unit + g_soldier->animator) == animator) return true;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
      }
   }
   return false;
}

void check_no_flinch(uintptr_t unit)
{
   const int i = find_no_flinch(unit);
   if (i < 0) return;
   const NoFlinch n = s_noFlinch[(size_t)i];
   if (unit_of(n.charIndex) != unit || is_dead_guarded(unit)) s_noFlinch.erase(s_noFlinch.begin() + i);
}

bool hit_reactions_available()
{
   return installed() && s_setDamageDir;
}

// SetCharacterHitReactions(charIndex, enabled) -> true, or nil
int lua_SetCharacterHitReactions(lua_State* L)
{
   if (!hit_reactions_available()) { g_lua.pushnil(L); return 1; }
   const int       charIndex = arg_index(L, 1);
   const uintptr_t unit      = unit_of(charIndex);
   if (!unit || g_lua.gettop(L) < 2) { g_lua.pushnil(L); return 1; }
   const bool enabled = g_lua.toboolean(L, 2) != 0;
   const int  i       = find_no_flinch(unit);
   if (enabled) {
      if (i >= 0) s_noFlinch.erase(s_noFlinch.begin() + i);
   } else {
      if (is_dead_guarded(unit)) { g_lua.pushnil(L); return 1; }
      if (i < 0) s_noFlinch.push_back(NoFlinch{unit, charIndex});
   }
   g_lua.pushboolean(L, 1);
   return 1;
}

} // namespace

void hit_reactions_tick(uintptr_t unit)
{
   if (!s_noFlinch.empty()) check_no_flinch(unit);
}

// The hit direction is still recorded (the death animation reads it); only the flinch
// overlay is skipped.
bool hit_reactions_blocked(uintptr_t animator, int dir)
{
   if (s_noFlinch.empty() || !flinch_blocked(animator)) return false;
   *(int*)(animator + kAnimLastHitDir) = dir;
   return true;
}

void hit_reactions_reset()
{
   s_noFlinch.clear();
}

void hit_reactions_register(lua_State* L)
{
   if (hit_reactions_available()) lua_register_func(L, "SetCharacterHitReactions", lua_SetCharacterHitReactions);
}

} // namespace charext
