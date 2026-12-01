#include "pch.h"
#include "character_internal.hpp"
#include "core/entity_layout.hpp"

#include <cmath>
#include <cstring>
#include <vector>

// =============================================================================
// Player cameras.
//
//   SetCharacterCameraMode(charIndex, mode [, ...]) -> true, or nil
//   GetCharacterCameraMode(charIndex)               -> mode, or nil
//   SetCharacterCameraTrack(charIndex [, track])    -> true, or nil   ("follow" / "default")
//
//   "default"  the engine's own camera (the player's first/third person choice)
//   "first"    first person
//   "third"    third person
//   "follow"   stays where it is and turns to watch the unit (the death camera)
//   "locked"   a fixed transform: "locked" [, x, y, z [, yaw, pitch]] (degrees); with no
//              position, wherever the camera is when the mode starts
//   "orbit"    third person that circles the unit, level with the world: look input turns
//              the camera instead of the unit, and the unit's own turning and tilting don't
//              move it: "orbit" [, distance]
//
// How. A player's camera is the ChaseCamera following their unit's Trackable (soldier+0x258
// = Controllable+0x18). Every frame it asks the unit for the camera matrix through the
// virtual EntitySoldier::SetupCameraTrackMatrix (Steam 0x004F2290), and the engine flips
// between first and third person whenever Trackable::CheckFirstPerson (0x00658830, polled
// each frame by UpdateFirstThirdPerson) changes its answer. So:
//   first, third    CheckFirstPerson gives their answer. Every other mode answers third
//                   person, so the first-person arms never show.
//   locked, orbit   SetupCameraTrackMatrix gives their matrix instead of the unit's. Orbit
//                   runs the unit's own standing chase settings (CameraTrackSetting at
//                   class+0x830) through the engine's CameraTrackSetting::
//                   SetupCameraTrackMatrix (0x00659090), with a target matrix that is level
//                   and turned by the orbit's yaw, so the framing, smoothing and wall checks
//                   are the unit's usual ones.
//   follow          Trackable::TrackDeath (0x00658640), as TrackDeathOnAttach props do;
//                   leaving it puts the chase camera back (Tracker::SetTrackable).
// Orbit takes the look input the player's controller wrote for the frame (Controllable
// mControlTurn / mControlPitch, +0x88 / +0x8C) just before the soldier's update, turns at
// the unit's MaxTurnSpeed as mouse look does, and clears it so the unit itself doesn't turn.
// A mode belongs to the unit it was set on and ends when the unit dies.
// =============================================================================

