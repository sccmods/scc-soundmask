// ConvictionSoundMask - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe 1.04).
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
//   classes, AIManager +0x5AC) of it.
//
// Co-op: lockstep, both PCs run the whole simulation. Every input here is simulation state (the noises
// themselves, actor positions, the level's TimeSeconds), so both PCs mask the same noises as long as
// both run the mod with the same settings (Conviction.Sync gives the guest the host's).
//
// Other mods: ConvictionNonLethal hooks 7 of the broadcast calls. Whichever loads second chains to the
// other's hook (a call target inside another module is kept and called).
// Every address is checked against its expected bytes first; on any mismatch nothing is patched.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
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
using scc::WriteCode;

#pragma intrinsic(_ReturnAddress)

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR)
// ---------------------------------------------------------------------------------------------
constexpr DWORD FN_Broadcast = 0x00586161;      // void __cdecl(event*, int, int, int)
constexpr DWORD FN_MakeNoise = 0x007CFA22;      // AActor vf+0x314
constexpr DWORD CALL_NoiseDispatch = 0x007CFA87; // call 0x593B45 (ecx = noise signal 0x142E02C)
constexpr DWORD FN_SignalDispatch = 0x00593B45; // bool __thiscall(signal, record*), ret 4
constexpr DWORD FN_GetAIManager = 0x005817C7;   // AEAIManager* __cdecl()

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

// Every direct call to FN_Broadcast (notes\scripts\mask-re\t_bc.py).
const DWORD kBroadcastCalls[] = {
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
constexpr int kCalls = (int)_countof(kBroadcastCalls);

struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
};
const Sig kSigs[] = {
    {FN_Broadcast, "55 8B EC 83 EC 58 53 57 E8 59 B6 FF FF 8B D8 33", "AI event broadcast"},
    {FN_MakeNoise, "55 8B EC F3 0F 10 45 08 83 EC 20 57 8B D1 6A 08 33 C0 0F 2F", "MakeNoise"},
    {0x007CFA79, "8D 45 E0 50 B9 2C E0 42 01 F3 0F 11 45 F0", "MakeNoise: dispatch to the noise signal"},
    {FN_SignalDispatch, "55 8B EC 51 53 56 8B F1 FF 46 20 33 DB 33 C0 39", "signal dispatch"},
    {FN_GetAIManager, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "AIManager accessor"},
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
};
Masker g_maskers[32];
int g_maskerNext = 0;
BYTE* g_level = nullptr;  // LevelInfo the list belongs to
int g_logLines = 0;
constexpr int kMaxLogLines = 400;

