#include "pch.h"
#include "character_internal.hpp"
#include "core/entity_layout.hpp"
#include "core/pbl_hash.hpp"
#include "game/Battlefront2/Source/Character.h"
#include "lua/lua_events.hpp"

#include <cmath>
#include <cstring>
#include <vector>

// =============================================================================
// Holding one character on another's bone.
//
//   AttachCharacterToBone(victim, holder, "bone", "animation" [, x, y, z [, yaw, pitch, roll]]) -> true, or nil
//   DetachCharacter(victim [, vx, vy, vz [, "holder"]])                     -> true, or nil
//   GetCharacterHolder(victim)                                              -> holder, or nil
//   GetAttachedCharacter(holder)                                            -> victim, or nil
//   OnCharacterDetached(fn(victim, holderUnit)) + filters, Release; GetCharacterDetachReason()
//
// How it holds. The engine already has the primitive: EntitySoldier::SetPilotInfo
// (Controllable vtable +0x84) poses a soldier at a matrix someone else supplies and
// plays a full-body custom animation, which is how exposed vehicle pilots, the
// animated-prop AttachTrigger and the grappling hook carry soldiers. This module
// does what EntityPropAnimated::Update does for its attached soldier, every frame
// right after the victim's own EntitySoldier::Update:
//
//   world = inverse(victim bind bone_root) * offset * holder bone * holder matrix
//   SetPilotInfo(world, 0, animation, true, -1, -1, -1, dt)
//   LockInput(1)                     (the grappling hook's lock: no move, no fire)
//
// The holder's bone comes from its animated pose, which the engine keeps only for
// IsAcklay units (AcklayData; GetPose is null otherwise); without one the victim
// rides the holder's origin. On attach the victim's collision is re-registered as
// attached, as the prop does; on release it goes back to soft collision and
// Stand(), as the grappling hook does.
//
// The animation must be a custom soldier animation registered at load, i.e. named
// by some loaded ODF's PilotAnimation (a soldier ODF works too), SoldierAnimation
// or AttachTrigger. "X" plays each bank's <bank>_<weapon>_X clip.
//
// Releases. A victim is let go automatically when it dies (SetPilotInfo writes the
// soldier state directly and would otherwise drag a dead soldier back into the
// held pose), when its holder dies, and when either unit is gone. Every release,
// scripted or not, fires CharacterDetached.
// =============================================================================

namespace charext {
namespace {

// GameObject vtable, on the entity itself: SetupPose(RedPose&) at +0x40
// (EntityPropAnimated's bone_root lookup) and SetVelocity(const PblVector3&) at +0x48
// (the grappling hook's release).
constexpr uint32_t kSlotSetupPose   = 0x40;
constexpr uint32_t kSlotSetVelocity = 0x48;
// Controllable vtable: Stand at +0x98 (the grappling hook's release).
constexpr uint32_t kSlotStand = 0x98;
// The grappling hook's LockInput(1.0f): byte [soldier+0x471] = (b & ~0x20) | 0x1C,
// float [soldier+0x474] = 1.0. Same fields as SoldierLayout::inputLockFlags/Time,
// which are Controllable-relative.
constexpr uint8_t kLockMaskSet   = 0x1C;
constexpr uint8_t kLockMaskClear = 0x20;

constexpr uint32_t kBoneRoot = 0x16E27226;
static_assert(pbl_temp_hash("bone_root") == kBoneRoot, "the root bone the engine compensates for");

// RedPose: EntityPropAnimated builds one on the stack (0x408 bytes, first and last
// dwords zeroed) for SetupPose; this is generously sized and fully zeroed.
constexpr size_t kPoseBytes = 0x1000;

// ---------------------------------------------------------------------------
// Matrices: PblMatrix is a row-major 4x4 used as v' = v * M (D3DX), so a * b
// applies a first.
// ---------------------------------------------------------------------------

void mul(const float* a, const float* b, float* out)
{
   float r[16];
   for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j)
         r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] + a[i * 4 + 2] * b[2 * 4 + j] +
                        a[i * 4 + 3] * b[3 * 4 + j];
   std::memcpy(out, r, sizeof(r));
}

void translation(float x, float y, float z, float* out)
{
   static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
   std::memcpy(out, kIdentity, sizeof(kIdentity));
   out[12] = x;
   out[13] = y;
   out[14] = z;
}

