#include "pch.h"
#include "character_internal.hpp"
#include "lua/lua_events.hpp"

#include <cmath>
#include <cstring>
#include <vector>

// =============================================================================
// Launches.
//
//   LaunchCharacter(charIndex, vx, vy, vz [, thrower]) sets the soldier's velocity and
//   puts it in its flailing FLY state (EntitySoldier::Fly, Steam 0x004EE200) whatever the
//   direction, then follows it until it lands. OnCharacterImpact(fn(char, object)) fires
//   once for each object it runs into on the way (from EntitySoldier::CollisionCallback,
//   0x004E5380; object nil for geometry with none, at most once), never for the thrower;
//   OnCharacterLanded(fn(char)) when it comes down. GetCharacterImpactInfo() inside them
//   -> x, y, z, speed.
// =============================================================================

namespace charext {
namespace {

// CollisionObject::GetGameObject at +0x38 (the soldier's CollisionCallback calls it on
// the other object first thing).
constexpr uint32_t kSlotCollGameObject = 0x38;

// What a launched character ran into. Noted in the soldier's collision callback, which
// runs in the middle of the physics step, and reported from its update afterwards, so a
// script's damage or kill never lands inside the collision pass.
struct Impact {
   uintptr_t object;   // the GameObject hit; 0 for geometry that has none
   float     pos[3];
   float     speed;
};

struct Flight {
   uintptr_t unit;       // Controllable
   int       charIndex;
   uintptr_t thrower;    // entity never reported as hit (the thrower), or 0
   float     time;
   float     pos[3];     // where it was before this update
   float     vel[3];     // over the last update, m/s
   bool      measured;   // vel holds a measurement
   bool      worldHit;   // a hit on geometry with no object was noted already
   std::vector<uintptr_t> hit;
   std::vector<Impact>    pending;
};
std::vector<Flight> s_flights;

constexpr float kFlightMaxTime = 8.0f;

bool  s_impactActive  = false;
float s_impactInfo[4] = {};   // x, y, z, speed, for GetCharacterImpactInfo

int find_flight(uintptr_t unit)
{
   for (size_t i = 0; i < s_flights.size(); ++i)
      if (s_flights[i].unit == unit) return (int)i;
   return -1;
}

// Soldier states that are still in the air after a launch: fly, fly_recover (classes
// that right themselves), fall (after it), and the jumps. Anything else means it came
// down: the engine moves FLY to TUMBLE or BOUNCE on touching the ground.
bool airborne_state(int state)
{
   return state == 9 || state == 12 || state == 8 || state == 4 || state == 6 || state == 7;
}

void note_contact(Flight& f, uintptr_t other)
{
   const uintptr_t object = other ? (uintptr_t)vslot<PtrThisFn>(other, kSlotCollGameObject)(other, nullptr) : 0;
   if (object && (object == f.thrower || object == f.unit - kControllable)) return;
   if (object) {
      for (uintptr_t h : f.hit)
         if (h == object) return;
      f.hit.push_back(object);
   } else {
      if (f.worldHit) return;
      f.worldHit = true;
   }
   Impact im{};
   im.object = object;
   unit_position(f.unit, im.pos);
   im.speed = f.measured ? length3(f.vel) : 0.0f;
   f.pending.push_back(im);
}

void note_contact_guarded(uintptr_t unit, uintptr_t other)
{
   const int i = find_flight(unit);
   if (i < 0) return;
   __try {
      note_contact(s_flights[(size_t)i], other);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
   }
}

void fire_flight(LuaEventId id, int charIndex, uintptr_t object, const float* pos, float speed)
{
   void* character = lua_event_character_from_index(charIndex);
   if (!character) return;
   const bool was = s_impactActive;
   float saved[4];
   std::memcpy(saved, s_impactInfo, sizeof(saved));
   s_impactActive  = true;
   s_impactInfo[0] = pos[0];
   s_impactInfo[1] = pos[1];
   s_impactInfo[2] = pos[2];
   s_impactInfo[3] = speed;
   lua_event_fire(id, character, (void*)object);
   s_impactActive = was;
   std::memcpy(s_impactInfo, saved, sizeof(saved));
}

bool sample_guarded(uintptr_t unit, int* state, float* pos)
{
   __try {
      *state = soldier_state(unit);
      unit_position(unit, pos);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// After the soldier's own update: report what it hit, and whether it came down.
void follow_flight(uintptr_t unit, float dt)
{
   const int i = find_flight(unit);
   if (i < 0) return;
   Flight& f = s_flights[(size_t)i];
   int   state = -1;
   float pos[3];
   if (unit_of(f.charIndex) != unit || !sample_guarded(unit, &state, pos)) {
      s_flights.erase(s_flights.begin() + i);
      return;
   }

   std::vector<Impact> hits;
   hits.swap(f.pending);
   const bool  hadVel    = f.measured;
   const float lastVelY  = f.vel[1];
   const float lastSpeed = f.measured ? length3(f.vel) : 0.0f;
   float vel[3] = {0.0f, 0.0f, 0.0f};
   const bool measured = dt > 0.0001f;
   if (measured) {
      for (int k = 0; k < 3; ++k) vel[k] = (pos[k] - f.pos[k]) / dt;
      std::memcpy(f.vel, vel, sizeof(vel));
      f.measured = true;
   }
   std::memcpy(f.pos, pos, sizeof(pos));
   f.time += dt;

   // Alive: the state says it. Dead in the air, the body keeps falling with no state to
   // read, so it has landed once a fall stops.
   bool landed;
   if (state == kStateDead) landed = hadVel && measured && lastVelY < -2.0f && fabsf(vel[1]) < 0.5f;
   else landed = !airborne_state(state);
   const int charIndex = f.charIndex;
   if (landed || f.time > kFlightMaxTime) s_flights.erase(s_flights.begin() + i);

   // Callbacks last: they may launch, damage or kill, and change s_flights.
   for (const Impact& h : hits) fire_flight(LuaEventId::CharacterImpact, charIndex, h.object, h.pos, h.speed);
   if (landed) fire_flight(LuaEventId::CharacterLanded, charIndex, 0, pos, lastSpeed);
}

bool fly_guarded(uintptr_t unit)
{
   __try {
      if (soldier_state(unit) == kStateDead) return false;
      s_fly(unit - kControllable, nullptr);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// LaunchCharacter(charIndex, vx, vy, vz [, thrower]) -> true, or nil
int lua_LaunchCharacter(lua_State* L)
{
   if (!flight_available()) { g_lua.pushnil(L); return 1; }
   const int       charIndex = arg_index(L, 1);
   const uintptr_t unit      = unit_of(charIndex);
   if (!unit || attach_holds(unit)) { g_lua.pushnil(L); return 1; }   // held: DetachCharacter first
   const float v[3] = {arg_float(L, 2), arg_float(L, 3), arg_float(L, 4)};
   if (!push_guarded(unit - kControllable, v, true) || !fly_guarded(unit)) { g_lua.pushnil(L); return 1; }

   Flight f{};
   f.unit      = unit;
   f.charIndex = charIndex;
   const uintptr_t thrower = unit_of(arg_index(L, 5));
   f.thrower   = thrower ? thrower - kControllable : 0;
   int state = 0;
   sample_guarded(unit, &state, f.pos);   // where the measured speed starts from
   const int i = find_flight(unit);
   if (i >= 0) s_flights.erase(s_flights.begin() + i);
   s_flights.push_back(f);
   g_lua.pushboolean(L, 1);
   return 1;
}

// GetCharacterImpactInfo() -> x, y, z, speed inside OnCharacterImpact/OnCharacterLanded, else nil
int lua_GetCharacterImpactInfo(lua_State* L)
{
   if (!s_impactActive) { g_lua.pushnil(L); return 1; }
   for (int k = 0; k < 4; ++k) g_lua.pushnumber(L, s_impactInfo[k]);
   return 4;
}

} // namespace

void flight_tick(uintptr_t unit, float dt)
{
   if (!s_flights.empty()) follow_flight(unit, dt);
}

void flight_note_contact(uintptr_t unit, uintptr_t other)
{
   if (!s_flights.empty()) note_contact_guarded(unit, other);
}

bool flight_available()
{
   return installed() && s_fly && s_collisionCallback;
}

void flight_reset()
{
   s_flights.clear();
   s_impactActive = false;
}

void flight_register(lua_State* L)
{
   if (!flight_available()) return;
   lua_register_func(L, "LaunchCharacter",        lua_LaunchCharacter);
   lua_register_func(L, "GetCharacterImpactInfo", lua_GetCharacterImpactInfo);
}

} // namespace charext
