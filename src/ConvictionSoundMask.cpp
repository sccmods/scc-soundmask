// ConvictionSoundMask - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe:
// retail 1.04 and the Ubisoft Connect 2015 build; the addresses in comments are retail).
//
// Loud sounds drown out the noise Sam makes. For a few seconds after an explosion, enemy gunfire or an
// alarm, guards don't hear Sam's takedowns, falling bodies, gunshots, bullet impacts, breakage or
// footsteps made near it. Each kind of Sam's noise and each kind of loud sound has its own setting.
//
// How guards hear things (see notes\sound-masking.md):
//   * AActor::MakeNoise (vtable +0x314, 0x7CFA22 in every actor) builds a 0x20-byte noise record and
//     hands it to the noise signal 0x142E02C through 0x593B45 (call at 0x7CFA87). Gunfire (0x5409FA:
//     0x34 / 0x35 silenced / 0x33 / 0xDD), explosions, breakage and footsteps go this way. Record:
//     +0 instigator (the shooter), +4 source, +8 radius, +0xC event, +0x10 time, +0x14 location.
//   * Everything else is an AI event (0x3C bytes: +0 type, +8 location, +0x14 actor, +0x18 controller)
//     sent by 0x586161 (cdecl: event*, int, int, int) to every guard in range: takedowns, grabs, bashing,
//     death from above, body falls, bullet impacts / whizz, flashbangs, alarms. 68 direct calls.
//   The mod hooks the 0x7CFA87 call and the 68 broadcast calls. A masked noise is dropped (nobody hears
//   it); a loud sound is remembered (where, how far guards hear it, when).
//   A noise is masked when a remembered loud sound is younger than its hold time and the noise is within
//   Distance x the loud sound's hearing range (the largest diversion-row fRange of the five soldier
//   classes, AIManager +0x5AC) of it. A guard's silenced shot is sent as 0x33 like a loud one, so the
//   weapon is asked (IsSilenced 0x53ED04) and the silenced-gunfire (0x35) range is used.
//
// Co-op: lockstep, both PCs run the whole simulation. Every input here is simulation state (the noises
// themselves, actor positions, the level's TimeSeconds), so both PCs mask the same noises as long as
// both run the mod with the same settings (Conviction.Sync gives the guest the host's).
//
// Another mod may hook the same broadcast calls: each site's hook calls what that site called before
// (scc::ChainCall5), whichever loads first.
// Every address is checked against its expected bytes first; on any mismatch nothing is patched.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "scc.h"

using scc::g_log;
using scc::g_ini;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::ReadFloat;
using scc::CheckBytes;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR). Comments give retail 1.04
// addresses; ResolveAddresses picks the running build's (0 = unknown build).
// ---------------------------------------------------------------------------------------------
DWORD FN_Broadcast = 0;       // void __cdecl(event*, int, int, int)
DWORD FN_MakeNoise = 0;       // AActor vf+0x314
DWORD CALL_NoiseDispatch = 0; // call 0x593B45 (ecx = noise signal 0x142E02C)
DWORD FN_SignalDispatch = 0;  // bool __thiscall(signal, record*), ret 4
DWORD FN_GetAIManager = 0;    // AEAIManager* __cdecl()
DWORD FN_IsSilenced = 0;      // BOOL __thiscall(weapon)
DWORD SIG_NoiseCall = 0;      // MakeNoise: lea eax, record; mov ecx, noise signal
DWORD SIG_GunNoise = 0;       // gunfire MakeNoise arguments

void ResolveAddresses() {  //              retail 1.04   Ubisoft 2015
    FN_Broadcast = scc::VA(0x00586161, 0x00586684);
    FN_MakeNoise = scc::VA(0x007CFA22, 0x007CFDD0);
    CALL_NoiseDispatch = scc::VA(0x007CFA87, 0x007CFE35);
    FN_SignalDispatch = scc::VA(0x00593B45, 0x0063BAAE);
    FN_GetAIManager = scc::VA(0x005817C7, 0x00581D3F);
    FN_IsSilenced = scc::VA(0x0053ED04, 0x0053F433);
    SIG_NoiseCall = scc::VA(0x007CFA79, 0x007CFE27);
    SIG_GunNoise = scc::VA(0x005409E1, 0x005410F0);
}
constexpr DWORD WPN_NoiseRadius = 0x848;        // the gunfire MakeNoise radius (0x5409E1)
constexpr DWORD PAWN_Weapon = 0x664;            // the pawn's current weapon

