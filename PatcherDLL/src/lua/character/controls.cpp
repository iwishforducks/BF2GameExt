#include "pch.h"
#include "character_internal.hpp"

#include <vector>

// =============================================================================
// Controls, for driving a unit from a script (an AI's special moves, say).
//
//   SetCharacterButton(charIndex, button, "press"|"hold"|"block"|"release" [, seconds])
//   SetCharacterCameraTrack(charIndex [, track])
//
// A button override is applied just before the soldier's own update, after the AI or
// player controller has written the frame's buttons, by stepping the engine's own
// Trigger::Update (Steam 0x0043A950: ECX = trigger, dt in XMM1, bool pushed, RET 4) on
// a copy of the trigger it keeps, so presses, holds and taps read as the engine's own.
//
// The camera track switches a player's camera to the engine's death camera (it stops
// and turns to follow the unit, as a TrackDeathOnAttach prop does: Trackable::TrackDeath,
// Steam 0x00658640) or back to the chase camera (Tracker::SetTrackable, 0x0065AAF0).
// =============================================================================

namespace charext {
namespace {

// ---------------------------------------------------------------------------
// Button overrides (SetCharacterButton)
// ---------------------------------------------------------------------------

// The Controllable's Triggers, one 32-bit bitfield each (WeaponMelee::GetButton at
// 0x0068B2C0 reads them off its owner at these offsets).
struct ButtonName {
   const char* name;
   uint32_t    offset;
};
const ButtonName kButtons[] = {
   {"Fire", 0x38}, {"FireSecondary", 0x3C}, {"Reload", 0x40},
   {"Jump", 0x44}, {"Crouch", 0x48},        {"Sprint", 0x4C},
};

enum class ButtonMode { Press, Hold, Block };

struct ButtonOverride {
   uintptr_t  unit;
   int        charIndex;
   uint32_t   offset;
   ButtonMode mode;
   float      timeLeft;
   uint32_t   state;     // the trigger as this override drives it
   bool       seeded;    // state holds a trigger (else it's taken from the controller's)
   int        updates;
};
std::vector<ButtonOverride> s_buttons;

// Trigger::Update(dt, down): ECX = trigger, dt in XMM1, down pushed, RET 4.
void trigger_update(uint32_t* trigger, float dt, bool down)
{
   const uintptr_t fn = s_triggerUpdate;
   const int pushed = down ? 1 : 0;
   __asm {
      movss xmm1, dt
      push  pushed
      mov   ecx, trigger
      call  fn
   }
}

// Runs before the soldier's own update, after the controllers (AI and players) have
// written their buttons for the frame (ControllerManager::Update comes before the
// entity threads in GameLoop). The override keeps its own copy of the trigger and
// steps that, so a held button stays held instead of the controller's write turning
// it into a new press every frame.
bool apply_one(ButtonOverride& o, float dt)
{
   uint32_t* trigger = (uint32_t*)(o.unit + o.offset);
   if (!o.seeded) {
      o.state  = *trigger;
      o.seeded = true;
   }
   *trigger = o.state;
   bool down = false;
   bool done = false;
   switch (o.mode) {
   case ButtonMode::Press: down = o.updates == 0; done = o.updates >= 1; break;
   case ButtonMode::Hold:  down = o.timeLeft > 0.0f; done = !down; break;
   case ButtonMode::Block: down = false; done = o.timeLeft <= 0.0f; break;
   }
   trigger_update(trigger, dt, down);
   o.state = *trigger;
   o.timeLeft -= dt;
   ++o.updates;
   return done;
}

bool apply_guarded(ButtonOverride& o, float dt)
{
   __try {
      return apply_one(o, dt);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return true;
   }
}

void apply_buttons(uintptr_t unit, float dt)
{
   for (size_t i = 0; i < s_buttons.size();) {
      ButtonOverride& o = s_buttons[i];
      if (o.unit != unit) {
         ++i;
         continue;
      }
      if (unit_of(o.charIndex) != unit || apply_guarded(o, dt)) s_buttons.erase(s_buttons.begin() + (ptrdiff_t)i);
      else ++i;
   }
}

bool input_available()
{
   return installed() && s_triggerUpdate;
}

// SetCharacterButton(charIndex, button, action [, seconds]) -> true, or nil
//   action "press" (one press), "hold" (down for seconds), "block" (up for seconds),
//   "release" (end this button's override now)
int lua_SetCharacterButton(lua_State* L)
{
   if (!input_available()) { g_lua.pushnil(L); return 1; }
   const int   charIndex = arg_index(L, 1);
   const char* button    = g_lua.tolstring(L, 2, nullptr);
   const char* action    = g_lua.tolstring(L, 3, nullptr);
   const float seconds   = g_lua.gettop(L) >= 4 && g_lua.isnumber(L, 4) ? arg_float(L, 4) : 0.5f;
   const uintptr_t unit  = unit_of(charIndex);
   if (!unit || !button || !action) { g_lua.pushnil(L); return 1; }

   uint32_t offset = 0;
   for (const ButtonName& b : kButtons)
      if (!_stricmp(button, b.name)) offset = b.offset;
   if (!offset) { g_lua.pushnil(L); return 1; }

   ButtonMode mode;
   if (!_stricmp(action, "press")) mode = ButtonMode::Press;
   else if (!_stricmp(action, "hold")) mode = ButtonMode::Hold;
   else if (!_stricmp(action, "block")) mode = ButtonMode::Block;
   else if (!_stricmp(action, "release")) mode = (ButtonMode)-1;
   else { g_lua.pushnil(L); return 1; }

   // One override per button: a new one replaces the old, carrying on from the
   // trigger the old one left, so hold -> press reads as a release and a new press.
   ButtonOverride o{};
   for (size_t i = 0; i < s_buttons.size(); ++i)
      if (s_buttons[i].unit == unit && s_buttons[i].offset == offset) {
         o.state   = s_buttons[i].state;
         o.seeded  = s_buttons[i].seeded;
         s_buttons.erase(s_buttons.begin() + (ptrdiff_t)i);
         break;
      }
   if (mode == (ButtonMode)-1) { g_lua.pushboolean(L, 1); return 1; }

   o.unit      = unit;
   o.charIndex = charIndex;
   o.offset    = offset;
   o.mode      = mode;
   o.timeLeft  = seconds;
   s_buttons.push_back(o);
   g_lua.pushboolean(L, 1);
   return 1;
}

// ---------------------------------------------------------------------------
// Camera (SetCharacterCameraTrack)
// ---------------------------------------------------------------------------

// The soldier's Trackable, Controllable-relative (EntityPropAnimated: LEA ECX,[soldier+0x258]
// = Controllable+0x18), and Character::mPlayerId (stock IsCharacterHuman reads +0x130).
constexpr uint32_t kTrackable      = 0x18;
constexpr uint32_t kCharPlayerId   = 0x130;

bool camera_guarded(int charIndex, bool track)
{
   __try {
      const uintptr_t slot = character_slot(charIndex);
      const uintptr_t unit = unit_of(charIndex);
      if (!slot || !unit) return false;
      const int player = *(int*)(slot + kCharPlayerId);
      if (player < 0) return false;
      // Track: the engine's death camera, which stays put and turns to follow the unit
      // (what TrackDeathOnAttach props do). Chase: the normal camera again.
      if (track) s_trackDeath(unit + kTrackable, nullptr, player, nullptr);
      else s_setTrackable(unit + kTrackable, player);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

bool camera_available()
{
   return installed() && s_trackDeath && s_setTrackable;
}

// SetCharacterCameraTrack(charIndex, track) -> true, or nil
int lua_SetCharacterCameraTrack(lua_State* L)
{
   if (!camera_available()) { g_lua.pushnil(L); return 1; }
   const int  charIndex = arg_index(L, 1);
   const bool track     = g_lua.gettop(L) < 2 || g_lua.toboolean(L, 2);
   if (!camera_guarded(charIndex, track)) { g_lua.pushnil(L); return 1; }
   g_lua.pushboolean(L, 1);
   return 1;
}

} // namespace

void controls_tick_before(uintptr_t unit, float dt)
{
   if (!s_buttons.empty()) apply_buttons(unit, dt);
}

void controls_reset()
{
   s_buttons.clear();
}

void controls_register(lua_State* L)
{
   if (input_available()) lua_register_func(L, "SetCharacterButton", lua_SetCharacterButton);
   if (camera_available()) lua_register_func(L, "SetCharacterCameraTrack", lua_SetCharacterCameraTrack);
}

} // namespace charext