namespace charext {

uintptr_t s_trackSetup   = 0;
bool      s_cameraHooked = false;

namespace {

// Controllable-relative.
constexpr uint32_t kTrackable    = 0x18;
constexpr uint32_t kControlTurn  = 0x88;
constexpr uint32_t kControlPitch = 0x8C;
// Character::mPlayerId (stock IsCharacterHuman reads +0x130).
constexpr uint32_t kCharPlayerId = 0x130;
// EntitySoldierClass: mMaxTurnSpeed (GetClassMaxTurnSpeed, 0x004E1180) and
// mCameraSettings[4][2] (CameraTrackSetting, 0x50 bytes; [stance][aiming], read at
// 0x004F2714). In a CameraTrackSetting, TrackCenter is at +0xC and TrackOffset at +0x18.
constexpr uint32_t kClsMaxTurnSpeed   = 0x6A4;
constexpr uint32_t kClsCameraSettings = 0x830;
constexpr int      kSettingFloats     = 0x50 / 4;
constexpr int      kTrackCenterY      = 0x0C / 4 + 1;
constexpr int      kTrackOffset       = 0x18 / 4;
// Entity vtable: GetSmoothedMatrix (the soldier's camera code calls [vtable+0x110]).
constexpr uint32_t kSlotSmoothedMatrix = 0x110;

constexpr float kPi           = 3.14159265f;
constexpr float kDeg          = kPi / 180.0f;
constexpr float kOrbitPitch   = 80.0f * kDeg;   // how far an orbit looks up or down
constexpr float kLockedPitch  = 89.0f * kDeg;

enum class Mode { Default, First, Third, Follow, Locked, Orbit };
const char* const kModeNames[] = {"default", "first", "third", "follow", "locked", "orbit"};

struct Override {
   uintptr_t unit;        // Controllable
   int       charIndex;
   int       player;
   Mode      mode;
   bool      captured;    // locked: matrix is set; orbit: yaw/pitch are set
   float     matrix[16];  // locked
   float     yaw;         // orbit, radians; 0 looks along +Z, pi/2 along +X
   float     pitch;       // orbit, radians; up is positive
   float     distance;    // orbit; 0 = the unit's own
};
std::vector<Override> s_overrides;

Override* find(uintptr_t unit)
{
   for (Override& o : s_overrides)
      if (o.unit == unit) return &o;
   return nullptr;
}

void erase(uintptr_t unit)
{
   for (size_t i = 0; i < s_overrides.size(); ++i)
      if (s_overrides[i].unit == unit) {
         s_overrides.erase(s_overrides.begin() + (ptrdiff_t)i);
         return;
      }
}

float clampf(float v, float lo, float hi)
{
   return v < lo ? lo : (v > hi ? hi : v);
}

// The engine's aim from yaw/pitch (EntitySoldier: (0, sin pitch, cos pitch) turned by the
// heading, which looks along (sin yaw, 0, cos yaw)).
void aim_of(float yaw, float pitch, float* out)
{
   const float cp = cosf(pitch);
   out[0] = sinf(yaw) * cp;
   out[1] = sinf(pitch);
   out[2] = cosf(yaw) * cp;
}

// A camera matrix as the engine builds one (DirectionMatrix(-aim, up, pos), 0x0043CD40):
// rows x = up x z, y = z x x, z = -aim, then the position.
void camera_matrix(const float* aim, const float* pos, float* m)
{
   const float z[3] = {-aim[0], -aim[1], -aim[2]};
   float x[3] = {z[2], 0.0f, -z[0]};   // (0,1,0) x z
   const float len = sqrtf(x[0] * x[0] + x[2] * x[2]);
   if (len > 1e-6f) {
      x[0] /= len;
      x[2] /= len;
   } else {
      x[0] = 1.0f;
      x[2] = 0.0f;
   }
   const float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
   const float rows[16] = {x[0], x[1], x[2], 0.0f, y[0], y[1], y[2], 0.0f,
                           z[0], z[1], z[2], 0.0f, pos[0], pos[1], pos[2], 1.0f};
   memcpy(m, rows, sizeof rows);
}

// CameraTrackSetting::SetupCameraTrackMatrix: ECX = settings, dt in XMM3, seven pushed, RET 0x1C.
void track_setup(const float* settings, uintptr_t trackable, float* matrix, float dt, const float* target,
                 const float* aim, uintptr_t ignore)
{
   const uintptr_t fn    = s_trackSetup;
   const float     scale = 1.0f;
   __asm {
      push  ignore
      push  scale            // aim tension scale
      push  scale            // move tension scale
      push  aim
      push  target
      push  matrix
      push  trackable
      movss xmm3, dt
      mov   ecx, settings
      call  fn
   }
}

// Orbit: the unit's standing chase camera, aimed by the orbit and level with the world.
bool orbit_matrix(Override& o, uintptr_t trackable, float* matrix, float dt)
{
   const uintptr_t unit   = trackable - kTrackable;
   const uintptr_t entity = unit - kControllable;
   const uintptr_t cls    = *(uintptr_t*)(unit + g_soldier->classPtr);
   if (!cls) return false;
   float settings[kSettingFloats];
   memcpy(settings, (const void*)(cls + kClsCameraSettings), sizeof settings);   // [stand][not aiming]
   if (o.distance > 0.0f) {
      float* off       = settings + kTrackOffset;
      const float len  = length3(off);
      if (len > 1e-4f)
         for (int i = 0; i < 3; ++i) off[i] *= o.distance / len;
   }
   if (!o.captured) {
      // Start looking the way the camera already does, so the switch doesn't jump.
      o.yaw      = atan2f(-matrix[8], -matrix[10]);
      o.pitch    = clampf(asinf(clampf(-matrix[9], -1.0f, 1.0f)), -kOrbitPitch, kOrbitPitch);
      o.captured = true;
   }

   const float* m = (const float*)vslot<PtrThisFn>(entity, kSlotSmoothedMatrix)(entity, nullptr);
   // The centre stays over the middle of the body, however the body is turned: the target's
   // origin moves by (unit up - world up) x half the centre's height, so the settings'
   // TrackCenter (measured up from the feet) lands as far above the body's middle as usual.
   const float half = settings[kTrackCenterY] * 0.5f;
   const float s = sinf(o.yaw), c = cosf(o.yaw);
   const float target[16] = {c,    0.0f, -s,   0.0f, 0.0f, 1.0f, 0.0f, 0.0f, s, 0.0f, c, 0.0f,
                             m[12] + m[4] * half, m[13] + (m[5] - 1.0f) * half, m[14] + m[6] * half, 1.0f};
   float aim[3];
   aim_of(o.yaw, o.pitch, aim);
   // The wall check skips one object. A held unit is attached collision, which the check
   // never hits anyway, but an IsAcklay holder is a rigid body (EntitySoldierClass::Build)
   // that the check does hit, through the same primitives bullets do, so the camera would
   // keep bumping into it: skip the holder instead.
   const uintptr_t holder = attach_holder_of(unit);
   track_setup(settings, trackable, matrix, dt, target, aim, holder ? holder - kControllable : entity);
   return true;
}

bool matrix_guarded(Override& o, uintptr_t trackable, float* matrix, float dt)
{
   __try {
      if (o.mode == Mode::Locked) {
         if (!o.captured) {
            memcpy(o.matrix, matrix, sizeof o.matrix);
            o.captured = true;
         }
         memcpy(matrix, o.matrix, sizeof o.matrix);
         return true;
      }
      return orbit_matrix(o, trackable, matrix, dt);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// The look input turns the orbit instead of the unit (EntitySoldier: heading -= MaxTurnSpeed
// x turn x dt, mouse pitch += MaxTurnSpeed x pitch x dt).
void orbit_input_guarded(Override& o, uintptr_t unit, float dt)
{
   __try {
      float&          turn  = *(float*)(unit + kControlTurn);
      float&          pitch = *(float*)(unit + kControlPitch);
      const uintptr_t cls   = *(uintptr_t*)(unit + g_soldier->classPtr);
      if (o.captured && cls) {
         const float speed = *(float*)(cls + kClsMaxTurnSpeed);
         o.yaw   = remainderf(o.yaw - speed * turn * dt, 2.0f * kPi);
         o.pitch = clampf(o.pitch + speed * pitch * dt, -kOrbitPitch, kOrbitPitch);
      }
      turn  = 0.0f;
      pitch = 0.0f;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
   }
}

// Switches the engine's camera between the death camera (follow) and the chase camera.
bool switch_guarded(uintptr_t unit, int player, bool follow)
{
   __try {
      if (follow) s_trackDeath(unit + kTrackable, nullptr, player, nullptr);
      else s_setTrackable(unit + kTrackable, player);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

int player_of(int charIndex)
{
   const uintptr_t slot = character_slot(charIndex);
   return slot ? *(int*)(slot + kCharPlayerId) : -1;
}

// Sets the mode. forceChase puts the chase camera back even when this module didn't take it
// away (SetCharacterCameraTrack(c, false) always did).
bool set_mode(const Override& wanted, bool forceChase)
{
   const Override* old       = find(wanted.unit);
   const bool      wasFollow = old && old->mode == Mode::Follow;
   erase(wanted.unit);
   if (wanted.mode == Mode::Follow) {
      if (!switch_guarded(wanted.unit, wanted.player, true)) return false;
   } else if (wasFollow || forceChase) {
      if (!switch_guarded(wanted.unit, wanted.player, false)) return false;
   }
   if (wanted.mode != Mode::Default) s_overrides.push_back(wanted);
   return true;
}

bool track_available()
{
   return installed() && s_trackDeath && s_setTrackable;
}

bool modes_available()
{
   return track_available() && s_cameraHooked && s_trackSetup;
}

// SetCharacterCameraMode(charIndex, mode [, ...]) -> true, or nil
//   "locked" [, x, y, z [, yaw, pitch]]   "orbit" [, distance]
int lua_SetCharacterCameraMode(lua_State* L)
{
   if (!modes_available()) { g_lua.pushnil(L); return 1; }
   const int       charIndex = arg_index(L, 1);
   const char*     name      = g_lua.tolstring(L, 2, nullptr);
   const uintptr_t unit      = unit_of(charIndex);
   const int       player    = player_of(charIndex);
   if (!unit || player < 0 || !name) { g_lua.pushnil(L); return 1; }

   Override o{};
   int mode = -1;
   for (int i = 0; i < (int)(sizeof kModeNames / sizeof kModeNames[0]); ++i)
      if (!_stricmp(name, kModeNames[i])) mode = i;
   if (mode < 0) { g_lua.pushnil(L); return 1; }
   o.unit      = unit;
   o.charIndex = charIndex;
   o.player    = player;
   o.mode      = (Mode)mode;

   const int top = g_lua.gettop(L);
   auto number   = [&](int n) { return top >= n && g_lua.isnumber(L, n); };
   if (o.mode == Mode::Locked && number(3) && number(4) && number(5)) {
      const float pos[3] = {arg_float(L, 3), arg_float(L, 4), arg_float(L, 5)};
      const float yaw    = number(6) ? arg_float(L, 6) * kDeg : 0.0f;
      const float pitch  = number(7) ? clampf(arg_float(L, 7) * kDeg, -kLockedPitch, kLockedPitch) : 0.0f;
      float aim[3];
      aim_of(yaw, pitch, aim);
      camera_matrix(aim, pos, o.matrix);
      o.captured = true;
   }
   if (o.mode == Mode::Orbit && number(3)) o.distance = arg_float(L, 3) > 0.0f ? arg_float(L, 3) : 0.0f;

   if (!set_mode(o, false)) { g_lua.pushnil(L); return 1; }
   g_lua.pushboolean(L, 1);
   return 1;
}

// GetCharacterCameraMode(charIndex) -> mode, or nil
int lua_GetCharacterCameraMode(lua_State* L)
{
   const int       charIndex = arg_index(L, 1);
   const uintptr_t unit      = unit_of(charIndex);
   if (!unit || player_of(charIndex) < 0) { g_lua.pushnil(L); return 1; }
   const Override* o = find(unit);
   const char*     s = kModeNames[(int)(o ? o->mode : Mode::Default)];
   g_lua.pushlstring(L, s, strlen(s));
   return 1;
}

// SetCharacterCameraTrack(charIndex [, track]) -> true, or nil: "follow", or back to the
// chase camera.
int lua_SetCharacterCameraTrack(lua_State* L)
{
   if (!track_available()) { g_lua.pushnil(L); return 1; }
   const int       charIndex = arg_index(L, 1);
   const bool      track     = g_lua.gettop(L) < 2 || g_lua.toboolean(L, 2);
   const uintptr_t unit      = unit_of(charIndex);
   const int       player    = player_of(charIndex);
   if (!unit || player < 0) { g_lua.pushnil(L); return 1; }
   Override o{};
   o.unit      = unit;
   o.charIndex = charIndex;
   o.player    = player;
   o.mode      = track ? Mode::Follow : Mode::Default;
   if (!set_mode(o, !track)) { g_lua.pushnil(L); return 1; }
   g_lua.pushboolean(L, 1);
   return 1;
}

} // namespace

bool camera_matrix_override(uintptr_t trackable, float* matrix, float dt)
{
   if (s_overrides.empty()) return false;
   Override* o = find(trackable - kTrackable);
   if (!o || (o->mode != Mode::Locked && o->mode != Mode::Orbit)) return false;
   return matrix_guarded(*o, trackable, matrix, dt);
}

int camera_first_person(uintptr_t trackable)
{
   if (s_overrides.empty()) return -1;
   const Override* o = find(trackable - kTrackable);
   if (!o) return -1;
   return o->mode == Mode::First ? 1 : 0;
}

void camera_tick_before(uintptr_t unit, float dt)
{
   if (s_overrides.empty()) return;
   Override* o = find(unit);
   if (o && o->mode == Mode::Orbit) orbit_input_guarded(*o, unit, dt);
}

void camera_tick(uintptr_t unit)
{
   if (s_overrides.empty()) return;
   const Override* o = find(unit);
   // The mode ends with its unit: on death the engine's own death camera takes over.
   if (o && (unit_of(o->charIndex) != unit || is_dead_guarded(unit))) erase(unit);
}

void camera_reset()
{
   s_overrides.clear();
}

void camera_register(lua_State* L)
{
   if (track_available()) lua_register_func(L, "SetCharacterCameraTrack", lua_SetCharacterCameraTrack);
   if (modes_available()) {
      lua_register_func(L, "SetCharacterCameraMode", lua_SetCharacterCameraMode);
      lua_register_func(L, "GetCharacterCameraMode", lua_GetCharacterCameraMode);
   }
}

} // namespace charext