constexpr DWORD AIM_LevelInfo = 0x130;
constexpr DWORD LI_TimeSeconds = 0x688;
constexpr DWORD AIM_Diversions = 0x5AC;         // rows of 0x38, index class*256 + event
constexpr DWORD AIM_DiversionCount = 0x5B0;
constexpr DWORD ROW_Size = 0x38;
constexpr DWORD ROW_Range = 0x0C;
constexpr int kSoldierClasses = 5;

constexpr DWORD ACTOR_Flags64 = 0x64;           // 0x100000 player pawn, 0x200000 pawn
constexpr DWORD ACTOR_Location = 0x94;
constexpr DWORD CTRL_Pawn = 0x388;              // AController.Pawn

// Every direct call to FN_Broadcast (notes\scripts\mask-re\t_bc.py), retail 1.04.
const DWORD kBroadcastCallsRetail[] = {
    0x004C09E3, 0x0052E4C4, 0x0052E4D7, 0x0052E4EA, 0x0052EADB, 0x0052EAF0, 0x0052EC88, 0x0052EC9B,
    0x0052ECAE, 0x00531966, 0x00534C71, 0x00534C92, 0x005389D8, 0x0053AC07, 0x0053AC3D, 0x0053AC50,
    0x0053AC76, 0x0053AC89, 0x0053ADF7, 0x0053AE24, 0x00540577, 0x00540593, 0x0054067E, 0x00540749,
    0x005413B2, 0x00544A90, 0x00544B02, 0x005468F1, 0x00546904, 0x00548E8B, 0x00548E9F, 0x005498A1,
    0x005498B5, 0x0054C0C7, 0x0055D30B, 0x0055D3A1, 0x0055D3B6, 0x00586B8B, 0x00586B9F, 0x00586CFE,
    0x0058DEA2, 0x0058DEBD, 0x0060C32A, 0x00628806, 0x00633C52, 0x0064F4B5, 0x00678E50, 0x00687FF6,
    0x00690E75, 0x00692B02, 0x00692BB6, 0x006EDE63, 0x00702446, 0x00704056, 0x0070406C, 0x00704095,
    0x0070484F, 0x00704863, 0x00705119, 0x0071A0F3, 0x0073D4AE, 0x00753578, 0x007537EB, 0x00755A50,
    0x00759166, 0x007595B5, 0x0075B7B0, 0x0075C092,
};
// The same calls in the Ubisoft 2015 build, in the same order (same events pushed before each).
const DWORD kBroadcastCallsUbi[] = {
    0x004C0DE0, 0x0052ECC6, 0x0052ECD9, 0x0052ECEC, 0x0052F2DD, 0x0052F2F2, 0x0052F48A, 0x0052F49D,
    0x0052F4B0, 0x00532168, 0x00535741, 0x00535762, 0x005391BA, 0x0053B33B, 0x0053B371, 0x0053B384,
    0x0053B3AA, 0x0053B3BD, 0x0053B52B, 0x0053B558, 0x00540C86, 0x00540CA2, 0x00540D8D, 0x00540E58,
    0x00541AC1, 0x00545290, 0x00545302, 0x005470CF, 0x005470E2, 0x005496A2, 0x005496B6, 0x0054A0B3,
    0x0054A0C7, 0x0054C8D6, 0x0055D9D7, 0x0055DA6D, 0x0055DA82, 0x005870C7, 0x005870DB, 0x0058723A,
    0x0058E3BC, 0x0058E3D7, 0x0060C515, 0x006289B3, 0x00633E15, 0x0064F725, 0x00679134, 0x006882DD,
    0x0069110F, 0x00692D9C, 0x00692E50, 0x006EE1FB, 0x007027CE, 0x007043B7, 0x007043CD, 0x007043F6,
    0x00704BB0, 0x00704BC4, 0x0070547A, 0x0071A417, 0x0073D806, 0x007538F2, 0x00753B65, 0x00755DDA,
    0x007594BB, 0x0075990A, 0x0075BB0A, 0x0075C3EC,
};
constexpr int kCalls = (int)_countof(kBroadcastCallsRetail);
static_assert(_countof(kBroadcastCallsUbi) == kCalls, "one Ubisoft address per retail call");
const DWORD* g_broadcastCalls = nullptr;  // the running build's list (ResolveAddresses)