// Inverse of a rotation + translation (what PblMatrix::GetInverseFast assumes).
void inverse_rigid(const float* m, float* out)
{
   float r[16] = {};
   for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) r[i * 4 + j] = m[j * 4 + i];
   for (int j = 0; j < 3; ++j) r[12 + j] = -(m[12] * r[0 * 4 + j] + m[13] * r[1 * 4 + j] + m[14] * r[2 * 4 + j]);
   r[15] = 1.0f;
   std::memcpy(out, r, sizeof(r));
}

// ---------------------------------------------------------------------------
// Attachments
// ---------------------------------------------------------------------------

struct Attachment {
   uintptr_t victim;      // Controllable
   uintptr_t holder;      // Controllable
   int       victimIndex;
   int       holderIndex;
   uint32_t  bone;        // 0 = the holder's origin
   int       animation;
   // world = pre * local * bone * holderMatrix
   //   pre:   victim side. Puts the victim's root (not its feet) on the point, shifted by
   //          the script's offset and turned by its yaw/pitch/roll, both in the victim's
   //          own axes.
   //   local: holder side. Identity, or the placement kept when the victim moved to
   //          another bone.
   float     pre[16];
   float     local[16];
   bool      active;      // collision swapped; first done in the victim's own update
};
std::vector<Attachment> s_attachments;

enum class Reason { Script, Killed, VictimDied, HolderDied, HolderGone, VictimGone };
const char* const kReasonNames[] = {"script", "killed", "victim_died", "holder_died", "holder_gone", "victim_gone"};
bool   s_detachActive = false;
Reason s_detachReason = Reason::Script;

int find_victim(uintptr_t victim)
{
   for (size_t i = 0; i < s_attachments.size(); ++i)
      if (s_attachments[i].victim == victim) return (int)i;
   return -1;
}

int find_holder(uintptr_t holder)
{
   for (size_t i = 0; i < s_attachments.size(); ++i)
      if (s_attachments[i].holder == holder) return (int)i;
   return -1;
}

void take(int i, Attachment* out)
{
   *out = s_attachments[(size_t)i];
   s_attachments.erase(s_attachments.begin() + i);
}

void push_attachment(const Attachment& a) { s_attachments.push_back(a); }

