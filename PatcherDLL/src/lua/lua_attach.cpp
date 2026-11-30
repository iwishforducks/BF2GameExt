#include "pch.h"
#include "lua_attach.hpp"
#include "lua_events.hpp"
#include "core/entity_layout.hpp"
#include "core/game_addrs.hpp"
#include "core/game_build.hpp"
#include "core/pbl_hash.hpp"
#include "core/resolve.hpp"
#include "game/Battlefront2/Source/Character.h"
#include "util/install_log.hpp"

#include <detours.h>

#include <cmath>
#include <cstring>
#include <vector>

// See lua_attach.hpp for what this does and why.

namespace {

// ---------------------------------------------------------------------------
// Layout (Steam; read off the instructions named)
// ---------------------------------------------------------------------------

// The soldier's Controllable is 0x240 into the EntitySoldier (EntityPropAnimated adds
// 0x240 to its attached soldier before calling SetPilotInfo). Character::mUnit points
// at it; the GameObject/entity is the start of the soldier.
constexpr uint32_t kControllable = 0x240;
// Entity sub-object whose vtable has GetMatrix (+0x40) and GetPose (+0x44): stock
// Lua GetEntityMatrix calls both on [entity+0xC]. The collision calls take it too.
constexpr uint32_t kGeometry       = 0x0C;
constexpr uint32_t kSlotGetMatrix  = 0x40;
constexpr uint32_t kSlotGetPose    = 0x44;
// GameObject vtable, on the entity itself: SetupPose(RedPose&) at +0x40
// (EntityPropAnimated's bone_root lookup) and SetVelocity(const PblVector3&) at +0x48
// (the grappling hook's release).
constexpr uint32_t kSlotSetupPose   = 0x40;
constexpr uint32_t kSlotSetVelocity = 0x48;
// ApplyPush(const PblVector3& dir, float speed, bool set) at +0x8C: WeaponMelee's hit
// push calls it there (CALL [EAX+0x8C] at 0x0068D00D); the soldier's is 0x004E1690.
constexpr uint32_t kSlotApplyPush   = 0x8C;
// Controllable vtable: SetPilotInfo at +0x84 (EntityPropAnimated), Stand at +0x98
// (the grappling hook's release).
constexpr uint32_t kSlotSetPilotInfo = 0x84;
constexpr uint32_t kSlotStand        = 0x98;
// Damageable sub-object (UpdateFire: LEA ECX,[ESI+0x140] before ApplyDamage).
constexpr uint32_t kDamageable = 0x140;
// The grappling hook's LockInput(1.0f): byte [soldier+0x471] = (b & ~0x20) | 0x1C,
// float [soldier+0x474] = 1.0. Same fields as SoldierLayout::inputLockFlags/Time,
// which are Controllable-relative.
constexpr uint8_t kLockMaskSet   = 0x1C;
constexpr uint8_t kLockMaskClear = 0x20;

constexpr int kStateDead = 15; // EntitySoldier::DEAD

constexpr uint32_t kBoneRoot = 0x16E27226;
static_assert(pbl_temp_hash("bone_root") == kBoneRoot, "the root bone the engine compensates for");

// RedPose: EntityPropAnimated builds one on the stack (0x408 bytes, first and last
// dwords zeroed) for SetupPose; this is generously sized and fully zeroed.
constexpr size_t kPoseBytes = 0x1000;

// ---------------------------------------------------------------------------
// Engine calls
// ---------------------------------------------------------------------------

using VoidThisFn     = void(__fastcall*)(uintptr_t self, void* edx);
using BoolThisFn     = bool(__fastcall*)(uintptr_t self, void* edx);
using PtrThisFn      = const void*(__fastcall*)(uintptr_t self, void* edx);
using PtrArgFn       = void(__fastcall*)(uintptr_t self, void* edx, const void* arg);
using UpdateFn       = bool(__fastcall*)(uintptr_t self, void* edx, float dt);
using PushFn         = void(__fastcall*)(uintptr_t self, void* edx, const float* dir, float speed, bool set);
// Trackable::TrackDeath(int player, Character* killer), thiscall, RET 8.
using TrackDeathFn   = void(__fastcall*)(uintptr_t trackable, void* edx, int player, void* killer);
// Tracker::SetTrackable(Trackable*, int player): __fastcall(ECX, EDX).
using SetTrackableFn = void(__fastcall*)(uintptr_t trackable, int player);
TrackDeathFn   s_trackDeath   = nullptr;
SetTrackableFn s_setTrackable = nullptr;
// The soldier's Trackable, Controllable-relative (EntityPropAnimated: LEA ECX,[soldier+0x258]
// = Controllable+0x18), and Character::mPlayerId (stock IsCharacterHuman reads +0x130).
constexpr uint32_t kTrackable      = 0x18;
constexpr uint32_t kCharPlayerId   = 0x130;
// ExplosionClass::CreateExplosion(const PblVector3&, const DamageOwner&, bool, int), RET 0x10.
using CreateExplosionFn = void(__fastcall*)(void* cls, void* edx, const float* pos, const void* owner, bool flying,
                                            int collType);
CreateExplosionFn s_createExplosion = nullptr;
uintptr_t         s_explosionList   = 0;
// CollisionManager::GetObjectsInRange: ECX = centre, EDX = out, radius in XMM1, then
// (max, ignore, filter) pushed; the caller pops them.
uintptr_t s_objectsInRange = 0;
// Damageable::ApplyDamage(const DamageDesc&, unsigned flags), thiscall, RET 8.
using ApplyDamageFn = bool(__fastcall*)(uintptr_t damageable, void* edx, const void* desc, uint32_t flags);
ApplyDamageFn s_applyDamage = nullptr;
// EntitySoldier::Fly() on the entity: SetState(FLY), the flailing state explosions knock
// soldiers into.
using FlyFn = void(__fastcall*)(uintptr_t entity, void* edx);
FlyFn s_fly = nullptr;
// EntitySoldier::CollisionCallback(const CollisionResult*, CollisionObject* other,
// Restrictor*) on the entity, RET 0xC (Detours trampoline).
using CollisionCallbackFn = bool(__fastcall*)(uintptr_t entity, void* edx, const void* result, uintptr_t other,
                                              void* restrictor);
CollisionCallbackFn s_collisionCallback = nullptr;
// CollisionObject::GetGameObject at +0x38 (the soldier's CollisionCallback calls it on
// the other object first thing).
constexpr uint32_t kSlotCollGameObject = 0x38;
// Controllable::mEyeDir, the aim direction (aim assist reads it there too).
constexpr uint32_t kAimDir = 0xE8;
// DamageDesc: DamageOwner (0x1C), mBaseValue, mHealthScale[8], mShieldScale.
constexpr size_t kDamageDescBytes = 0x44;
// Collision types for GetObjectsInRange: soft (soldiers), rigid (vehicles), static
// (buildings, props) and attached.
constexpr int kRangeFilter = 0x02 | 0x08 | 0x10 | 0x20;
// SoldierAnimator::SetDamageDir(DAMAGEDIR), thiscall, RET 4 (Detours trampoline), and its
// m_eLastHitDir (the death animation's direction).
using SetDamageDirFn = void(__fastcall*)(uintptr_t animator, void* edx, int dir);
SetDamageDirFn s_setDamageDir = nullptr;
constexpr uint32_t kAnimLastHitDir = 0x8C;
using FindAnimFn     = int(__fastcall*)(uint32_t hash);
using PoseFindFn     = const float*(__cdecl*)(const void* table, int size, uint32_t hash);
using PilotInfoFn    = void(__fastcall*)(uintptr_t self, void* edx, const float* matrix, const float* velocity,
                                      int animation, int animate, float frame1, float frame2, float blend, float dt);
using DamageOwnerFn  = void*(__fastcall*)(void* self, void* edx, void* character, void* object, int team,
                                        void* entityClass, void* weaponClass, float scale);
using InstantDeathFn = void(__fastcall*)(uintptr_t self, void* edx, const void* owner, int checkProtection);

UpdateFn       s_update       = nullptr; // Detours trampoline
FindAnimFn     s_findAnim     = nullptr;
PoseFindFn     s_poseFind     = nullptr;
VoidThisFn     s_collRemove   = nullptr;
VoidThisFn     s_collAttached = nullptr;
VoidThisFn     s_collSoft     = nullptr;
BoolThisFn     s_collInList   = nullptr;
DamageOwnerFn  s_damageOwner  = nullptr;
InstantDeathFn s_instantDeath = nullptr;

template <class F>
F vslot(uintptr_t object, uint32_t slot)
{
   return reinterpret_cast<F>((*reinterpret_cast<void***>(object))[slot / 4]);
}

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

bool is_dead_guarded(uintptr_t unit)
{
   __try {
      return soldier_state(unit) == kStateDead;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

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

uintptr_t s_triggerUpdate = 0;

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

// ---------------------------------------------------------------------------
// Flights (LaunchCharacter)
// ---------------------------------------------------------------------------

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

float length3(const float* v)
{
   return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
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

bool __fastcall hooked_soldier_collision(uintptr_t entity, void* edx, const void* result, uintptr_t other,
                                         void* restrictor)
{
   const bool r = s_collisionCallback(entity, edx, result, other, restrictor);
   if (!s_flights.empty()) note_contact_guarded(entity + kControllable, other);
   return r;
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

// ---------------------------------------------------------------------------
// Hit reactions (SetCharacterHitReactions)
// ---------------------------------------------------------------------------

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

// The hit direction is still recorded (the death animation reads it); only the flinch
// overlay is skipped.
void __fastcall hooked_set_damage_dir(uintptr_t animator, void* edx, int dir)
{
   if (!s_noFlinch.empty() && flinch_blocked(animator)) {
      *(int*)(animator + kAnimLastHitDir) = dir;
      return;
   }
   s_setDamageDir(animator, edx, dir);
}

void check_no_flinch(uintptr_t unit)
{
   const int i = find_no_flinch(unit);
   if (i < 0) return;
   const NoFlinch n = s_noFlinch[(size_t)i];
   if (unit_of(n.charIndex) != unit || is_dead_guarded(unit)) s_noFlinch.erase(s_noFlinch.begin() + i);
}

bool __fastcall hooked_soldier_update(uintptr_t unit, void* /*edx*/, float dt)
{
   if (!s_buttons.empty()) apply_buttons(unit, dt);
   const bool alive = s_update(unit, nullptr, dt);
   if (!s_attachments.empty()) drive(unit, dt);
   if (!s_hidden.empty()) check_hidden(unit);
   if (!s_flights.empty()) follow_flight(unit, dt);
   if (!s_noFlinch.empty()) check_no_flinch(unit);
   return alive;
}

// ---------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------

bool guard(const uint8_t* code, uintptr_t va, const char* what, const char* bytes, const char* mask)
{
   for (size_t i = 0; mask[i]; ++i)
      if (mask[i] == 'x' && code[i] != (uint8_t)bytes[i]) {
         install_log("[LuaAttach] NOT installed: unexpected code at 0x%08X (%s)", (unsigned)va, what);
         return false;
      }
   return true;
}

bool s_installed = false;

} // namespace

void lua_attach_install(uintptr_t base)
{
   if (g_build != GameBuild::Steam) {
      if (g_build != GameBuild::Unknown)
         install_log("[LuaAttach] NOT installed: attach functions are mapped on Steam only");
      return;
   }
   const GameAddrs* a = g_addr;
   if (!a->soldier_update || !a->soldier_anim_find || !a->pbl_hash_table_find || !a->collision_remove ||
       !a->collision_add_attached || !a->collision_add_soft || !a->collision_in_list || !a->damage_owner_ctor ||
       !a->damageable_instant_death || !a->char_array_base || !a->max_chars || !g_soldier) {
      install_log("[LuaAttach] NOT installed: addresses missing for this build");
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
   if (r != NO_ERROR || DetourTransactionCommit() != NO_ERROR) {
      if (r != NO_ERROR) DetourTransactionAbort();
      s_update            = nullptr;
      s_collisionCallback = nullptr;
      s_fly               = nullptr;
      s_setDamageDir      = nullptr;
      install_log("[LuaAttach] NOT installed: detouring failed (%ld)", (long)r);
      return;
   }
   s_installed = true;
   install_log("[LuaAttach] installed (EntitySoldier::Update 0x%08X)", (unsigned)a->soldier_update);
}

void lua_attach_uninstall()
{
   if (!s_installed) return;
   DetourTransactionBegin();
   DetourUpdateThread(GetCurrentThread());
   DetourDetach(&(PVOID&)s_update, hooked_soldier_update);
   if (s_collisionCallback) DetourDetach(&(PVOID&)s_collisionCallback, hooked_soldier_collision);
   if (s_setDamageDir) DetourDetach(&(PVOID&)s_setDamageDir, hooked_set_damage_dir);
   DetourTransactionCommit();
   s_installed = false;
   lua_attach_reset();
}

bool lua_attach_available()
{
   return s_installed;
}

bool lua_input_available()
{
   return s_installed && s_triggerUpdate;
}

void lua_attach_reset()
{
   s_attachments.clear();
   s_hidden.clear();
   s_buttons.clear();
   s_flights.clear();
   s_noFlinch.clear();
   s_detachActive = false;
   s_impactActive = false;
}

// ---------------------------------------------------------------------------
// Lua
// ---------------------------------------------------------------------------

namespace {

int arg_index(lua_State* L, int n)
{
   return g_lua.isnumber(L, n) ? g_lua.tointeger(L, n) : -1;
}

float arg_float(lua_State* L, int n)
{
   return g_lua.isnumber(L, n) ? g_lua.tonumber(L, n) : 0.0f;
}

int push_index_or_nil(lua_State* L, int index)
{
   if (index >= 0) g_lua.pushnumber(L, (float)index);
   else g_lua.pushnil(L);
   return 1;
}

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

} // namespace

// AttachCharacterToBone(victim, holder, bone, animation [, x, y, z [, yaw, pitch, roll]]) -> true, or nil
int lua_AttachCharacterToBone(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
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
   if (!s_installed) { g_lua.pushnil(L); return 1; }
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
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const int i = find_victim(unit_of(arg_index(L, 1)));
   return push_index_or_nil(L, i >= 0 ? s_attachments[(size_t)i].holderIndex : -1);
}

// GetAttachedCharacter(holder) -> the character it holds, or nil
int lua_GetAttachedCharacter(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const int i = find_holder(unit_of(arg_index(L, 1)));
   return push_index_or_nil(L, i >= 0 ? s_attachments[(size_t)i].victimIndex : -1);
}

// GetObjectCharacter(object) -> the character whose unit that object is, or nil
int lua_GetObjectCharacter(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const uintptr_t object = (uintptr_t)g_lua.touserdata(L, 1);
   return push_index_or_nil(L, object ? index_of(object + kControllable) : -1);
}

// KillCharacter(victim [, killer [, hide]]) -> true, or nil
int lua_KillCharacter(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const int  victimIndex = arg_index(L, 1);
   const int  killerIndex = arg_index(L, 2);
   const bool hide        = g_lua.gettop(L) >= 3 && g_lua.toboolean(L, 3);
   const uintptr_t victim = unit_of(victimIndex);
   const int i = find_victim(victim);
   if (i >= 0) release(i, Reason::Killed, nullptr);
   if (!kill_guarded(victimIndex, killerIndex)) { g_lua.pushnil(L); return 1; }
   if (hide && hide_guarded(victim)) s_hidden.push_back(HiddenBody{victim, 4});
   g_lua.pushboolean(L, 1);
   return 1;
}

// GetCharacterDetachReason() -> why, inside an OnCharacterDetached callback
int lua_GetCharacterDetachReason(lua_State* L)
{
   if (!s_detachActive) { g_lua.pushnil(L); return 1; }
   const char* why = kReasonNames[(int)s_detachReason];
   g_lua.pushlstring(L, why, std::strlen(why));
   return 1;
}

// ---------------------------------------------------------------------------
// Controls
// ---------------------------------------------------------------------------

// SetCharacterButton(charIndex, button, action [, seconds]) -> true, or nil
//   action "press" (one press), "hold" (down for seconds), "block" (up for seconds),
//   "release" (end this button's override now)
int lua_SetCharacterButton(lua_State* L)
{
   if (!lua_input_available()) { g_lua.pushnil(L); return 1; }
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

namespace {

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

} // namespace

// GetCharacterStance(charIndex) -> "stand", "sprint", ... or nil
int lua_GetCharacterStance(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const uintptr_t unit = unit_of(arg_index(L, 1));
   const int state = unit ? stance_guarded(unit) : -1;
   if (state < 0 || state >= (int)(sizeof(kStances) / sizeof(kStances[0]))) { g_lua.pushnil(L); return 1; }
   g_lua.pushlstring(L, kStances[state], std::strlen(kStances[state]));
   return 1;
}

// GetCharacterFacing(charIndex) -> x, y, z of the unit's forward axis, or nil
int lua_GetCharacterFacing(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const uintptr_t unit = unit_of(arg_index(L, 1));
   float m[16];
   if (!unit || !holder_axes(unit, m)) { g_lua.pushnil(L); return 1; }
   g_lua.pushnumber(L, m[8]);
   g_lua.pushnumber(L, m[9]);
   g_lua.pushnumber(L, m[10]);
   return 3;
}

// ---------------------------------------------------------------------------
// Camera
// ---------------------------------------------------------------------------

namespace {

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

} // namespace

// SetCharacterCameraTrack(charIndex, track) -> true, or nil
int lua_SetCharacterCameraTrack(lua_State* L)
{
   if (!s_installed || !s_trackDeath || !s_setTrackable) { g_lua.pushnil(L); return 1; }
   const int  charIndex = arg_index(L, 1);
   const bool track     = g_lua.gettop(L) < 2 || g_lua.toboolean(L, 2);
   if (!camera_guarded(charIndex, track)) { g_lua.pushnil(L); return 1; }
   g_lua.pushboolean(L, 1);
   return 1;
}

bool lua_camera_available()
{
   return s_installed && s_trackDeath && s_setTrackable;
}

// ---------------------------------------------------------------------------
// Explosions and positions
// ---------------------------------------------------------------------------

namespace {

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

} // namespace

// CreateExplosion(class, x, y, z [, owner]) -> true, or nil
int lua_CreateExplosion(lua_State* L)
{
   if (!s_installed || !s_createExplosion) { g_lua.pushnil(L); return 1; }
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

bool lua_explosion_available()
{
   return s_installed && s_createExplosion;
}

// GetCharacterPosition(charIndex) -> x, y, z of the unit's origin (its feet), or nil
int lua_GetCharacterPosition(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const uintptr_t unit = unit_of(arg_index(L, 1));
   float m[16];
   if (!unit || !holder_axes(unit, m)) { g_lua.pushnil(L); return 1; }
   g_lua.pushnumber(L, m[12]);
   g_lua.pushnumber(L, m[13]);
   g_lua.pushnumber(L, m[14]);
   return 3;
}

// ---------------------------------------------------------------------------
// Objects: range queries, damage, pushes
// ---------------------------------------------------------------------------

namespace {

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

bool aim_guarded(uintptr_t unit, float* out)
{
   __try {
      std::memcpy(out, (const void*)(unit + kAimDir), sizeof(float) * 3);
      return true;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

uintptr_t arg_object(lua_State* L, int n)
{
   return (uintptr_t)g_lua.touserdata(L, n);
}

} // namespace

// GetObjectsInRange(x, y, z, radius [, max]) -> { object, ... }, or nil
int lua_GetObjectsInRange(lua_State* L)
{
   if (!s_installed || !s_objectsInRange) { g_lua.pushnil(L); return 1; }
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

bool lua_objects_available()
{
   return s_installed && s_objectsInRange && s_applyDamage;
}

// DamageObject(object, amount [, owner]) -> true, or nil
int lua_DamageObject(lua_State* L)
{
   if (!s_installed || !s_applyDamage) { g_lua.pushnil(L); return 1; }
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
   if (!s_installed) { g_lua.pushnil(L); return 1; }
   const uintptr_t object = arg_object(L, 1);
   const float v[3] = {arg_float(L, 2), arg_float(L, 3), arg_float(L, 4)};
   if (!object || !push_guarded(object, v, false)) { g_lua.pushnil(L); return 1; }
   g_lua.pushboolean(L, 1);
   return 1;
}

// GetCharacterAim(charIndex) -> x, y, z of where the unit is aiming, or nil
int lua_GetCharacterAim(lua_State* L)
{
   if (!s_installed) { g_lua.pushnil(L); return 1; }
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

// ---------------------------------------------------------------------------
// Launches
// ---------------------------------------------------------------------------

// LaunchCharacter(charIndex, vx, vy, vz [, thrower]) -> true, or nil
int lua_LaunchCharacter(lua_State* L)
{
   if (!s_installed || !s_fly || !s_collisionCallback) { g_lua.pushnil(L); return 1; }
   const int       charIndex = arg_index(L, 1);
   const uintptr_t unit      = unit_of(charIndex);
   if (!unit || find_victim(unit) >= 0) { g_lua.pushnil(L); return 1; }   // held: DetachCharacter first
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

bool lua_flight_available()
{
   return s_installed && s_fly && s_collisionCallback;
}

// ---------------------------------------------------------------------------
// Hit reactions
// ---------------------------------------------------------------------------

// SetCharacterHitReactions(charIndex, enabled) -> true, or nil
int lua_SetCharacterHitReactions(lua_State* L)
{
   if (!s_installed || !s_setDamageDir) { g_lua.pushnil(L); return 1; }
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

bool lua_hit_reactions_available()
{
   return s_installed && s_setDamageDir;
}

// ---------------------------------------------------------------------------
// Energy (stamina)
// ---------------------------------------------------------------------------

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

}  // namespace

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

bool lua_energy_available()
{
   return g_soldier && g_soldier->energyBar != 0 && g_addr->char_array_base && g_addr->max_chars;
}