struct Sig {
    const DWORD* va;
    const char* hex;     // retail 1.04
    const char* hexUbi;  // Ubisoft 2015 (rel32 / absolute operands differ), null = same as retail
    const char* what;
};
const Sig kSigs[] = {
    {&FN_Broadcast, "55 8B EC 83 EC 58 53 57 E8 59 B6 FF FF 8B D8 33", "55 8B EC 83 EC 58 53 57 E8 AE B6 FF FF 8B D8 33",
     "AI event broadcast"},
    {&FN_MakeNoise, "55 8B EC F3 0F 10 45 08 83 EC 20 57 8B D1 6A 08 33 C0 0F 2F", nullptr, "MakeNoise"},
    {&SIG_NoiseCall, "8D 45 E0 50 B9 2C E0 42 01 F3 0F 11 45 F0", "8D 45 E0 50 B9 EC F0 42 01 F3 0F 11 45 F0",
     "MakeNoise: dispatch to the noise signal"},
    {&FN_SignalDispatch, "55 8B EC 51 53 56 8B F1 FF 46 20 33 DB 33 C0 39", nullptr, "signal dispatch"},
    {&FN_GetAIManager, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "E8 65 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3",
     "AIManager accessor"},
    {&FN_IsSilenced, "56 8B F1 F6 86 54 08 00 00 10 74 05 33 C0 40 5E C3", nullptr, "IsSilenced"},
    {&SIG_GunNoise, "D9 83 48 08 00 00 8B 13 53 50", nullptr, "gunfire noise: radius = weapon +0x848, source = weapon"},
};

// ---------------------------------------------------------------------------------------------
// Sound kinds
// ---------------------------------------------------------------------------------------------
// Sam's noises that can be masked.
enum Quiet { Q_None, Q_HandToHand, Q_BodyFalls, Q_Silenced, Q_Loud, Q_Bullets, Q_Breakage, Q_Footsteps, Q_Count };
const char* const kQuietName[Q_Count] = {"", "HAND TO HAND", "BODY FALL", "SILENCED FIRE", "LOUD FIRE",
                                         "BULLET NOISE", "BREAKAGE", "FOOTSTEP"};
// Loud sounds that mask them.
enum Loud { L_None, L_Explosion, L_EnemyFire, L_Alarm, L_Count };
const char* const kLoudName[L_Count] = {"", "EXPLOSION", "ENEMY FIRE", "ALARM"};

struct Kind {
    Quiet quiet;
    Loud loud;
};