// Rotation by yaw (about +Y), pitch (about +X) and roll (about +Z), in degrees, in the
// row-vector convention: roll is applied first, then pitch, then yaw.
void rotation_ypr(float yaw, float pitch, float roll, float* out)
{
   const float k = 3.14159265f / 180.0f;
   const float cy = cosf(yaw * k), sy = sinf(yaw * k);
   const float cp = cosf(pitch * k), sp = sinf(pitch * k);
   const float cr = cosf(roll * k), sr = sinf(roll * k);
   const float ry[16] = {cy, 0, -sy, 0, 0, 1, 0, 0, sy, 0, cy, 0, 0, 0, 0, 1};
   const float rx[16] = {1, 0, 0, 0, 0, cp, sp, 0, 0, -sp, cp, 0, 0, 0, 0, 1};
   const float rz[16] = {cr, sr, 0, 0, -sr, cr, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
   float t[16];
   mul(rz, rx, t);
   mul(t, ry, out);
}

// The victim side of the placement. With the victim's bind-pose bone_root R|t, the
// root lands on the point the way EntityPropAnimated arranges it (inverse(root) =
// T(-t) * R^T). The shift and the turn are in the victim's model axes (x right, y up,
// z front), the turn about the root, so the shift turns with the victim:
// pre = T(-t) * T(shift) * turn * R^T. Without a root it is T(shift) * turn.
void victim_side(uintptr_t victimEntity, const float* shift, const float* turn, float* out)
{
   float moved[16];
   translation(shift[0], shift[1], shift[2], moved);
   mul(moved, turn, moved);
   turn = moved;
   alignas(16) static uint8_t pose[kPoseBytes];
   std::memset(pose, 0, sizeof(pose));
   vslot<PtrArgFn>(victimEntity, kSlotSetupPose)(victimEntity, nullptr, pose);
   const float* root = s_poseFind(pose + 4, 0x100, kBoneRoot);
   if (!root) {
      std::memcpy(out, turn, sizeof(float) * 16);
      return;
   }
   float back[16], rt[16], t[16];
   translation(-root[12], -root[13], -root[14], back);
   inverse_rigid(root, rt);
   rt[12] = rt[13] = rt[14] = 0.0f;   // R^T alone
   mul(back, turn, t);
   mul(t, rt, out);
}

// The holder's bone in world space (bone * holderMatrix), or its origin for bone 0 or
// a holder without an animated pose.
void holder_point(uintptr_t holder, uint32_t boneHash, float* out)
{
   const uintptr_t holderGeometry = holder - kControllable + kGeometry;
   const float* holderMatrix = (const float*)vslot<PtrThisFn>(holderGeometry, kSlotGetMatrix)(holderGeometry, nullptr);
   const void*  holderPose   = vslot<PtrThisFn>(holderGeometry, kSlotGetPose)(holderGeometry, nullptr);
   const float* bone = (boneHash && holderPose) ? s_poseFind((const uint8_t*)holderPose + 4, 0x100, boneHash) : nullptr;
   if (bone) mul(bone, holderMatrix, out);
   else std::memcpy(out, holderMatrix, sizeof(float) * 16);
}

void make_attached(const Attachment& a)
{
   const uintptr_t geometry = a.victim - kControllable + kGeometry;
   s_collRemove(geometry, nullptr);
   s_collAttached(geometry, nullptr);
}

void lock_input(uintptr_t unit)
{
   uint8_t& flags = *(uint8_t*)(unit + g_soldier->inputLockFlags);
   flags = (uint8_t)((flags & ~kLockMaskClear) | kLockMaskSet);
   *(float*)(unit + g_soldier->inputLockTime) = 1.0f;
}

void pose_victim(const Attachment& a, float dt)
{
   float world[16];
   holder_point(a.holder, a.bone, world);
   mul(a.local, world, world);
   mul(a.pre, world, world);

   static const float kZero[3] = {0.0f, 0.0f, 0.0f};
   vslot<PilotInfoFn>(a.victim, kSlotSetPilotInfo)(a.victim, nullptr, world, kZero, a.animation, 1, -1.0f, -1.0f,
                                                   -1.0f, dt);
   lock_input(a.victim);
}

// Put a held victim back on its feet with soft collision, the grappling hook's way.
// Skipped for a dead victim: Stand() would revive its state, and its own Kill()
// already handles an attached soldier.
// A throw goes through the soldier's own ApplyPush(dir, speed, set): it sets the
// velocity, and with more than 3 m/s along the ground normal the soldier goes into
// its flailing FLY state, as an explosion knocks it; a flatter, fast throw tumbles.
void let_go(const Attachment& a, Reason why, const float* velocity)
{
   if (!a.active || why == Reason::VictimDied) return;
   const uintptr_t entity   = a.victim - kControllable;
   const uintptr_t geometry = entity + kGeometry;
   if (s_collInList(geometry, nullptr)) s_collRemove(geometry, nullptr);
   s_collSoft(geometry, nullptr);
   static const float kZero[3] = {0.0f, 0.0f, 0.0f};
   vslot<PtrArgFn>(entity, kSlotSetVelocity)(entity, nullptr, kZero);
   vslot<VoidThisFn>(a.victim, kSlotStand)(a.victim, nullptr);
   if (!velocity) return;
   const float speed = sqrtf(velocity[0] * velocity[0] + velocity[1] * velocity[1] + velocity[2] * velocity[2]);
   if (speed < 0.001f) return;
   const float dir[3] = {velocity[0] / speed, velocity[1] / speed, velocity[2] / speed};
   vslot<PushFn>(entity, kSlotApplyPush)(entity, nullptr, dir, speed, true);
}

void fire_detached(const Attachment& a, Reason why)
{
   void* character = lua_event_character_from_index(a.victimIndex);
   if (!character) return;
   void* holderEntity = why == Reason::HolderGone ? nullptr : (void*)(a.holder - kControllable);
   s_detachActive = true;
   s_detachReason = why;
   lua_event_fire(LuaEventId::CharacterDetached, character, holderEntity);
   s_detachActive = false;
}

bool release_guarded(const Attachment& a, Reason why, const float* velocity)
{
   __try {
      let_go(a, why, velocity);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

void release(int i, Reason why, const float* velocity)
{
   Attachment a{};
   take(i, &a);
   release_guarded(a, why, velocity);
   fire_detached(a, why);
}

// Why this attachment has to end now, or -1 while it holds.
int check(const Attachment& a)
{
   __try {
      if (unit_of(a.victimIndex) != a.victim) return (int)Reason::VictimGone;
      if (soldier_state(a.victim) == kStateDead) return (int)Reason::VictimDied;
      if (unit_of(a.holderIndex) != a.holder) return (int)Reason::HolderGone;
      if (soldier_state(a.holder) == kStateDead) return (int)Reason::HolderDied;
      return -1;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return (int)Reason::VictimGone;
   }
}

bool drive_guarded(Attachment& a, float dt)
{
   __try {
      if (!a.active) {
         make_attached(a);
         a.active = true;
      }
      pose_victim(a, dt);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// After the soldier's own update: if it is held, put it back in the hand.
void drive(uintptr_t unit, float dt)
{
   const int i = find_victim(unit);
   if (i < 0) return;
   const int why = check(s_attachments[(size_t)i]);
   if (why >= 0) {
      release(i, (Reason)why, nullptr);
      return;
   }
   if (!drive_guarded(s_attachments[(size_t)i], dt)) release(i, Reason::VictimGone, nullptr);
}

// ---------------------------------------------------------------------------
// Lua
// ---------------------------------------------------------------------------

// Placement given by the script: a shift and a turn of the victim, in its own axes.
struct Placement {
   float offset[3];
   float yaw, pitch, roll;
};

// Validates and builds an attachment; false leaves *out untouched.
bool build(int victimIndex, int holderIndex, const char* boneName, const char* animName, const Placement& at,
           Attachment* out)
{
   __try {
      const uintptr_t victim = unit_of(victimIndex);
      const uintptr_t holder = unit_of(holderIndex);
      if (!victim || !holder || victim == holder) return false;
      if (*(uintptr_t*)(character_slot(victimIndex) + layout::Character::kVehicle)) return false;
      if (soldier_state(victim) == kStateDead || soldier_state(holder) == kStateDead) return false;
      const int animation = s_findAnim(pbl_hash(animName));
      if (animation < 0) return false;

      Attachment a = {};
      a.victim      = victim;
      a.holder      = holder;
      a.victimIndex = victimIndex;
      a.holderIndex = holderIndex;
      a.bone        = boneName ? pbl_temp_hash(boneName) : 0;   // pose tables use PblTEMPHash, like AcklayFootBone
      a.animation   = animation;
      float turn[16];
      rotation_ypr(at.yaw, at.pitch, at.roll, turn);
      victim_side(victim - kControllable, at.offset, turn, a.pre);
      translation(0.0f, 0.0f, 0.0f, a.local);
      *out = a;
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// Moves a held victim to another bone of the same holder. With keep, its place in the
// world stays where it is now and follows the new bone from here on:
// local' = local * oldBoneWorld * inverse(newBoneWorld).
bool rebuild(Attachment& a, const char* boneName, const char* animName, const Placement& at, bool keep)
{
   __try {
      const int animation = s_findAnim(pbl_hash(animName));
      if (animation < 0) return false;
      const uint32_t bone = boneName ? pbl_temp_hash(boneName) : 0;
      if (keep) {
         float oldPoint[16], newPoint[16], newInverse[16], t[16];
         holder_point(a.holder, a.bone, oldPoint);
         holder_point(a.holder, bone, newPoint);
         inverse_rigid(newPoint, newInverse);
         mul(a.local, oldPoint, t);
         mul(t, newInverse, a.local);
      } else {
         float turn[16];
         rotation_ypr(at.yaw, at.pitch, at.roll, turn);
         victim_side(a.victim - kControllable, at.offset, turn, a.pre);
         translation(0.0f, 0.0f, 0.0f, a.local);
      }
      a.bone      = bone;
      a.animation = animation;
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

// AttachCharacterToBone(victim, holder, bone, animation [, x, y, z [, yaw, pitch, roll]]) -> true, or nil
int lua_AttachCharacterToBone(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const int   victimIndex = arg_index(L, 1);
   const int   holderIndex = arg_index(L, 2);
   const char* bone        = g_lua.tolstring(L, 3, nullptr);
   const char* animation   = g_lua.tolstring(L, 4, nullptr);
   const Placement at      = {{arg_float(L, 5), arg_float(L, 6), arg_float(L, 7)},
                              arg_float(L, 8), arg_float(L, 9), arg_float(L, 10)};
   const bool  placed      = g_lua.gettop(L) >= 5 && g_lua.isnumber(L, 5);
   if (victimIndex < 0 || holderIndex < 0 || !animation || !*animation) { g_lua.pushnil(L); return 1; }
   if (bone && !*bone) bone = nullptr;

   const uintptr_t victim = unit_of(victimIndex);
   const uintptr_t holder = unit_of(holderIndex);
   const int held = find_victim(victim);
   if (held >= 0) {
      // Already held: only its own holder may move it to another bone.
      Attachment& a = s_attachments[(size_t)held];
      if (a.holder != holder || !rebuild(a, bone, animation, at, !placed)) { g_lua.pushnil(L); return 1; }
      g_lua.pushboolean(L, 1);
      return 1;
   }
   // One holder per victim, and a held unit cannot hold.
   if (find_victim(holder) >= 0 || find_holder(victim) >= 0) {
      g_lua.pushnil(L);
      return 1;
   }
   Attachment a{};
   if (!build(victimIndex, holderIndex, bone, animation, at, &a)) { g_lua.pushnil(L); return 1; }
   push_attachment(a);
   g_lua.pushboolean(L, 1);
   return 1;
}

// DetachCharacter(victim [, vx, vy, vz [, "holder"]]) -> true, or nil
int lua_DetachCharacter(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const int i = find_victim(unit_of(arg_index(L, 1)));
   if (i < 0) { g_lua.pushnil(L); return 1; }
   const bool  thrown = g_lua.gettop(L) >= 2 && g_lua.isnumber(L, 2);
   float velocity[3]  = {arg_float(L, 2), arg_float(L, 3), arg_float(L, 4)};
   const char* space  = g_lua.gettop(L) >= 5 ? g_lua.tolstring(L, 5, nullptr) : nullptr;
   if (thrown && space && !_stricmp(space, "holder")) {
      // x right, y up, z forward of the holder
      float m[16];
      if (holder_axes(s_attachments[(size_t)i].holder, m)) {
         const float x = velocity[0], y = velocity[1], z = velocity[2];
         for (int k = 0; k < 3; ++k) velocity[k] = x * m[0 + k] + y * m[4 + k] + z * m[8 + k];
      }
   }
   release(i, Reason::Script, thrown ? velocity : nullptr);
   g_lua.pushboolean(L, 1);
   return 1;
}

// GetCharacterHolder(victim) -> holder character index, or nil
int lua_GetCharacterHolder(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const int i = find_victim(unit_of(arg_index(L, 1)));
   return push_index_or_nil(L, i >= 0 ? s_attachments[(size_t)i].holderIndex : -1);
}

// GetAttachedCharacter(holder) -> the character it holds, or nil
int lua_GetAttachedCharacter(lua_State* L)
{
   if (!installed()) { g_lua.pushnil(L); return 1; }
   const int i = find_holder(unit_of(arg_index(L, 1)));
   return push_index_or_nil(L, i >= 0 ? s_attachments[(size_t)i].victimIndex : -1);
}

// GetCharacterDetachReason() -> why, inside an OnCharacterDetached callback
int lua_GetCharacterDetachReason(lua_State* L)
{
   if (!s_detachActive) { g_lua.pushnil(L); return 1; }
   const char* why = kReasonNames[(int)s_detachReason];
   g_lua.pushlstring(L, why, std::strlen(why));
   return 1;
}

} // namespace

void attach_tick(uintptr_t unit, float dt)
{
   if (!s_attachments.empty()) drive(unit, dt);
}

bool attach_holds(uintptr_t victim)
{
   return find_victim(victim) >= 0;
}

uintptr_t attach_holder_of(uintptr_t victim)
{
   const int i = find_victim(victim);
   return i >= 0 ? s_attachments[(size_t)i].holder : 0;
}

void attach_release_killed(uintptr_t victim)
{
   const int i = find_victim(victim);
   if (i >= 0) release(i, Reason::Killed, nullptr);
}

void attach_reset()
{
   s_attachments.clear();
   s_detachActive = false;
}

void attach_register(lua_State* L)
{
   lua_register_func(L, "AttachCharacterToBone",    lua_AttachCharacterToBone);
   lua_register_func(L, "DetachCharacter",          lua_DetachCharacter);
   lua_register_func(L, "GetCharacterHolder",       lua_GetCharacterHolder);
   lua_register_func(L, "GetAttachedCharacter",     lua_GetAttachedCharacter);
   lua_register_func(L, "GetCharacterDetachReason", lua_GetCharacterDetachReason);
}

} // namespace charext
