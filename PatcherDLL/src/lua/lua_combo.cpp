#include "pch.h"
#include "lua_combo.hpp"
#include "lua_events.hpp"
#include "core/entity_layout.hpp"
#include "core/game_addrs.hpp"
#include "core/game_build.hpp"
#include "core/pbl_hash.hpp"
#include "core/resolve.hpp"
#include "core/x86_emit.hpp"
#include "game/Battlefront2/Source/Character.h"
#include "util/install_log.hpp"

#include <detours.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>

// See lua_combo.hpp for what this does and why.

namespace {

// ---------------------------------------------------------------------------
// Layout (Steam; every offset is read off the instructions named)
// ---------------------------------------------------------------------------

namespace melee {
constexpr uint32_t kOwner        = 0x06C; // Controllable* mOwner (Weapon: mStart 0x60, mClass 0x64,
                                          // mRenderClass 0x68); UpdateFire: MOV ESI,[ECX+0x6C]
constexpr uint32_t kCombo        = 0x114; // const Combo* m_pCombo       EnterState: MOV EAX,[EDI+0x114]
constexpr uint32_t kState        = 0x180; // ComboState m_eComboState    EnterState: MOV [EDI+0x180],EDX
constexpr uint32_t kStatePrev    = 0x184; // m_eComboStatePrev           Deselect:   MOV [ESI+0x184],EAX
constexpr uint32_t kDurationPrev = 0x18C; // m_fComboStateDurationPrev   Deselect:   MOV [ESI+0x18C],0
} // namespace melee

namespace combo {
constexpr uint32_t kStates    = 0x10; // State* m_aState        ReadConfig: MOV EAX,[EDI+0x10]
constexpr uint32_t kNumStates = 0x21; // byte m_uiNumStates     ReadConfig: CMP [EDI+0x21],BL
constexpr uint32_t kStateSize = 0x34; // sizeof(Combo::State)   ReadConfig: ADD ECX,0x34; EnterState: IMUL ESI,EDX,0x34
// State::m_uiNameHash is the State's first dword (ReadConfig compares [ECX] to the
// transition target hash).
} // namespace combo

// Combo::Attack keeps PblHash(AttackId) << 12 in its second dword: Attack::_ReadConfig
// does AND ECX,0xFFF / SHL EAX,0xC / OR ECX,EAX / MOV [EDI+4],ECX. Stride 0x10.
constexpr uint32_t kAttackIdWord  = 4;
constexpr uint32_t kAttackIdShift = 12;
constexpr uint32_t kAttackIdMask  = 0xFFFFF;

// UpdateFire keeps an ESP frame (AND ESP,-16 after its prologue). At the hit site the
// stack is back at that base: `this` at [ESP+0x1C] (MOV [ESP+0x1C],EDI at entry) and
// the current Combo::Attack* at [ESP+0x74] (MOV [ESP+0x74],ESI at the top of the
// attack loop, never written again). ESI is the victim GameObject*.
constexpr uint32_t kFireFrameThis   = 0x1C;
constexpr uint32_t kFireFrameAttack = 0x74;

// Character::mUnit is the soldier's Controllable, which sits 0x240 into the
// EntitySoldier; scripts get the entity pointer, as CharacterExitVehicle does.
constexpr uint32_t kSoldierControllable = 0x240;

constexpr uint32_t kIdleHash = 0xC301CF93; // Combo::ReadConfig creates state 0 under this
static_assert(pbl_hash("IDLE") == kIdleHash, "the engine names state 0 IDLE");

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

std::unordered_map<uint32_t, std::string> s_stateNames;  // full hash -> name
std::unordered_map<uint32_t, std::string> s_attackNames; // 20-bit id -> name

const char* state_name(uint32_t hash, char (&buf)[16])
{
   auto it = s_stateNames.find(hash);
   if (it != s_stateNames.end()) return it->second.c_str();
   std::snprintf(buf, sizeof(buf), "0x%08X", hash);
   return buf;
}

const char* attack_name(uint32_t id, char (&buf)[16])
{
   auto it = s_attackNames.find(id);
   if (it != s_attackNames.end()) return it->second.c_str();
   std::snprintf(buf, sizeof(buf), "0x%05X", id);
   return buf;
}

// PblHash::PblHash(const char*) is __thiscall, RET 4, and returns `this`.
using PblHashCtorFn = uint32_t*(__fastcall*)(uint32_t* self, void* edx, const char* s);
PblHashCtorFn s_pblHashCtor = nullptr;

// The parser hands these a string out of its own config buffer, NUL-terminated.
// No __try here: it cannot share a function with the std::string these build.
void remember_name(std::unordered_map<uint32_t, std::string>& names, uint32_t key, const char* s)
{
   if (s && *s) names.emplace(key, s);
}

uint32_t* __fastcall hash_state_name(uint32_t* self, void* /*edx*/, const char* s)
{
   uint32_t* r = s_pblHashCtor(self, nullptr, s);
   remember_name(s_stateNames, *r, s);
   return r;
}

uint32_t* __fastcall hash_attack_name(uint32_t* self, void* /*edx*/, const char* s)
{
   uint32_t* r = s_pblHashCtor(self, nullptr, s);
   remember_name(s_attackNames, *r & kAttackIdMask, s);
   return r;
}

// ---------------------------------------------------------------------------
// Characters and weapons
// ---------------------------------------------------------------------------

uintptr_t s_meleeVtable = 0;

uintptr_t character_array(int* count)
{
   *count = 0;
   if (!g_addr->char_array_base || !g_addr->max_chars) return 0;
   const uintptr_t base = *(uintptr_t*)resolve(g_addr->char_array_base);
   *count = *(int*)resolve(g_addr->max_chars);
   return base;
}

// Character index -> mUnit (the soldier's Controllable), or 0.
uintptr_t unit_of(int index)
{
   int count;
   const uintptr_t base = character_array(&count);
   if (!base || index < 0 || index >= count) return 0;
   return *(uintptr_t*)(base + (uintptr_t)index * layout::Character::kSize + layout::Character::kUnit);
}

// Controllable -> character index, or -1.
int index_of(uintptr_t unit)
{
   int count;
   const uintptr_t base = character_array(&count);
   if (!base || !unit) return -1;
   for (int i = 0; i < count; ++i)
      if (*(uintptr_t*)(base + (uintptr_t)i * layout::Character::kSize + layout::Character::kUnit) == unit)
         return i;
   return -1;
}

// The unit's first melee weapon with a combo, or 0.
uintptr_t melee_of(uintptr_t unit)
{
   if (!unit || !s_meleeVtable) return 0;
   for (int i = 0; i < 8; ++i) {
      const uintptr_t w = *(uintptr_t*)(unit + g_soldier->weaponArray + i * 4);
      if (w && *(uintptr_t*)w == s_meleeVtable && *(uintptr_t*)(w + melee::kCombo)) return w;
   }
   return 0;
}

uint32_t state_hash(uintptr_t weapon, int state)
{
   const uintptr_t c = *(uintptr_t*)(weapon + melee::kCombo);
   if (!c || state < 0 || state >= *(uint8_t*)(c + combo::kNumStates)) return 0;
   return *(uint32_t*)(*(uintptr_t*)(c + combo::kStates) + (uintptr_t)state * combo::kStateSize);
}

int state_index(uintptr_t weapon, uint32_t hash)
{
   const uintptr_t c = *(uintptr_t*)(weapon + melee::kCombo);
   if (!c) return -1;
   const uintptr_t states = *(uintptr_t*)(c + combo::kStates);
   const int       n      = *(uint8_t*)(c + combo::kNumStates);
   for (int i = 0; i < n; ++i)
      if (*(uint32_t*)(states + (uintptr_t)i * combo::kStateSize) == hash) return i;
   return -1;
}

// ---------------------------------------------------------------------------
// State tracking and forcing
// ---------------------------------------------------------------------------

struct Pending {
   uintptr_t combo; // the request is dropped if the weapon's combo changed meanwhile
   int       state;
};
std::unordered_map<uintptr_t, Pending> s_pending;   // weapon -> requested state
std::unordered_map<uintptr_t, int>     s_prevState; // weapon -> state before the current one

// Map access lives in these helpers: MSVC will not put __try in a function that
// also has to unwind STL objects (C2712), and the callers below need __try.
void set_prev(uintptr_t weapon, int state) { s_prevState[weapon] = state; }

int prev_of(uintptr_t weapon)
{
   auto it = s_prevState.find(weapon);
   return it != s_prevState.end() ? it->second : -1;
}

void queue(uintptr_t weapon, uintptr_t combo, int state) { s_pending[weapon] = Pending{combo, state}; }

bool take_pending(uintptr_t weapon, Pending* out)
{
   auto it = s_pending.find(weapon);
   if (it == s_pending.end()) return false;
   *out = it->second;
   s_pending.erase(it);
   return true;
}

using EnterStateFn = void(__fastcall*)(uintptr_t self, void* edx, int state);
using UpdateFn     = void(__fastcall*)(uintptr_t self, void* edx, float dt);
using VoidFn       = void(__fastcall*)(uintptr_t self, void* edx);
EnterStateFn s_enterState = nullptr; // Detours trampoline
UpdateFn     s_update     = nullptr; // Detours trampoline
VoidFn       s_exitState  = nullptr;
VoidFn       s_releaseDamage = nullptr;

void fire(LuaEventId id, uintptr_t weapon, void* arg1, bool unitAsArg1)
{
   const uintptr_t unit  = *(uintptr_t*)(weapon + melee::kOwner);
   const int       index = index_of(unit);
   if (index < 0) return;
   void* character = lua_event_character_from_index(index);
   if (!character) return;
   lua_event_fire(id, character, unitAsArg1 ? (void*)(unit - kSoldierControllable) : arg1);
}

void __fastcall hooked_enter_state(uintptr_t self, void* /*edx*/, int state)
{
   int prev = -1;
   __try { prev = *(int*)(self + melee::kState); } __except (EXCEPTION_EXECUTE_HANDLER) {}

   s_enterState(self, nullptr, state);

   __try {
      if (!*(uintptr_t*)(self + melee::kCombo)) return;
      set_prev(self, prev);
      fire(LuaEventId::ComboStateEnter, self, nullptr, true);
   } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// WeaponMelee::Deselect's forced transition, for a queued request.
void apply(uintptr_t self, int state)
{
   s_exitState(self, nullptr);
   hooked_enter_state(self, nullptr, state);   // through the hook, so the event fires
   *(int*)(self + melee::kStatePrev)       = *(int*)(self + melee::kState);
   *(float*)(self + melee::kDurationPrev)  = 0.0f;
   s_releaseDamage(self, nullptr);
}

void __fastcall hooked_update(uintptr_t self, void* /*edx*/, float dt)
{
   Pending p{};
   if (!s_pending.empty() && take_pending(self, &p)) {
      __try {
         const uintptr_t c = *(uintptr_t*)(self + melee::kCombo);
         if (c && c == p.combo && p.state < *(uint8_t*)(c + combo::kNumStates)) apply(self, p.state);
      } __except (EXCEPTION_EXECUTE_HANDLER) {}
   }
   s_update(self, nullptr, dt);
}

// ---------------------------------------------------------------------------
// Attack hits
// ---------------------------------------------------------------------------

bool     s_hitActive = false;
uint32_t s_hitId     = 0;

void __cdecl on_hit(const uint8_t* frame, void* victim)
{
   __try {
      const uintptr_t self   = *(const uintptr_t*)(frame + kFireFrameThis);
      const uint8_t*  attack = *(const uint8_t* const*)(frame + kFireFrameAttack);
      s_hitId     = *(const uint32_t*)(attack + kAttackIdWord) >> kAttackIdShift;
      s_hitActive = true;
      fire(LuaEventId::ComboAttackHit, self, victim, false);
   } __except (EXCEPTION_EXECUTE_HANDLER) {}
   s_hitActive = false;
}

// Replaces `MOV EAX,[ESI+0x140]` (6 bytes) right after the Deflect test in
// UpdateFire; does that load itself on the way out. Every register, EFLAGS and
// XMM0-7 come back as they were (UpdateFire keeps floats in XMM registers across
// the site).
__declspec(naked) void shim_hit()
{
   __asm {
      pushad
      pushfd
      sub    esp, 0x80
      movups [esp + 0x00], xmm0
      movups [esp + 0x10], xmm1
      movups [esp + 0x20], xmm2
      movups [esp + 0x30], xmm3
      movups [esp + 0x40], xmm4
      movups [esp + 0x50], xmm5
      movups [esp + 0x60], xmm6
      movups [esp + 0x70], xmm7
      lea    eax, [esp + 0x80 + 4 + 0x20 + 4]   // UpdateFire's ESP: xmm, flags, pushad, return
      push   esi                                // victim
      push   eax                                // frame
      call   on_hit
      add    esp, 8
      movups xmm0, [esp + 0x00]
      movups xmm1, [esp + 0x10]
      movups xmm2, [esp + 0x20]
      movups xmm3, [esp + 0x30]
      movups xmm4, [esp + 0x40]
      movups xmm5, [esp + 0x50]
      movups xmm6, [esp + 0x60]
      movups xmm7, [esp + 0x70]
      add    esp, 0x80
      popfd
      popad
      mov    eax, dword ptr [esi + 0x140]
      ret
   }
}

// ---------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------

bool match(const uint8_t* code, const char* bytes, size_t len)
{
   return std::memcmp(code, bytes, len) == 0;
}

bool guard(const uint8_t* code, uintptr_t va, const char* what, const char* bytes, size_t len)
{
   if (match(code, bytes, len)) return true;
   install_log("[LuaCombo] NOT installed: unexpected code at 0x%08X (%s)", (unsigned)va, what);
   return false;
}

// A CALL rel32 at `call` that lands on `target`.
bool is_call_to(const uint8_t* call, const void* target)
{
   if (call[0] != x86::kCall) return false;
   int32_t rel;
   std::memcpy(&rel, call + 1, 4);
   return call + 5 + rel == target;
}

struct Patch {
   uint8_t* at;
   uint8_t  orig[8];
   uint8_t  len;
};
Patch s_patches[4];
int   s_numPatches = 0;

template <class T>
void patch_call(uint8_t* p, T* target, size_t len)
{
   Patch& r = s_patches[s_numPatches++];
   r.at  = p;
   r.len = (uint8_t)len;
   std::memcpy(r.orig, p, len);
   x86::write_branch(p, x86::kCall, target, len);
}

bool s_installed = false;

} // namespace

void lua_combo_install(uintptr_t base)
{
   if (g_build != GameBuild::Steam) {
      if (g_build != GameBuild::Unknown)
         install_log("[LuaCombo] NOT installed: combo functions are mapped on Steam only");
      return;
   }
   const GameAddrs* a = g_addr;
   if (!a->combo_state_hash_call || !a->combo_attack_id_hash_call || !a->pbl_hash_ctor ||
       !a->melee_enter_state || !a->melee_exit_state || !a->melee_release_damage_data ||
       !a->melee_update || !a->melee_fire_hit_site || !a->melee_fire_this_slot ||
       !a->melee_fire_attack_slot || !a->melee_ctor_vtable_store || !a->weapon_melee_vtable ||
       !a->char_array_base || !a->max_chars || !g_soldier) {
      install_log("[LuaCombo] NOT installed: addresses missing for this build");
      return;
   }

   auto at = [&](uintptr_t va) { return static_cast<uint8_t*>(resolve(base, va)); };
   uint8_t* stateCall  = at(a->combo_state_hash_call);
   uint8_t* attackCall = at(a->combo_attack_id_hash_call);
   uint8_t* hitSite    = at(a->melee_fire_hit_site);
   void*    hashCtor   = at(a->pbl_hash_ctor);
   const uintptr_t vtable = (uintptr_t)resolve(base, a->weapon_melee_vtable);
   uint32_t storedVtable = 0;
   std::memcpy(&storedVtable, at(a->melee_ctor_vtable_store) + 2, 4);

   // PUSH EBP / MOV EBP,ESP / SUB ESP,0x30 / MOV EDX,[EBP+8]
   if (!guard(at(a->melee_enter_state), a->melee_enter_state, "WeaponMelee::EnterState",
              "\x55\x8B\xEC\x83\xEC\x30\x8B\x55\x08", 9) ||
       // PUSH ESI / MOV ESI,ECX / MOV EAX,[ESI+0xB0]
       !guard(at(a->melee_exit_state), a->melee_exit_state, "WeaponMelee::ExitState",
              "\x56\x8B\xF1\x8B\x86\xB0\x00\x00\x00", 9) ||
       // MOV EDX,ECX / CMP [EDX+0x1A8],0
       !guard(at(a->melee_release_damage_data), a->melee_release_damage_data, "WeaponMelee::ReleaseDamageData",
              "\x8B\xD1\x83\xBA\xA8\x01\x00\x00\x00", 9) ||
       // PUSH EBP / MOV EBP,ESP / MOVSS XMM0,[EBP+8] / SUB ESP,0x48
       !guard(at(a->melee_update), a->melee_update, "WeaponMelee::Update",
              "\x55\x8B\xEC\xF3\x0F\x10\x45\x08\x83\xEC\x48", 11) ||
       // MOV EAX,[ESI+0x140] / LEA EDX,[ESP+0x90], preceded by TEST AL,AL / JNZ rel32
       !guard(hitSite, a->melee_fire_hit_site, "WeaponMelee::UpdateFire hit",
              "\x8B\x86\x40\x01\x00\x00\x8D\x94\x24\x90\x00\x00\x00", 13) ||
       !guard(hitSite - 8, a->melee_fire_hit_site - 8, "WeaponMelee::UpdateFire deflect test", "\x84\xC0\x0F\x85", 4) ||
       // MOV [ESP+0x1C],EDI and MOV [ESP+0x74],ESI: the frame slots on_hit reads
       !guard(at(a->melee_fire_this_slot), a->melee_fire_this_slot, "UpdateFire this slot", "\x89\x7C\x24\x1C", 4) ||
       !guard(at(a->melee_fire_attack_slot), a->melee_fire_attack_slot, "UpdateFire attack slot",
              "\x89\x74\x24\x74", 4) ||
       // MOV DWORD [ESI],imm32 in the WeaponMelee constructor
       !guard(at(a->melee_ctor_vtable_store), a->melee_ctor_vtable_store, "WeaponMelee vtable store", "\xC7\x06", 2))
      return;
   if (storedVtable != vtable) {
      install_log("[LuaCombo] NOT installed: WeaponMelee vtable is not 0x%08X", (unsigned)a->weapon_melee_vtable);
      return;
   }
   if (!is_call_to(stateCall, hashCtor) || !is_call_to(attackCall, hashCtor)) {
      install_log("[LuaCombo] NOT installed: the combo parser's PblHash calls are not where expected");
      return;
   }

   s_pblHashCtor   = reinterpret_cast<PblHashCtorFn>(hashCtor);
   s_exitState     = reinterpret_cast<VoidFn>(at(a->melee_exit_state));
   s_releaseDamage = reinterpret_cast<VoidFn>(at(a->melee_release_damage_data));
   s_enterState    = reinterpret_cast<EnterStateFn>(at(a->melee_enter_state));
   s_update        = reinterpret_cast<UpdateFn>(at(a->melee_update));
   s_meleeVtable   = vtable;

   DetourTransactionBegin();
   DetourUpdateThread(GetCurrentThread());
   LONG r = DetourAttach(&(PVOID&)s_enterState, hooked_enter_state);
   if (r == NO_ERROR) r = DetourAttach(&(PVOID&)s_update, hooked_update);
   if (r != NO_ERROR || DetourTransactionCommit() != NO_ERROR) {
      if (r != NO_ERROR) DetourTransactionAbort();
      s_enterState = nullptr;
      s_update     = nullptr;
      install_log("[LuaCombo] NOT installed: detouring failed (%ld)", (long)r);
      return;
   }

   s_stateNames.emplace(kIdleHash, "IDLE");
   patch_call(stateCall, hash_state_name, 5);
   patch_call(attackCall, hash_attack_name, 5);
   patch_call(hitSite, shim_hit, 6);
   s_installed = true;
   install_log("[LuaCombo] installed (EnterState 0x%08X, Update 0x%08X, hit 0x%08X)",
               (unsigned)a->melee_enter_state, (unsigned)a->melee_update, (unsigned)a->melee_fire_hit_site);
}

void lua_combo_uninstall()
{
   if (!s_installed) return;
   DetourTransactionBegin();
   DetourUpdateThread(GetCurrentThread());
   DetourDetach(&(PVOID&)s_enterState, hooked_enter_state);
   DetourDetach(&(PVOID&)s_update, hooked_update);
   DetourTransactionCommit();
   while (s_numPatches) {
      const Patch& p = s_patches[--s_numPatches];
      protected_write(p.at, p.orig, p.len);
   }
   s_installed = false;
   lua_combo_reset();
}

bool lua_combo_available()
{
   return s_installed;
}

void lua_combo_reset()
{
   s_pending.clear();
   s_prevState.clear();
   s_hitActive = false;
}

// ---------------------------------------------------------------------------
// Lua
// ---------------------------------------------------------------------------

// GetCharacterComboState(charIndex) -> state, previousState
// Names as written in the .combo file; a state whose name was never seen comes
// back as its hash, "0x%08X". nil when the unit has no melee weapon with a combo.
int lua_GetCharacterComboState(lua_State* L)
{
   if (!s_installed || !g_lua.isnumber(L, 1)) { g_lua.pushnil(L); return 1; }
   __try {
      const uintptr_t w = melee_of(unit_of(g_lua.tointeger(L, 1)));
      if (!w) { g_lua.pushnil(L); return 1; }
      char buf[16];
      const char* cur = state_name(state_hash(w, *(int*)(w + melee::kState)), buf);
      g_lua.pushlstring(L, cur, std::strlen(cur));

      const int prev = prev_of(w);
      const uint32_t prevHash = prev >= 0 ? state_hash(w, prev) : 0;
      if (prevHash) {
         const char* p = state_name(prevHash, buf);
         g_lua.pushlstring(L, p, std::strlen(p));
      } else {
         g_lua.pushnil(L);
      }
      return 2;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      g_lua.pushnil(L);
      return 1;
   }
}

// SetCharacterComboState(charIndex, "STATE") -> true, or nil
// Queues the state; the weapon enters it on its next update (this frame or the
// next). Entering the state it is already in restarts it.
int lua_SetCharacterComboState(lua_State* L)
{
   if (!s_installed || !g_lua.isnumber(L, 1)) { g_lua.pushnil(L); return 1; }
   const char* name = g_lua.tolstring(L, 2, nullptr);
   if (!name || !*name) { g_lua.pushnil(L); return 1; }
   __try {
      const uintptr_t w = melee_of(unit_of(g_lua.tointeger(L, 1)));
      if (!w) { g_lua.pushnil(L); return 1; }
      const int state = state_index(w, pbl_hash(name));
      if (state < 0) { g_lua.pushnil(L); return 1; }
      queue(w, *(uintptr_t*)(w + melee::kCombo), state);
      g_lua.pushboolean(L, 1);
      return 1;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      g_lua.pushnil(L);
      return 1;
   }
}

// GetComboAttackHitId() -> the AttackId of the attack that just hit, while an
// OnComboAttackHit callback runs; nil otherwise or for an attack without one.
int lua_GetComboAttackHitId(lua_State* L)
{
   if (!s_hitActive || !s_hitId) { g_lua.pushnil(L); return 1; }
   char buf[16];
   const char* id = attack_name(s_hitId, buf);
   g_lua.pushlstring(L, id, std::strlen(id));
   return 1;
}