// byPlayer: the noise was made by a player pawn (the shooter, the walker).
Kind Classify(int type, bool byPlayer, bool other) {
    switch (type) {
    // Takedowns, grabs, human shield, melee, death from above, thrown guards.
    case 0xDF: case 0xE0: case 0x82: case 0x51: case 0xB0: case 0x29: case 0x2A: case 0xA7: case 0xA8: case 0xE2:
        return {Q_HandToHand, L_None};
    case 0xE4: case 0x26: case 0x27:  // body fall, guard landing close / far
        return {Q_BodyFalls, L_None};
    case 0x35:  // silenced gunfire
        return {byPlayer ? Q_Silenced : Q_None, L_None};
    case 0x34: case 0x33: case 0xDD:  // gunfire, friendly gunfire, turret gunfire
        if (byPlayer) return {Q_Loud, L_None};
        return {Q_None, other ? L_EnemyFire : L_None};
    case 0xF0: case 0xF1: case 0xF2: case 0x3A:  // bullet impact close / far, whizz, ricochet
        return {byPlayer ? Q_Bullets : Q_None, L_None};
    case 0x1A: case 0x1B:  // a shot guard crying out / dying
        return {Q_Bullets, L_None};
    case 0xDE: case 0x12: case 0xC9: case 0x9D: case 0x0F: case 0x32: case 0xC7: case 0xC8:
    case 0x13: case 0xC2: case 0xC3: case 0xC4:  // lights, windows, glass, doors, knocked objects
        return {Q_Breakage, L_None};
    case 0x08: case 0x16: case 0xE5:  // footsteps
        return {byPlayer ? Q_Footsteps : Q_None, L_None};
    case 0x31: case 0xC5: case 0xE9: case 0xEA: case 0xDC: case 0x54:  // explosions, flashbang
        return {Q_None, L_Explosion};
    case 0x0B: case 0xC6:  // alarm, car alarm
        return {Q_None, L_Alarm};
    default:
        return {Q_None, L_None};
    }
}

// ---------------------------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------------------------
struct Config {
    float distance = 0.5f;          // x the loud sound's hearing range
    bool quiet[Q_Count] = {false, true, true, true, true, true, true, true};
    float hold[L_Count] = {0.0f, 3.0f, 1.0f, 8.0f};  // seconds; 0 = that sound doesn't mask
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH];

float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void LoadConfig() {
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionSoundMask.ini", g_dir);
    g_cfg.distance = Clamp(ReadFloat("MAIN", "Distance", 0.5f), 0.0f, 4.0f);
    static const char* const kQuietKey[Q_Count] = {"", "HandToHand", "BodyFalls", "SilencedFire", "LoudFire",
                                                   "BulletNoise", "Breakage", "Footsteps"};
    for (int q = 1; q < Q_Count; ++q)
        g_cfg.quiet[q] = GetPrivateProfileIntA("Masked", kQuietKey[q], 1, g_ini) != 0;
    static const char* const kLoudKey[L_Count] = {"", "Explosions", "EnemyFire", "Alarms"};
    static const float kLoudDef[L_Count] = {0.0f, 3.0f, 1.0f, 8.0f};
    for (int l = 1; l < L_Count; ++l) g_cfg.hold[l] = Clamp(ReadFloat("Maskers", kLoudKey[l], kLoudDef[l]), 0.0f, 60.0f);
    g_cfg.log = GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0;
}

void LogSettings(const char* what) {
    Log("%s: Distance=%.2f HandToHand=%d BodyFalls=%d SilencedFire=%d LoudFire=%d BulletNoise=%d Breakage=%d "
        "Footsteps=%d Explosions=%.1f EnemyFire=%.1f Alarms=%.1f", what, g_cfg.distance, g_cfg.quiet[Q_HandToHand],
        g_cfg.quiet[Q_BodyFalls], g_cfg.quiet[Q_Silenced], g_cfg.quiet[Q_Loud], g_cfg.quiet[Q_Bullets],
        g_cfg.quiet[Q_Breakage], g_cfg.quiet[Q_Footsteps], g_cfg.hold[L_Explosion], g_cfg.hold[L_EnemyFire],
        g_cfg.hold[L_Alarm]);
}

// ---------------------------------------------------------------------------------------------
// Game reads (game thread; callers hold __try)
// ---------------------------------------------------------------------------------------------
using GetAIManagerFn = BYTE*(__cdecl*)();
inline DWORD U32(const BYTE* p, DWORD off) { return *reinterpret_cast<const DWORD*>(p + off); }

struct Vec {
    float x, y, z;
};

bool IsPlayer(const BYTE* a) { return a && (U32(a, ACTOR_Flags64) & 0x100000) != 0; }
bool IsPawn(const BYTE* a) { return a && (U32(a, ACTOR_Flags64) & 0x200000) != 0; }

using IsSilencedFn = BOOL(__thiscall*)(BYTE*);