void Remember(BYTE* level, float now, Loud kind, int type, const Vec& at, float range) {
    if (level != g_level) {
        memset(g_maskers, 0, sizeof(g_maskers));
        g_level = level;
    }
    Masker& m = g_maskers[g_maskerNext];
    g_maskerNext = (g_maskerNext + 1) % (int)_countof(g_maskers);
    m = {at, range, now, kind, type};
    if (g_logLines < kMaxLogLines) {
        ++g_logLines;
        Log("%s 0x%02X at (%.0f, %.0f, %.0f): masks %.1f s within %.1f m", kLoudName[kind], type, at.x, at.y, at.z,
            g_cfg.hold[kind], range * g_cfg.distance / 100.0f);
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
bool Handle(int type, bool byPlayer, bool other, const Vec& at, float radius, const char* via) {
    Kind k = Classify(type, byPlayer, other);
    if (k.quiet == Q_None && k.loud == L_None) return false;
    BYTE* aim = reinterpret_cast<GetAIManagerFn>(FN_GetAIManager)();
    BYTE* level = aim ? *reinterpret_cast<BYTE**>(aim + AIM_LevelInfo) : nullptr;
    if (!level) return false;
    float now = *reinterpret_cast<float*>(level + LI_TimeSeconds);
    if (k.loud != L_None) {
        if (g_cfg.hold[k.loud] > 0.0f && g_cfg.distance > 0.0f) {
            float range = HearingRange(aim, type);
            if (range <= 0.0f) range = radius > 0.0f && radius < 1.0e6f ? radius : 2000.0f;
            Remember(level, now, k.loud, type, at, range);
        }
        return false;
    }
    if (!g_cfg.quiet[k.quiet]) return false;
    const Masker* m = Covering(level, now, at);
    if (!m) return false;
    if (g_logLines < kMaxLogLines) {
        ++g_logLines;
        float dx = at.x - m->at.x, dy = at.y - m->at.y, dz = at.z - m->at.z;
        Log("Masked %s 0x%02X (%s) at (%.0f, %.0f, %.0f): %s 0x%02X %.1f m away, %.1f s ago", kQuietName[k.quiet],
            type, via, at.x, at.y, at.z, kLoudName[m->kind], m->type, sqrtf(dx * dx + dy * dy + dz * dz) / 100.0f,
            now - m->time);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
using DispatchFn = BYTE(__fastcall*)(BYTE* signal, void*, BYTE* record);
using BroadcastFn = void(__cdecl*)(int* ev, int a, int b, int c);

DWORD g_dispatchNext = FN_SignalDispatch;
DWORD g_callNext[kCalls];

// MakeNoise -> noise signal.
BYTE __fastcall Hook_NoiseDispatch(BYTE* signal, void* edx, BYTE* rec) {
    bool drop = false;
    __try {
        if (rec) {
            BYTE* inst = *reinterpret_cast<BYTE**>(rec + 0x00);
            bool byPlayer = IsPlayer(inst);
            Vec at = *reinterpret_cast<Vec*>(rec + 0x14);
            drop = Handle(*reinterpret_cast<int*>(rec + 0x0C), byPlayer, inst && !byPlayer, at,
                          *reinterpret_cast<float*>(rec + 0x08), "noise");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        drop = false;
    }
    if (drop) return 1;  // the dispatch result is not used by MakeNoise
    return reinterpret_cast<DispatchFn>(g_dispatchNext)(signal, edx, rec);
}

// AI event broadcasts. The caller (return address - 5) picks the next hook in the chain.
void __cdecl Hook_Broadcast(int* ev, int a, int b, int c) {
    DWORD site = reinterpret_cast<DWORD>(_ReturnAddress()) - 5;
    DWORD next = FN_Broadcast;
    int lo = 0, hi = kCalls - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (kBroadcastCalls[mid] == site) {
            next = g_callNext[mid];
            break;
        }
        if (kBroadcastCalls[mid] < site) lo = mid + 1;
        else hi = mid - 1;
    }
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
            drop = Handle(ev[0], byPlayer, who && !byPlayer, at, 0.0f, "event");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        drop = false;
    }
    if (!drop) reinterpret_cast<BroadcastFn>(next)(ev, a, b, c);
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
DWORD CallTarget(DWORD site) {
    auto p = reinterpret_cast<const BYTE*>(site);
    if (p[0] != 0xE8) return 0;
    return site + 5 + *reinterpret_cast<const DWORD*>(p + 1);
}

// The game's own target, or a hook in another loaded module (chained).
bool Chainable(DWORD target, DWORD game) {
    if (target == game) return true;
    HMODULE owner = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(target), &owner);
    return owner && owner != GetModuleHandleA(nullptr);
}

bool PatchCall(DWORD site, const void* target) {
    BYTE b[5] = {0xE8};
    DWORD rel = reinterpret_cast<DWORD>(target) - (site + 5);
    memcpy(b + 1, &rel, 4);
    return WriteCode(site, b, 5);
}

bool Install() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    bool ok = true;
    for (const Sig& s : kSigs) {
        if (!CheckBytes(s.va, s.hex)) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    }
    DWORD t = CallTarget(CALL_NoiseDispatch);
    if (!Chainable(t, FN_SignalDispatch)) {
        Log("MakeNoise dispatch call %08lX targets %08lX, expected %08lX", CALL_NoiseDispatch, t, FN_SignalDispatch);
        ok = false;
    }
    if (!ok) return false;

    g_dispatchNext = t;
    if (!PatchCall(CALL_NoiseDispatch, reinterpret_cast<const void*>(&Hook_NoiseDispatch))) {
        Log("Could not patch the MakeNoise dispatch");
        return false;
    }
    int done = 0, chained = 0;
    for (int i = 0; i < kCalls; ++i) {
        DWORD site = kBroadcastCalls[i];
        DWORD cur = CallTarget(site);
        g_callNext[i] = FN_Broadcast;
        if (!Chainable(cur, FN_Broadcast)) {
            Log("Broadcast call %08lX targets %08lX; left alone", site, cur);
            continue;
        }
        g_callNext[i] = cur;
        if (PatchCall(site, reinterpret_cast<const void*>(&Hook_Broadcast))) {
            ++done;
            if (cur != FN_Broadcast) ++chained;
        }
    }
    Log("Hooks installed: MakeNoise%s, %d of %d event broadcasts (%d chained to another mod)",
        t != FN_SignalDispatch ? " (chained)" : "", done, kCalls, chained);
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