// A gunfire noise record's source is the weapon, and its radius is the weapon's +0x848 (0x5409E1).
bool SilencedGun(BYTE* source, float radius) {
    if (!source || radius <= 0.0f || *reinterpret_cast<float*>(source + WPN_NoiseRadius) != radius) return false;
    return reinterpret_cast<IsSilencedFn>(FN_IsSilenced)(source) != 0;
}

// A gunfire event names the shooter's pawn: ask the weapon in its hands.
bool SilencedPawn(BYTE* pawn) {
    BYTE* w = pawn ? *reinterpret_cast<BYTE**>(pawn + PAWN_Weapon) : nullptr;
    return w && reinterpret_cast<IsSilencedFn>(FN_IsSilenced)(w) != 0;
}

// The largest hearing range of the five soldier classes for this event (0 if none).
float HearingRange(BYTE* aim, int type) {
    BYTE* base = *reinterpret_cast<BYTE**>(aim + AIM_Diversions);
    int count = *reinterpret_cast<int*>(aim + AIM_DiversionCount);
    float best = 0.0f;
    for (int cls = 0; base && cls < kSoldierClasses; ++cls) {
        int idx = cls * 256 + type;
        if (idx < 0 || idx >= count) continue;
        float r = *reinterpret_cast<float*>(base + idx * ROW_Size + ROW_Range);
        if (r > best && r < 1.0e6f) best = r;
    }
    return best;
}

// ---------------------------------------------------------------------------------------------
// Loud sounds heard recently (game thread only)
// ---------------------------------------------------------------------------------------------
struct Masker {
    Vec at;
    float range;  // the loud sound's hearing range, before Distance
    float time;   // level TimeSeconds
    Loud kind;
    int type;
    bool silenced;
};
Masker g_maskers[32];
int g_maskerNext = 0;
BYTE* g_level = nullptr;  // LevelInfo the list belongs to
int g_logLines = 0;
constexpr int kMaxLogLines = 400;

void Remember(BYTE* level, float now, Loud kind, int type, bool silenced, const Vec& at, float range) {
    if (level != g_level) {
        memset(g_maskers, 0, sizeof(g_maskers));
        g_level = level;
    }
    Masker& m = g_maskers[g_maskerNext];
    g_maskerNext = (g_maskerNext + 1) % (int)_countof(g_maskers);
    m = {at, range, now, kind, type, silenced};
    if (g_logLines < kMaxLogLines) {
        ++g_logLines;
        Log("%s%s 0x%02X at (%.0f, %.0f, %.0f): masks %.1f s within %.1f m", kLoudName[kind], silenced ? " (silenced)" : "",
            type, at.x, at.y, at.z, g_cfg.hold[kind], range * g_cfg.distance / 100.0f);
    }
}

// The loud sound covering a noise at `at`, or null.
const Masker* Covering(BYTE* level, float now, const Vec& at) {
    if (level != g_level) return nullptr;
    for (const Masker& m : g_maskers) {
        if (m.kind == L_None) continue;
        float age = now - m.time;
        if (age < 0.0f || age > g_cfg.hold[m.kind]) continue;  // also drops a list left from an earlier map
        float r = m.range * g_cfg.distance;
        float dx = at.x - m.at.x, dy = at.y - m.at.y, dz = at.z - m.at.z;
        if (dx * dx + dy * dy + dz * dz <= r * r) return &m;
    }
    return nullptr;
}

// One noise or event: remember it if it is loud, return true to drop it if it is masked.
// silenced: a gunfire noise from a silenced weapon.
bool Handle(int type, bool byPlayer, bool other, bool silenced, const Vec& at, float radius, const char* via) {
    Kind k = Classify(type, byPlayer, other);
    if (k.quiet == Q_None && k.loud == L_None) return false;
    BYTE* aim = reinterpret_cast<GetAIManagerFn>(FN_GetAIManager)();
    BYTE* level = aim ? *reinterpret_cast<BYTE**>(aim + AIM_LevelInfo) : nullptr;
    if (!level) return false;
    float now = *reinterpret_cast<float*>(level + LI_TimeSeconds);
    if (k.loud != L_None) {
        if (g_cfg.hold[k.loud] > 0.0f && g_cfg.distance > 0.0f) {
            // A silenced guard's shot carries as far as silenced gunfire, not loud.
            float range = HearingRange(aim, silenced ? 0x35 : type);
            if (range <= 0.0f) range = radius > 0.0f && radius < 1.0e6f ? radius : 2000.0f;
            if (silenced && radius > 0.0f && radius < range) range = radius;
            Remember(level, now, k.loud, type, silenced, at, range);
        }
        return false;
    }
    if (!g_cfg.quiet[k.quiet]) return false;
    const Masker* m = Covering(level, now, at);
    if (!m) return false;
    if (g_logLines < kMaxLogLines) {
        ++g_logLines;
        float dx = at.x - m->at.x, dy = at.y - m->at.y, dz = at.z - m->at.z;
        Log("Masked %s 0x%02X (%s) at (%.0f, %.0f, %.0f): %s%s 0x%02X %.1f m away, %.1f s ago", kQuietName[k.quiet],
            type, via, at.x, at.y, at.z, kLoudName[m->kind], m->silenced ? " (silenced)" : "", m->type,
            sqrtf(dx * dx + dy * dy + dz * dz) / 100.0f,
            now - m->time);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
using DispatchFn = BYTE(__fastcall*)(BYTE* signal, void*, BYTE* record);
using BroadcastFn = void(__cdecl*)(int* ev, int a, int b, int c);

void* g_dispatchNext = nullptr;  // FN_SignalDispatch or another mod's hook (Install)
void* g_callNext[kCalls];  // per call site: the game's broadcast, or a hook another mod put there

// MakeNoise -> noise signal.
BYTE __fastcall Hook_NoiseDispatch(BYTE* signal, void* edx, BYTE* rec) {
    bool drop = false;
    __try {
        if (rec) {
            BYTE* inst = *reinterpret_cast<BYTE**>(rec + 0x00);
            bool byPlayer = IsPlayer(inst);
            Vec at = *reinterpret_cast<Vec*>(rec + 0x14);
            int type = *reinterpret_cast<int*>(rec + 0x0C);
            float radius = *reinterpret_cast<float*>(rec + 0x08);
            bool silenced = (type == 0x33 || type == 0x34) && inst && !byPlayer &&
                            SilencedGun(*reinterpret_cast<BYTE**>(rec + 0x04), radius);
            drop = Handle(type, byPlayer, inst && !byPlayer, silenced, at, radius, "noise");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        drop = false;
    }
    if (drop) return 1;  // the dispatch result is not used by MakeNoise
    return reinterpret_cast<DispatchFn>(g_dispatchNext)(signal, edx, rec);
}

// AI event broadcast from call site i. Each site has its own thunk (below), so the chain never
// depends on return addresses.
__declspec(noinline) void Broadcast(int i, int* ev, int a, int b, int c) {
    void* next = g_callNext[i] ? g_callNext[i] : reinterpret_cast<void*>(FN_Broadcast);
    bool drop = false;
    __try {
        if (ev) {
            // Who made it: the event's controller's pawn, else its actor (a shooter, a victim, a device).
            BYTE* actor = reinterpret_cast<BYTE*>(ev[5]);
            BYTE* ctrl = reinterpret_cast<BYTE*>(ev[6]);
            BYTE* who = ctrl ? *reinterpret_cast<BYTE**>(ctrl + CTRL_Pawn) : nullptr;
            if (!who) who = actor;
            bool byPlayer = IsPlayer(who);
            Vec at = *reinterpret_cast<Vec*>(&ev[2]);
            if (at.x == 0.0f && at.y == 0.0f && at.z == 0.0f && actor)
                at = *reinterpret_cast<Vec*>(actor + ACTOR_Location);
            bool silenced = (ev[0] == 0x33 || ev[0] == 0x34) && who && !byPlayer && IsPawn(who) && SilencedPawn(who);
            drop = Handle(ev[0], byPlayer, who && !byPlayer, silenced, at, 0.0f, "event");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        drop = false;
    }
    if (!drop) reinterpret_cast<BroadcastFn>(next)(ev, a, b, c);
}

template <int I>
void __cdecl Hook_BroadcastAt(int* ev, int a, int b, int c) {
    Broadcast(I, ev, a, b, c);
}
#define SM_H4(n) &Hook_BroadcastAt<n>, &Hook_BroadcastAt<n + 1>, &Hook_BroadcastAt<n + 2>, &Hook_BroadcastAt<n + 3>
#define SM_H16(n) SM_H4(n), SM_H4(n + 4), SM_H4(n + 8), SM_H4(n + 12)
const BroadcastFn kHooks[] = {SM_H16(0), SM_H16(16), SM_H16(32), SM_H16(48), SM_H4(64)};
#undef SM_H16
#undef SM_H4
static_assert(_countof(kHooks) == kCalls, "one hook per broadcast call");

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
// Every site is a 5-byte "E8 rel32" call. ChainCall5 keeps a hook another mod put there in the chain
// (called next), whichever mod loads first, and checks and writes under the shared patch lock.
bool Install() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    ResolveAddresses();
    if (!FN_Broadcast) {
        Log("Not available on %s", scc::BuildName(build));
        return false;
    }
    bool ubi = scc::UbiLayout(build);
    static DWORD steamCalls[kCalls];
    if (build == scc::BUILD_STEAM) {
        for (int i = 0; i < kCalls; ++i) steamCalls[i] = scc::VA(0, kBroadcastCallsUbi[i]);
        g_broadcastCalls = steamCalls;
    } else g_broadcastCalls = ubi ? kBroadcastCallsUbi : kBroadcastCallsRetail;
    g_dispatchNext = reinterpret_cast<void*>(FN_SignalDispatch);
    bool ok = true;
    for (const Sig& s : kSigs) {
        if (!CheckBytes(*s.va, ubi && s.hexUbi ? s.hexUbi : s.hex)) {
            Log("Signature mismatch at %08lX (%s)", *s.va, s.what);
            ok = false;
        }
    }
    if (!ok) return false;

    void* next = nullptr;
    int r = scc::ChainCall5(CALL_NoiseDispatch, FN_SignalDispatch, reinterpret_cast<void*>(&Hook_NoiseDispatch), &next);
    if (r <= 0) {
        Log("MakeNoise dispatch call %08lX: unexpected target; nothing was changed", CALL_NoiseDispatch);
        return false;
    }
    if (r == 1) g_dispatchNext = next;
    int done = 0, chained = 0;
    for (int i = 0; i < kCalls; ++i) {
        next = nullptr;
        r = scc::ChainCall5(g_broadcastCalls[i], FN_Broadcast, reinterpret_cast<void*>(kHooks[i]), &next);
        if (r <= 0) {
            Log("Broadcast call %08lX: unexpected target; left alone", g_broadcastCalls[i]);
            continue;
        }
        if (r == 1) g_callNext[i] = next;
        ++done;
        if (g_callNext[i] != reinterpret_cast<void*>(FN_Broadcast)) ++chained;
    }
    Log("Hooks installed: MakeNoise%s, %d of %d event broadcasts (%d after a hook another mod put there)",
        g_dispatchNext != reinterpret_cast<void*>(FN_SignalDispatch) ? " (chained)" : "", done, kCalls, chained);
    return true;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    if (!IsGameProcess()) return TRUE;

    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) g_log = OpenLog(g_dir, "ConvictionSoundMask");
    LogSettings("ConvictionSoundMask 1 loaded");
    if (!Install()) Log("Unsupported game build; nothing was changed");
    return TRUE;
}

// Re-reads the INI (Conviction.Sync, game thread, outside a running co-op match). Log is start-up only.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;
    bool log = g_cfg.log;
    LoadConfig();
    g_cfg.log = log;
    LogSettings("Settings reloaded (Conviction.Sync)");
    return 1;
}
