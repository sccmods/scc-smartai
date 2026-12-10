// ConvictionSmartAI - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe retail 1.04
// and the Ubisoft Connect 2015 build, whose packed AI INIs hold the same tuned values; other builds: nothing is
// installed). Addresses in comments are retail 1.04 ones.
// Smarter guards, configured in ConvictionSmartAI.ini. Two parts:
//
// 1. Tuning (applied as the game reads its INIs; no UMD repacking).
//    A chained hook on FConfigFile::Read (0x43E7B0; notes\ini-overrides.md) rewrites the AI keys of NpcConfig.ini, the Npc*Config.ini /
//    NPC_*.ini class files and AiConfig.ini right after each file is parsed. Values are scaled from what the
//    file holds, so UMD edits and other INI overrides are kept and scaled too. targets.h (generated from
//    the retail UMD by tools\gen_targets.py) lists every section that defines one of the keys.
//      [Senses]   vision cone / box distances, time to spot the player, hearing ranges of every reaction,
//                 "6th sense" tracking after line of sight breaks, LKP prediction.
//      [Search]   search radii, how long guards keep searching, reaction delays, group-search join delays,
//                 chance to check behind them.
//      [Combat]   combat-propagation delay and range, suppression recovery, surprise freeze, grenade aim.
//      [Aim]      the NPC hit model (m_sNPCShootingProfile and the shooting modifiers): how soon after seeing the
//                 player shots can hit, the fastest first shot on entering combat, and how much partial cover
//                 and shadow make the player harder to hit (retail: neither counts).
//      [Reactions] per-event overrides of the reaction (diversion) table, aiconfig m_astDiversionList.
//      [Tactics]  the game's own squad coordinator (AEAIManager, per soldier class: m_GlobalAIParametersByClass,
//                 read by the per-player pass 0x5903E6 that orders flanks and charges - charge picker 0x582F8A
//                 sends AI_CHARGE_NOW 0xF7): more flankers / chargers, sooner flanks and charges, more grenades
//                 and flares, longer hunts before giving up, repositioning after a miss, heavier covering fire.
//
// 2. Squad radio (runtime). AEAIManager::Tick (vtable 0x1000B14 slot +0xA4 = 0x590886) is wrapped. Every
//    ScanInterval seconds of game time the plugin reads each guard's perception state (no game calls):
//      LevelInfo (AIManager+0x130) +0xC64/+0xC68 AI pawn list, +0x688 TimeSeconds, +0x7FC game -> +0x3C0 players.
//      pawn +0xA38 controller (ctrl+0x5D0 == pawn), ctrl+0x5E8 UEWarriorPerception (vtable 0x105094C):
//        +0xA8 bit0 events enabled, +0x568 mode (0 relaxed, 1 search, 2 combat),
//        +0xE8/+0xEC enemy-info array (0x30C each): +0xF8 actor, +0x159 awareness stage
//        (0 default, 1 investigate, 2 search, 3 approximate LKP, 4 real LKP, 5 vision), +0x04 & 0x100 visible.
//    and sends the game's own AI events through AIController::PostEvent (0x5121E3), exactly like the vanilla
//    sequence "trigger diversion" job (0x6384E6) and the vanilla radio-cut sender (0x60C75D) do:
//      Contact  - a guard who has had eyes on a player for RadioDelay seconds radios it in: up to ContactMax
//                 guards within ContactRadius who don't know where the player is get AI_HEAR_GUNFIRE at the
//                 player's position (reaction: run to an approximate LKP). With Pincer, the 2nd/3rd guard get
//                 a point to the player's left / right instead, so they come in from the sides.
//      Alert    - a guard who has been searching for RadioDelay seconds calls it in: up to AlertMax relaxed
//                 guards within AlertRadius get AI_INTERRUPTED_RADIO_CALL at his position, which [Reactions]
//                 turns into an investigation. One call per area per AlertZoneTime (no chain reaction).
//      Check-in - a guard killed while relaxed (nobody saw it) misses his check-in: CheckInTime seconds later
//                 the nearest relaxed guard within CheckInRadius gets AI_INTERRUPTED_RADIO_CALL at the body.
//      Man down - a guard killed in combat: up to ReinforceMax guards within ReinforceRadius of the body who
//                 aren't fighting yet come to the nearest player, split to his left / right.
//    A dead reporter makes no call: kill him before RadioDelay runs out and nobody hears about it.
//    Everything runs on game time in a fixed order, so both co-op peers make the same calls (lockstep), as long
//    as both have the same ConvictionSmartAI.ini.
//
// Every address is checked against its expected bytes first; on a mismatch that part is not installed.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <share.h>
#include "scc.h"

using scc::g_log;
using scc::OpenLog;
using scc::Log;
using scc::CheckBytes;
using scc::WriteCode;

namespace {

char g_dir[MAX_PATH];
char g_ini[MAX_PATH];

// Blank or unparsable -> def.
double ReadNum(const char* sec, const char* key, double def) {
    char buf[64];
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf), g_ini);
    char* end = nullptr;
    double v = strtod(buf, &end);
    return (!buf[0] || end == buf) ? def : v;
}

const char* BaseName(const char* p) {
    const char* b = p;
    for (const char* q = p; *q; ++q)
        if (*q == '\\' || *q == '/') b = q + 1;
    return b;
}

bool WriteJmp(DWORD at, const void* to) {
    BYTE j[5] = {0xE9};
    *reinterpret_cast<DWORD*>(j + 1) = reinterpret_cast<DWORD>(to) - (at + 5);
    return WriteCode(at, j, 5);
}

DWORD CallTarget(DWORD site) { return site + 5 + *reinterpret_cast<int*>(site + 1); }

// Copies `n` position-independent prologue bytes from `at` and jumps back to at+n.
void* MakeTrampoline(DWORD at, size_t n) {
    auto t = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) return nullptr;
    memcpy(t, reinterpret_cast<void*>(at), n);
    t[n] = 0xE9;
    *reinterpret_cast<DWORD*>(t + n + 1) = (at + n) - reinterpret_cast<DWORD>(t + n + 5);
    FlushInstructionCache(GetCurrentProcess(), t, 32);
    return t;
}

void FormatNum(char* out, size_t n, double v) {
    snprintf(out, n, "%.4f", v);
    char* dot = strchr(out, '.');
    if (!dot) return;
    char* e = out + strlen(out) - 1;
    while (e > dot && *e == '0') *e-- = 0;
    if (e == dot) e[1] = '0', e[2] = 0;  // keep "1950.0" float-shaped
}

// =============================================================================================
// Settings
// =============================================================================================
// Percent values: 100 = retail; < 0 = leave alone. Absolute values: < 0 = leave alone.
struct Config {
    // [Senses]
    double visionRange = 115;
    double detectionTime = 85;
    double hearingRange = 125;
    double sixthSense = 1.5;     // retail 1.5
    double lkpPrediction = 0.5;  // retail 0.1
    // [Search]
    double searchRadius = 130;
    double searchTime = 150;
    double reactionDelay = 100;
    double groupSearchDelay = 50;
    double checkBehind = 0.5;    // retail 0.3
    // [Combat]
    double propagationDelay = 60;
    double propagationRange = 200;
    double suppressRecovery = 85;
    double surpriseTime = 60;
    int grenadeUpgrade = 1;
    // [Tactics] (the native squad coordinator, aiconfig [Echelon.EAIManager])
    int flankers = 1;             // added to iNbMaxFlank of every soldier class
    int chargers = 0;             // added to iNbMaxCharge and iNbMaxALKPCharge
    double flankDelay = 60;       // iFlankDelay, fTimeToFlankWhenNoOneHasHitSam, LastStand.., fTimeToFlankAfterGrenade
    double chargeDelay = 100;     // fTimeToChargeWhenNoOneHasSeenSam(+ALKP), LastStand..
    double grenadeInterval = 75;  // grenade / flare intervals and delays
    double huntTime = 200;        // m_fTimeToGoBackToPatrol, fSearchActiveDuration
    int repositionMisses = 1;     // m_iMaxCriticalShootMisses (retail 2); < 1 = leave
    int suppressionBurst = 1;     // m_BurstTacticalSuppressFire steps up: Short -> Average -> Long
    // [Aim] (the NPC hit model, npcconfig + class files [Echelon.EAIController])
    double hitDelay = 70;         // m_fDelayBeforeICanHitSamUponVisible (retail 1.5 s, elite 1.0, thug 2.0)
    double firstShotMin = 0.5;    // floor for m_fCombatShootDelay (retail 1.0, elite 0.2)
    double coverFactor = 2;       // m_astShootingCoverageModifier factor at 60 % hidden (retail 1 = cover ignored)
    double darkFactor = 1.5;      // m_fShootingShadowModifier (retail 1 = shadow ignored)
    // [Squad]
    bool squad = true;
    double scanInterval = 0.25;
    double radioDelay = 2.5;
    double contactRadius = 3500;
    int contactMax = 4;
    double contactCooldown = 8;
    bool pincer = true;
    double pincerOffset = 500;
    double alertRadius = 2000;
    int alertMax = 2;
    double alertZoneTime = 45;
    bool checkIn = true;
    double checkInTime = 60;
    double checkInRadius = 4000;
    bool reinforce = true;        // a guard killed in combat: more guards come from farther away
    double reinforceRadius = 5000;
    int reinforceMax = 3;
    double reinforceCooldown = 10;
};
Config g_cfg;

// [Reactions] overrides: EVENT=field=value, field=value, ...
struct ReactionOverride {
    char event[64];   // with the AI_ prefix
    char fields[512];
};
constexpr int kMaxOverrides = 64;
ReactionOverride g_overrides[kMaxOverrides];
int g_numOverrides = 0;

const char* const kDefaultOverrides[][2] = {
    // The squad radio's "alert" call and a cut-off radio call (AI_INTERRUPTED_RADIO_CALL): investigate the caller's
    // position instead of a startle (retail: RT_Big, IT_None). Same shape as AI_HEAR_NPC_HURT.
    {"INTERRUPTED_RADIO_CALL",
     "eAwarenessLevelMax=AL_INVESTIGATE, eInvestigateType=IT_Interaction, eInvestigateSpeed=IS_Walk, "
     "eActionType=AT_PostInvestigate, fPostInvestigateTime=15.0"},
    // A guard dropped by a silenced shot is noticed a bit farther away (retail 500).
    {"HEAR_NPC_SHOT_DEAD", "fRange=900.0"},
    // Seeing a buddy get shot (retail 800 / 3000).
    {"SEE_NPC_GET_SHOT", "fRange=1500.0"},
    // A body hitting the floor (retail 500).
    {"HEAR_BODY_FALL", "fRange=800.0"},
    // A suppressed shot is still loud up close (retail 150 cm).
    {"HEAR_SILENCED_GUNFIRE", "fRange=500.0"},
};

bool SectionExists(const char* sec) {
    static char names[16384];
    DWORD n = GetPrivateProfileSectionNamesA(names, sizeof(names), g_ini);
    for (const char* p = names; n && *p; p += strlen(p) + 1)
        if (!_stricmp(p, sec)) return true;
    return false;
}

// No [Reactions] section: the built-in defaults. A [Reactions] section (even an empty one): only its lines.
void LoadOverrides() {
    g_numOverrides = 0;  // read again from scratch
    if (!SectionExists("Reactions")) {
        for (auto& d : kDefaultOverrides) {
            ReactionOverride& o = g_overrides[g_numOverrides++];
            snprintf(o.event, sizeof(o.event), "AI_%s", d[0]);
            strncpy_s(o.fields, d[1], _TRUNCATE);
        }
        return;
    }
    static char buf[16384];
    DWORD n = GetPrivateProfileSectionA("Reactions", buf, sizeof(buf), g_ini);
    for (const char* p = buf; n && *p && g_numOverrides < kMaxOverrides; p += strlen(p) + 1) {
        if (*p == ';' || *p == '#') continue;
        const char* eq = strchr(p, '=');
        if (!eq || eq == p) continue;
        char name[64];
        size_t len = (size_t)(eq - p);
        if (len >= sizeof(name)) continue;
        memcpy(name, p, len);
        name[len] = 0;
        while (len && (name[len - 1] == ' ' || name[len - 1] == '\t')) name[--len] = 0;
        const char* val = eq + 1;
        while (*val == ' ' || *val == '\t') ++val;
        if (!*val) continue;  // "EVENT=" with nothing: no override
        ReactionOverride& o = g_overrides[g_numOverrides++];
        snprintf(o.event, sizeof(o.event), "%s%s", _strnicmp(name, "AI_", 3) ? "AI_" : "", name);
        strncpy_s(o.fields, val, _TRUNCATE);
    }
}

// [Squad]: read by the AIManager tick wrapper at runtime, so ConvictionReload can change it.
void LoadSquad(Config& c) {
    c.squad = ReadNum("Squad", "Enable", 1) != 0;
    c.scanInterval = ReadNum("Squad", "ScanInterval", c.scanInterval);
    if (c.scanInterval < 0.05) c.scanInterval = 0.05;
    c.radioDelay = ReadNum("Squad", "RadioDelay", c.radioDelay);
    if (c.radioDelay < 0) c.radioDelay = 0;
    c.contactRadius = ReadNum("Squad", "ContactRadius", c.contactRadius);
    c.contactMax = (int)ReadNum("Squad", "ContactMax", c.contactMax);
    c.contactCooldown = ReadNum("Squad", "ContactCooldown", c.contactCooldown);
    c.pincer = ReadNum("Squad", "Pincer", 1) != 0;
    c.pincerOffset = ReadNum("Squad", "PincerOffset", c.pincerOffset);
    c.alertRadius = ReadNum("Squad", "AlertRadius", c.alertRadius);
    c.alertMax = (int)ReadNum("Squad", "AlertMax", c.alertMax);
    c.alertZoneTime = ReadNum("Squad", "AlertZoneTime", c.alertZoneTime);
    c.checkIn = ReadNum("Squad", "CheckIn", 1) != 0;
    c.checkInTime = ReadNum("Squad", "CheckInTime", c.checkInTime);
    c.checkInRadius = ReadNum("Squad", "CheckInRadius", c.checkInRadius);
    c.reinforce = ReadNum("Squad", "Reinforce", 1) != 0;
    c.reinforceRadius = ReadNum("Squad", "ReinforceRadius", c.reinforceRadius);
    c.reinforceMax = (int)ReadNum("Squad", "ReinforceMax", c.reinforceMax);
    c.reinforceCooldown = ReadNum("Squad", "ReinforceCooldown", c.reinforceCooldown);
}

void LogSquad(const char* prefix) {
    const Config& c = g_cfg;
    Log("%s[Squad] Enable=%d RadioDelay=%g Contact=%g cm x%d (cooldown %g, pincer %d @ %g cm) Alert=%g cm x%d (zone %g s) "
        "CheckIn=%d (%g s, %g cm) Reinforce=%d (%g cm x%d, cooldown %g s)",
        prefix, c.squad, c.radioDelay, c.contactRadius, c.contactMax, c.contactCooldown, c.pincer, c.pincerOffset,
        c.alertRadius, c.alertMax, c.alertZoneTime, c.checkIn, c.checkInTime, c.checkInRadius, c.reinforce,
        c.reinforceRadius, c.reinforceMax, c.reinforceCooldown);
}

void LoadConfig() {
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionSmartAI.ini", g_dir);
    Config& c = g_cfg;
    c.visionRange = ReadNum("Senses", "VisionRange", c.visionRange);
    c.detectionTime = ReadNum("Senses", "DetectionTime", c.detectionTime);
    c.hearingRange = ReadNum("Senses", "HearingRange", c.hearingRange);
    c.sixthSense = ReadNum("Senses", "SixthSense", c.sixthSense);
    c.lkpPrediction = ReadNum("Senses", "LKPPrediction", c.lkpPrediction);
    c.searchRadius = ReadNum("Search", "SearchRadius", c.searchRadius);
    c.searchTime = ReadNum("Search", "SearchTime", c.searchTime);
    c.reactionDelay = ReadNum("Search", "ReactionDelay", c.reactionDelay);
    c.groupSearchDelay = ReadNum("Search", "GroupSearchDelay", c.groupSearchDelay);
    c.checkBehind = ReadNum("Search", "CheckBehind", c.checkBehind);
    if (c.checkBehind > 1) c.checkBehind = 1;
    c.propagationDelay = ReadNum("Combat", "PropagationDelay", c.propagationDelay);
    c.propagationRange = ReadNum("Combat", "PropagationRange", c.propagationRange);
    c.suppressRecovery = ReadNum("Combat", "SuppressRecovery", c.suppressRecovery);
    c.surpriseTime = ReadNum("Combat", "SurpriseTime", c.surpriseTime);
    c.grenadeUpgrade = (int)ReadNum("Combat", "GrenadeUpgrade", c.grenadeUpgrade);
    LoadSquad(c);
    c.flankers = (int)ReadNum("Tactics", "Flankers", c.flankers);
    c.chargers = (int)ReadNum("Tactics", "Chargers", c.chargers);
    c.flankDelay = ReadNum("Tactics", "FlankDelay", c.flankDelay);
    c.chargeDelay = ReadNum("Tactics", "ChargeDelay", c.chargeDelay);
    c.grenadeInterval = ReadNum("Tactics", "GrenadeInterval", c.grenadeInterval);
    c.huntTime = ReadNum("Tactics", "HuntTime", c.huntTime);
    c.repositionMisses = (int)ReadNum("Tactics", "RepositionMisses", c.repositionMisses);
    c.suppressionBurst = (int)ReadNum("Tactics", "SuppressionBurst", c.suppressionBurst);
    c.hitDelay = ReadNum("Aim", "HitDelay", c.hitDelay);
    c.firstShotMin = ReadNum("Aim", "FirstShotMin", c.firstShotMin);
    c.coverFactor = ReadNum("Aim", "CoverFactor", c.coverFactor);
    c.darkFactor = ReadNum("Aim", "DarkFactor", c.darkFactor);
    LoadOverrides();
}

// =============================================================================================
// Value text helpers. Struct values look like "(a=1.0, b=X_Y,c=2f);" - fields are rewritten in place so the
// rest of the text (spacing, trailing ';') stays exactly as the game wrote it.
// =============================================================================================
constexpr size_t kValMax = 2048;

// Finds "name=" at a field boundary; returns the value span [*vb, *ve).
bool FindField(const char* v, const char* name, const char** vb, const char** ve) {
    size_t nl = strlen(name);
    for (const char* s = v; (s = strstr(s, name)) != nullptr; s += nl) {
        if (s != v && !(s[-1] == '(' || s[-1] == ',' || s[-1] == ' ' || s[-1] == '\t')) continue;
        const char* e = s + nl;
        while (*e == ' ' || *e == '\t') ++e;
        if (*e != '=') continue;
        ++e;
        while (*e == ' ' || *e == '\t') ++e;
        const char* end = e;
        while (*end && *end != ',' && *end != ')') ++end;
        const char* t = end;
        while (t > e && (t[-1] == ' ' || t[-1] == '\t')) --t;
        *vb = e;
        *ve = t;
        return true;
    }
    return false;
}

bool GetFieldText(const char* v, const char* name, char* out, size_t n) {
    const char *b, *e;
    if (!FindField(v, name, &b, &e)) return false;
    snprintf(out, n, "%.*s", (int)(e - b), b);
    return true;
}

bool GetFieldNum(const char* v, const char* name, double* out) {
    char t[64];
    if (!GetFieldText(v, name, t, sizeof(t))) return false;
    char* end = nullptr;
    *out = strtod(t, &end);
    return end != t;
}

bool SetFieldText(char* v, size_t cap, const char* name, const char* text) {
    const char *b, *e;
    if (!FindField(v, name, &b, &e)) return false;
    char tmp[kValMax];
    snprintf(tmp, sizeof(tmp), "%.*s%s%s", (int)(b - v), v, text, e);
    strncpy_s(v, cap, tmp, _TRUNCATE);
    return true;
}

bool SetFieldNum(char* v, size_t cap, const char* name, double x) {
    char num[32];
    FormatNum(num, sizeof(num), x);
    return SetFieldText(v, cap, name, num);
}

// Scales the listed fields; returns how many changed.
int ScaleFields(char* v, size_t cap, const char* const* names, int count, double f) {
    int n = 0;
    for (int i = 0; i < count; ++i) {
        double x;
        if (GetFieldNum(v, names[i], &x) && x != 0 && SetFieldNum(v, cap, names[i], x * f)) ++n;
    }
    return n;
}

// Plain number value ("1.5;", "2.0f", "1000.0f   ") -> replaced, keeping the text after the number.
bool ReplaceLeadingNum(char* v, size_t cap, double (*fn)(double, double), double arg) {
    char* end = nullptr;
    const char* s = v;
    while (*s == ' ' || *s == '\t') ++s;
    double x = strtod(s, &end);
    if (end == s) return false;
    if (*end == 'f' || *end == 'F') ++end;
    char num[32];
    FormatNum(num, sizeof(num), fn(x, arg));
    char tmp[kValMax];
    snprintf(tmp, sizeof(tmp), "%s%s", num, end);
    strncpy_s(v, cap, tmp, _TRUNCATE);
    return true;
}
double OpMul(double x, double f) { return x * f; }
double OpSet(double, double v) { return v; }
double OpMax(double x, double m) { return x > m ? x : m; }

// Integer struct field ("iNbMaxFlank=1") + add, written as an integer, never below 0.
bool AddIntField(char* v, size_t cap, const char* name, int add) {
    double x;
    if (!add || !GetFieldNum(v, name, &x)) return false;
    int n = (int)x + add;
    if (n < 0) n = 0;
    char num[16];
    snprintf(num, sizeof(num), "%d", n);
    return SetFieldText(v, cap, name, num);
}

// Enum value at the start of the text, stepped `steps` places up `levels` (clamped to the last one).
bool StepEnum(char* v, size_t cap, const char* const* levels, int count, int steps) {
    if (steps <= 0) return false;
    const char* s = v;
    while (*s == ' ' || *s == '\t') ++s;
    for (int i = 0; i < count; ++i) {
        size_t n = strlen(levels[i]);
        if (_strnicmp(s, levels[i], n) || isalnum((unsigned char)s[n]) || s[n] == '_') continue;
        int nxt = i + steps < count ? i + steps : count - 1;
        if (nxt == i) return false;
        char tmp[kValMax];
        snprintf(tmp, sizeof(tmp), "%.*s%s%s", (int)(s - v), v, levels[nxt], s + n);
        strncpy_s(v, cap, tmp, _TRUNCATE);
        return true;
    }
    return false;
}

// =============================================================================================
// Tuning rules
// =============================================================================================
enum Rule {
    R_VisionBox,
    R_VisionCone,
    R_DetectTimes,
    R_SearchRadius,
    R_GroupDelay,
    R_Propagation,
    R_Suppress,
    R_Surprise,
    R_Grenade,
    R_LKP,
    R_SixthSense,
    R_Backward,
    R_Diversion,
    R_ClassTactics,
    R_HuntTime,
    R_Misses,
    R_SuppressBurst,
    R_HitDelay,
    R_FirstShot,
    R_Cover,
    R_Dark,
};

struct Target {
    const char* file;
    const char* section;
    const char* key;
    Rule rule;
};
#include "targets.h"

bool Pct(double p) { return p >= 0 && p != 100; }

struct DivStats {
    int rows = 0, range = 0, delay = 0, post = 0, prop = 0, overrides = 0;
};
DivStats g_div;

// One reaction row. Returns true if changed.
bool ApplyDiversionRow(char* v, size_t cap) {
    const Config& c = g_cfg;
    char ev[64] = "", react[48] = "";
    GetFieldText(v, "eEventType", ev, sizeof(ev));
    GetFieldText(v, "eReactionType", react, sizeof(react));
    bool changed = false;
    double x;
    ++g_div.rows;
    // Hearing ranges (finite ones only; 999999 / 1e10 mean "anywhere").
    if (Pct(c.hearingRange) && !_strnicmp(ev, "AI_HEAR_", 8) && GetFieldNum(v, "fRange", &x) && x > 0 && x < 1e5) {
        SetFieldNum(v, cap, "fRange", x * c.hearingRange / 100);
        ++g_div.range;
        changed = true;
    }
    // Combat awareness propagation (retail 600 by range, 2500 by sight).
    if (Pct(c.propagationRange) && (!_stricmp(ev, "AI_PROPAGATE_AWARENESS_RANGE") ||
                                    !_stricmp(ev, "AI_PROPAGATE_AWARENESS_VISUAL")) &&
        GetFieldNum(v, "fRange", &x) && x > 0) {
        SetFieldNum(v, cap, "fRange", x * c.propagationRange / 100);
        ++g_div.prop;
        changed = true;
    }
    // Reaction delays; disruption rows are how long a gadget stuns the guard, so they stay.
    if (Pct(c.reactionDelay) && _stricmp(react, "RT_Disruption")) {
        static const char* const kDelay[] = {"fMinDelay", "fMaxDelay"};
        if (ScaleFields(v, cap, kDelay, 2, c.reactionDelay / 100)) {
            ++g_div.delay;
            changed = true;
        }
    }
    // How long the guard keeps looking around after an investigation.
    if (Pct(c.searchTime)) {
        static const char* const kPost[] = {"fPostInvestigateTime"};
        if (ScaleFields(v, cap, kPost, 1, c.searchTime / 100)) {
            ++g_div.post;
            changed = true;
        }
    }
    // Explicit per-event values win.
    for (int i = 0; i < g_numOverrides; ++i) {
        const ReactionOverride& o = g_overrides[i];
        if (_stricmp(o.event, ev)) continue;
        char list[512];
        strncpy_s(list, o.fields, _TRUNCATE);
        char* ctx = nullptr;
        for (char* tok = strtok_s(list, ",", &ctx); tok; tok = strtok_s(nullptr, ",", &ctx)) {
            while (*tok == ' ' || *tok == '\t') ++tok;
            char* eq = strchr(tok, '=');
            if (!eq) continue;
            *eq = 0;
            char* name = tok;
            char* val = eq + 1;
            for (char* t = eq - 1; t >= name && (*t == ' ' || *t == '\t'); --t) *t = 0;
            while (*val == ' ' || *val == '\t') ++val;
            for (char* t = val + strlen(val) - 1; t >= val && (*t == ' ' || *t == '\t'); --t) *t = 0;
            if (SetFieldText(v, cap, name, val)) changed = true;
            else Log("  [Reactions] %s: field %s not in the row; skipped", o.event + 3, name);
        }
        ++g_div.overrides;
    }
    return changed;
}

// Applies one rule to one value. Returns true if the text changed.
bool ApplyRule(Rule r, char* v, size_t cap) {
    const Config& c = g_cfg;
    switch (r) {
    case R_VisionBox: {
        if (!Pct(c.visionRange)) return false;
        static const char* const k[] = {"fDefaultLength", "fSearchLength"};
        return ScaleFields(v, cap, k, 2, c.visionRange / 100) > 0;
    }
    case R_VisionCone: {
        if (!Pct(c.visionRange)) return false;
        static const char* const k[] = {"fDefaultDistance", "fSearchDistance"};
        return ScaleFields(v, cap, k, 2, c.visionRange / 100) > 0;
    }
    case R_DetectTimes: {
        if (!Pct(c.detectionTime)) return false;
        // Out of combat and post-combat only; combat detection is already near-instant.
        static const char* const k[] = {"fMinTime", "fMaxTime", "fMinPostCombatTime", "fMaxPostCombatTime"};
        return ScaleFields(v, cap, k, 4, c.detectionTime / 100) > 0;
    }
    case R_SearchRadius:
        return Pct(c.searchRadius) && ReplaceLeadingNum(v, cap, OpMul, c.searchRadius / 100);
    case R_GroupDelay:
        return Pct(c.groupSearchDelay) && ReplaceLeadingNum(v, cap, OpMul, c.groupSearchDelay / 100);
    case R_Propagation:
        return Pct(c.propagationDelay) && ReplaceLeadingNum(v, cap, OpMul, c.propagationDelay / 100);
    case R_Suppress:
        return Pct(c.suppressRecovery) && ReplaceLeadingNum(v, cap, OpMul, c.suppressRecovery / 100);
    case R_Surprise:
        return Pct(c.surpriseTime) && ReplaceLeadingNum(v, cap, OpMul, c.surpriseTime / 100);
    case R_Grenade: {
        if (c.grenadeUpgrade <= 0) return false;
        static const char* const lv[] = {"eThrowPrecision_Low", "eThrowPrecision_Medium", "eThrowPrecision_High"};
        int cur = -1;
        for (int i = 0; i < 3; ++i)
            if (!_strnicmp(v, lv[i], strlen(lv[i])) && !isalnum((unsigned char)v[strlen(lv[i])])) cur = i;
        if (cur < 0) return false;
        int nxt = cur + c.grenadeUpgrade;
        if (nxt > 2) nxt = 2;
        if (nxt == cur) return false;
        char tmp[kValMax];
        snprintf(tmp, sizeof(tmp), "%s%s", lv[nxt], v + strlen(lv[cur]));
        strncpy_s(v, cap, tmp, _TRUNCATE);
        return true;
    }
    case R_LKP:
        return c.lkpPrediction >= 0 && ReplaceLeadingNum(v, cap, OpSet, c.lkpPrediction);
    case R_SixthSense:
        return c.sixthSense >= 0 && ReplaceLeadingNum(v, cap, OpSet, c.sixthSense);
    case R_Backward:
        return c.checkBehind >= 0 && ReplaceLeadingNum(v, cap, OpSet, c.checkBehind);
    case R_Diversion:
        return ApplyDiversionRow(v, cap);
    case R_ClassTactics: {
        // One row per soldier class (None, Thug, Merc, Elite, SplinterCell): AEAIManager+0x6B4, 0x5C bytes each,
        // read by the per-player coordinator 0x5903E6 (flank / charge orders, grenades, flares).
        bool ch = false;
        ch |= AddIntField(v, cap, "iNbMaxFlank", c.flankers);
        ch |= AddIntField(v, cap, "iNbMaxCharge", c.chargers);
        ch |= AddIntField(v, cap, "iNbMaxALKPCharge", c.chargers);
        if (Pct(c.flankDelay)) {
            static const char* const k[] = {"iFlankDelay", "fTimeToFlankWhenNoOneHasHitSam",
                                            "fLastStandTimeToFlankWhenNoOneHasHitSam", "fTimeToFlankAfterGrenade"};
            ch |= ScaleFields(v, cap, k, 4, c.flankDelay / 100) > 0;
        }
        if (Pct(c.chargeDelay)) {
            static const char* const k[] = {"fTimeToChargeWhenNoOneHasSeenSam", "fTimeToChargeWhenNoOneHasSeenSamALKP",
                                            "fLastStandTimeToChargeWhenNoOneHasSeenSam"};
            ch |= ScaleFields(v, cap, k, 3, c.chargeDelay / 100) > 0;
        }
        if (Pct(c.grenadeInterval)) {
            static const char* const k[] = {"fGrenadeThrowInterval", "fGrenadeThrowDelay", "fFlareThrowInterval",
                                            "fFlareThrowDelay", "fTimeToThrowFlareAfterGrenade"};
            ch |= ScaleFields(v, cap, k, 5, c.grenadeInterval / 100) > 0;
        }
        if (Pct(c.huntTime)) {
            static const char* const k[] = {"fSearchActiveDuration"};
            ch |= ScaleFields(v, cap, k, 1, c.huntTime / 100) > 0;
        }
        return ch;
    }
    case R_HuntTime:
        return Pct(c.huntTime) && ReplaceLeadingNum(v, cap, OpMul, c.huntTime / 100);
    case R_Misses: {
        if (c.repositionMisses < 1) return false;
        char* end = nullptr;
        long cur = strtol(v, &end, 10);
        if (end == v || cur == c.repositionMisses) return false;
        char tmp[kValMax];
        snprintf(tmp, sizeof(tmp), "%d%s", c.repositionMisses, end);
        strncpy_s(v, cap, tmp, _TRUNCATE);
        return true;
    }
    case R_SuppressBurst: {
        static const char* const lv[] = {"eBurstType_Short", "eBurstType_Average", "eBurstType_Long"};
        return StepEnum(v, cap, lv, 3, c.suppressionBurst);
    }
    case R_HitDelay: {
        // Shots before this (after the player becomes visible) are deliberate misses.
        if (!Pct(c.hitDelay)) return false;
        static const char* const k[] = {"m_fDelayBeforeICanHitSamUponVisible"};
        return ScaleFields(v, cap, k, 1, c.hitDelay / 100) > 0;
    }
    case R_FirstShot:
        return c.firstShotMin >= 0 && ReplaceLeadingNum(v, cap, OpMax, c.firstShotMin);
    case R_Cover: {
        // One row per coverage step (m_fAmplitude = % of the player hidden). Factor > 1 = fewer hits.
        double amp;
        if (c.coverFactor < 0 || c.coverFactor == 1 || !GetFieldNum(v, "m_fAmplitude", &amp)) return false;
        if (amp > 100) amp = 100;
        double f = 1 + (c.coverFactor - 1) * amp / 60;
        static const char* const k[] = {"m_fFactor"};
        return amp > 0 && ScaleFields(v, cap, k, 1, f) > 0;
    }
    case R_Dark:
        return c.darkFactor >= 0 && ReplaceLeadingNum(v, cap, OpSet, c.darkFactor);
    }
    return false;
}

// =============================================================================================
// Config cache access (FConfigFile::Read hook)
// =============================================================================================
// Exe addresses: scc::VA(retail 1.04, Ubisoft Connect); 0 on any other build (DllMain then installs nothing).
const DWORD FN_ConfigFileRead = scc::VA(0x0043E7B0, 0x0043F072);  // void __thiscall(FConfigFile*, const char* name, FFileManager*)
const DWORD FN_MapFind = scc::VA(0x0043DD0E, 0x0043E85B);         // FConfigFile* __thiscall(TMap<FString,FConfigFile>*, FString*)
const DWORD VA_GConfig = scc::VA(0x013A0FE0, 0x013A20A0);
const DWORD VA_GConfig2 = scc::VA(0x013A0FE4, 0x013A20A4);
const DWORD VT_ConfigCacheIni = scc::VA(0x00F40534, 0x00F40574);  // TConfigCacheIni<char>
constexpr DWORD CFG_Files = 0x4;
constexpr DWORD FILE_Dirty = 0x18;
constexpr DWORD PAIR_Size = 0x34;
constexpr DWORD PAIR_Key = 0x4;
constexpr DWORD PAIR_Value = 0x1C;
constexpr DWORD VF_GetSectionPrivate = 0x28;
constexpr DWORD VF_SetString = 0x3C;
constexpr DWORD VF_SetArray = 0x40;

struct FakeStr {  // read-only view laid out like FString (0x14 bytes)
    const char* data;
    int num;
    int max;
    int pad0, pad1;
};
static_assert(sizeof(FakeStr) == 0x14, "FString size");
struct FakeArray {
    FakeStr* data;
    int num;
    int max;
};

FakeStr Str(const char* s) {
    FakeStr f{};
    f.data = s;
    f.num = f.max = (int)strlen(s) + 1;
    return f;
}

inline void** VT(void* obj) { return *reinterpret_cast<void***>(obj); }

using MapFindFn = void*(__thiscall*)(void* map, FakeStr* key);
using GetSectionFn = BYTE*(__thiscall*)(void* cfg, const char* sec, int force, int isConst, const char* file);
using SetStringFn = void(__thiscall*)(void* cfg, const char* sec, const char* key, const char* val, const char* file);
using SetArrayFn = void(__thiscall*)(void* cfg, const char* sec, const char* key, FakeArray* vals, const char* file);

const char* StrData(BYTE* fstr) {
    const char* d = *reinterpret_cast<const char**>(fstr);
    int num = *reinterpret_cast<int*>(fstr + 4);
    return (num && d) ? d : "";
}

void* OwningCache(void* file, const char* name) {
    const DWORD globals[2] = {VA_GConfig, VA_GConfig2};
    for (DWORD g : globals) {
        void* cfg = *reinterpret_cast<void**>(g);
        if (!cfg || *reinterpret_cast<DWORD*>(cfg) != VT_ConfigCacheIni) continue;
        FakeStr key = Str(name);
        void* found = reinterpret_cast<MapFindFn>(FN_MapFind)(static_cast<BYTE*>(cfg) + CFG_Files, &key);
        if (found == file) return cfg;
    }
    return nullptr;
}

// One key's values. A single global, freed by Clear() (also after a fault, when no destructor would run).
struct ValueList {
    char key[96];
    int n = 0;
    char* v[512];
    void Clear() {
        for (int i = 0; i < n; ++i) free(v[i]);
        n = 0;
    }
};
ValueList g_vals;
FakeStr* g_strs = nullptr;  // SetArray argument, freed right after use (or after a fault)

// Copies every value of sec/key (case-insensitive key; the exact spelling is kept for the write).
bool CollectValues(void* cfg, const char* sec, const char* key, const char* file, ValueList& out) {
    out.Clear();
    strncpy_s(out.key, key, _TRUNCATE);
    BYTE* map = reinterpret_cast<GetSectionFn>(VT(cfg)[VF_GetSectionPrivate / 4])(cfg, sec, 0, 1, file);
    if (!map) return false;
    BYTE* pairs = *reinterpret_cast<BYTE**>(map);
    int num = *reinterpret_cast<int*>(map + 4);
    for (int i = 0; i < num && out.n < 512; ++i) {
        BYTE* pr = pairs + i * PAIR_Size;
        if (_stricmp(StrData(pr + PAIR_Key), key)) continue;
        strncpy_s(out.key, StrData(pr + PAIR_Key), _TRUNCATE);
        out.v[out.n] = static_cast<char*>(malloc(kValMax));
        if (!out.v[out.n]) break;
        strncpy_s(out.v[out.n], kValMax, StrData(pr + PAIR_Value), _TRUNCATE);
        ++out.n;
    }
    return out.n > 0;
}

const char* RuleName(Rule r) {
    static const char* const n[] = {"VisionRange", "VisionRange", "DetectionTime", "SearchRadius", "GroupSearchDelay",
                                    "PropagationDelay", "SuppressRecovery", "SurpriseTime", "GrenadeUpgrade",
                                    "LKPPrediction", "SixthSense", "CheckBehind", "Reactions", "Tactics",
                                    "HuntTime", "RepositionMisses", "SuppressionBurst", "HitDelay",
                                    "FirstShotMin", "CoverFactor", "DarkFactor"};
    return (unsigned)r < sizeof(n) / sizeof(n[0]) ? n[r] : "?";
}

void ApplyTargets(void* file, const char* name) {
    const char* base = BaseName(name);
    void* cfg = nullptr;
    bool looked = false;
    int& dirty = *reinterpret_cast<int*>(static_cast<BYTE*>(file) + FILE_Dirty);
    int wasDirty = dirty;
    for (const Target& t : kTargets) {
        if (_stricmp(base, t.file)) continue;
        if (!looked) {
            looked = true;
            cfg = OwningCache(file, name);
            if (!cfg) Log("%s loaded, but no config cache owns it under that name; edits not applied", name);
        }
        if (!cfg) return;
        ValueList& vals = g_vals;
        if (!CollectValues(cfg, t.section, t.key, name, vals)) continue;
        if (t.rule == R_Diversion) g_div = DivStats();
        int changed = 0;
        char first[kValMax] = "", firstNew[kValMax] = "";
        for (int i = 0; i < vals.n; ++i) {
            char before[kValMax];
            strncpy_s(before, vals.v[i], _TRUNCATE);
            if (!ApplyRule(t.rule, vals.v[i], kValMax)) continue;
            if (!strcmp(before, vals.v[i])) continue;
            if (!changed++) {
                strncpy_s(first, before, _TRUNCATE);
                strncpy_s(firstNew, vals.v[i], _TRUNCATE);
            }
        }
        if (!changed) continue;
        if (vals.n == 1) {
            reinterpret_cast<SetStringFn>(VT(cfg)[VF_SetString / 4])(cfg, t.section, vals.key, vals.v[0], name);
        } else {
            g_strs = static_cast<FakeStr*>(calloc(vals.n, sizeof(FakeStr)));
            if (!g_strs) continue;
            for (int i = 0; i < vals.n; ++i) g_strs[i] = Str(vals.v[i]);
            FakeArray arr{g_strs, vals.n, vals.n};
            reinterpret_cast<SetArrayFn>(VT(cfg)[VF_SetArray / 4])(cfg, t.section, vals.key, &arr, name);
            free(g_strs);
            g_strs = nullptr;
        }
        if (t.rule == R_Diversion) {
            Log("%s [%s] %s: %d of %d rows changed (hearing range %d, propagation range %d, delays %d, search "
                "time %d, [Reactions] %d)",
                t.file, t.section, vals.key, changed, vals.n, g_div.range, g_div.prop, g_div.delay, g_div.post,
                g_div.overrides);
        } else if (vals.n == 1) {
            Log("%s [%s] %s=%s (was %s) <- %s", t.file, t.section, vals.key, firstNew, first, RuleName(t.rule));
        } else {
            Log("%s [%s] %s: %d of %d values <- %s; first: %s -> %s", t.file, t.section, vals.key, changed, vals.n,
                RuleName(t.rule), first, firstNew);
        }
    }
    g_vals.Clear();
    dirty = wasDirty;  // never write the merged INI back to disk
}

using ReadFn = void(__fastcall*)(void* file, void* edx, const char* name, void* fm);
ReadFn g_origRead;
volatile LONG g_depth = 0;

void __fastcall Hook_Read(void* file, void* edx, const char* name, void* fm) {
    g_origRead(file, edx, name, fm);
    if (!name) return;
    if (InterlockedIncrement(&g_depth) == 1) {
        int* dirty = reinterpret_cast<int*>(static_cast<BYTE*>(file) + FILE_Dirty);
        int wasDirty = 0;
        bool haveDirty = false;
        __try {
            wasDirty = *dirty;
            haveDirty = true;
            ApplyTargets(file, name);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("%s: applying edits faulted (code %08lX)", name, GetExceptionCode());
            // ApplyTargets did not finish: restore the dirty flag (so the game never writes the merged INI
            // to disk) and free what it had allocated.
            if (haveDirty) *dirty = wasDirty;
            g_vals.Clear();
            free(g_strs);
            g_strs = nullptr;
        }
    }
    InterlockedDecrement(&g_depth);
}

bool CheckConfigCode() {
    const DWORD* vt = reinterpret_cast<const DWORD*>(VT_ConfigCacheIni);
    __try {
        if (vt[VF_GetSectionPrivate / 4] != scc::VA(0x0043EFCC, 0x0043F86F) ||
            vt[VF_SetString / 4] != scc::VA(0x0043F0B1, 0x0043F954) ||
            vt[VF_SetArray / 4] != scc::VA(0x0043F3E7, 0x0043FC8A))
            return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (scc::UbiLayout())
        return CheckBytes(FN_MapFind, "53 56 8B D9 8B 73") &&
               CheckBytes(scc::VA(0, 0x0043F48F), "8D 7E 04 50 8B CF E8 C1 F3 FF FF") &&  // Find: map at cache+4, MapFind
               CheckBytes(scc::VA(0, 0x0043F537), "E8 36 FB FF FF") &&                     // Find calls Read
               CheckBytes(scc::VA(0, 0x0043F2FD), "C2 08 00") &&                           // Read: ret 8
               CheckBytes(scc::VA(0, 0x00445E0C), "A3 A0 20 3A 01");                       // GConfig store
    return CheckBytes(FN_MapFind, "53 56 8B D9 8B 73") &&
           CheckBytes(0x0043EBEC, "8D 7E 04 50 8B CF E8 17 F1 FF FF") &&  // Find: map at cache+4, MapFind
           CheckBytes(0x0043EC94, "E8 17 FB FF FF") &&                     // Find calls Read
           CheckBytes(0x0043EA3B, "C2 08 00") &&                           // Read: ret 8
           CheckBytes(0x0044552D, "A3 E0 0F 3A 01");                       // GConfig store
}

bool InstallReadHook() {
    BYTE* at = reinterpret_cast<BYTE*>(FN_ConfigFileRead);
    if (at[0] == 0xE9) {
        DWORD prev = CallTarget(FN_ConfigFileRead);
        g_origRead = reinterpret_cast<ReadFn>(prev);
        Log("FConfigFile::Read already hooked (-> %08lX); chaining", prev);
    } else {
        if (!CheckBytes(FN_ConfigFileRead, "55 8D 6C 24 90 81 EC 94 00 00 00 53 89 4D 68 E8")) {
            Log("FConfigFile::Read at %08lX has unexpected bytes", FN_ConfigFileRead);
            return false;
        }
        g_origRead = reinterpret_cast<ReadFn>(MakeTrampoline(FN_ConfigFileRead, 5));
        if (!g_origRead) return false;
    }
    return WriteJmp(FN_ConfigFileRead, &Hook_Read);
}

// =============================================================================================
// Squad radio
// =============================================================================================
const DWORD VT_AIManager = scc::VA(0x01000B14, 0x01000B4C);       // AEAIManager ([LevelInfo+0x11B8], "EchelonLevelInfo" in older notes)
constexpr DWORD SLOT_Tick = 0xA4;
const DWORD FN_AIManagerTick = scc::VA(0x00590886, 0x00590DA0);   // UBOOL __thiscall(float DeltaTime, int TickType), ret 8
const DWORD VT_LevelInfo = scc::VA(0x01000FB4, 0x01000FEC);       // AEchelonLevelInfo
const DWORD VT_WarriorPerception = scc::VA(0x0105094C, 0x010509B4);
const DWORD VT_UndercoverPerception = scc::VA(0x01050B04, 0x01050B6C);  // UEUndercoverPerception : UEWarriorPerception (same layout)
const DWORD FN_PostEvent = scc::VA(0x005121E3, 0x00512976);       // bool __thiscall(controller, event*, int, int)

constexpr DWORD AIM_Level = 0x130;
constexpr DWORD LI_TimeSeconds = 0x688;
constexpr DWORD LI_Game = 0x7FC;
constexpr DWORD LI_AIPawns = 0xC64;              // TArray<pawn*>
constexpr DWORD GI_Players = 0x3C0;              // TArray<PlayerController*>
constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD ACTOR_Flags64 = 0x64;            // & 0x100000: player pawn
constexpr DWORD ACTOR_Location = 0x94;
constexpr DWORD PAWN_Flags6A = 0x6A;             // bit0: perception switched off (perception tick skips it)
constexpr DWORD PAWN_Controller = 0xA38;
constexpr DWORD CTRL_Pawn = 0x5D0;
constexpr DWORD CTRL_Perception = 0x5E8;
constexpr DWORD PER_Active = 0xA8;               // bit0: takes events (checked by 0x6384E6 and 0x6B745C)
constexpr DWORD PER_Enemies = 0xE8;              // TArray of 0x30C-byte enemy infos
constexpr DWORD PER_Mode = 0x568;
constexpr DWORD ENEMY_Size = 0x30C;
constexpr DWORD ENEMY_Flags = 0x04;              // & 0x100: in sight now
constexpr DWORD ENEMY_Actor = 0xF8;
constexpr DWORD ENEMY_Stage = 0x159;
constexpr DWORD VSLOT_IsDead = 0x2D0;

constexpr int EV_HearGunfire = 0x34;
constexpr int EV_InterruptedRadioCall = 0xFC;

struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
};
const Sig kSquadSigs[] = {
    // Same bytes on both builds (no embedded addresses).
    {FN_AIManagerTick, "55 8B EC 83 EC 34 53 8B D9 E8", "AEAIManager::Tick"},
    {scc::VA(0x00590F1E, 0x00591438), "C2 08 00", "AEAIManager::Tick ret 8"},
    {scc::VA(0x00590AAF, 0x00590FC9), "8B 8B 30 01 00 00 F3 0F 10 81 88 06 00 00", "AIManager+0x130 LevelInfo, +0x688 TimeSeconds"},
    {FN_PostEvent, "55 8B EC 8B 89 E8 05 00 00 83 EC 10", "AIController::PostEvent (+0x5E8)"},
    {scc::VA(0x006385AB, 0x0063876E), "8B 8E 68 0C 00 00", "LevelInfo+0xC68 AI pawn count"},
    {scc::VA(0x006385C1, 0x00638784), "8B 8E 64 0C 00 00", "LevelInfo+0xC64 AI pawns"},
    {scc::VA(0x006385CE, 0x00638791), "8B 81 38 0A 00 00", "pawn+0xA38 controller"},
    {scc::VA(0x006385D8, 0x0063879B), "8B 80 E8 05 00 00", "controller+0x5E8 perception"},
    {scc::VA(0x006385E2, 0x006387A5), "F6 80 A8 00 00 00 01", "perception+0xA8 bit0 active"},
    {scc::VA(0x005F452E, 0x005F46F1), "8B 81 68 05 00 00 C3", "perception+0x568 mode"},
    {scc::VA(0x006B6A00, 0x006B6EA0), "53 56 8B B1 EC 00 00 00 33 C0 85 F6 57 7E 1F 8B B9 E8 00 00 00 8D 97 F8 00 00 00 8B 1A 3B 5C 24 10 74 17 40 81 C2 0C 03 00 00",
     "perception enemy infos +0xE8, 0x30C each, +0xF8 actor"},
    {scc::VA(0x006B8FB7, 0x006B9457), "0F B6 80 59 01 00 00", "enemy info +0x159 stage"},
    {scc::VA(0x006BAD31, 0x006BB1D1), "66 F7 46 04 00 01", "enemy info +0x4 & 0x100 visible"},
    {scc::VA(0x005915DD, 0x00591AF7), "8B 81 FC 07 00 00 05 C0 03 00 00 C3", "LevelInfo+0x7FC game, +0x3C0 players"},
    {scc::VA(0x004C948D, 0x004C989E), "56 8B F1 57 8D 7E 08", "event location +0x08"},
    {scc::VA(0x0060C78B, 0x0060C976), "C7 45 98 FC 00 00 00 8B B0 D0 05 00 00 81 C6 94 00 00 00", "event 0xFC sender, ctrl+0x5D0 pawn"},
    {scc::VA(0x007E26AC, 0x007E2B72), "8B 41 14 85 C0 74 09 F7 40 64 00 00 10 00", "event+0x14 player instigator"},
};

template <class T>
T& At(BYTE* p, DWORD off) {
    return *reinterpret_cast<T*>(p + off);
}

using IsDeadFn = int(__fastcall*)(BYTE* pawn, void*);
using PostEventFn = bool(__fastcall*)(BYTE* ctrl, void*, BYTE* ev, int, int);
using TickFn = int(__fastcall*)(BYTE* self, void*, float dt, int type);
TickFn g_origTick = nullptr;

bool IsDead(BYTE* pawn) {
    auto vt = *reinterpret_cast<DWORD**>(pawn);
    return reinterpret_cast<IsDeadFn>(vt[VSLOT_IsDead / 4])(pawn, nullptr) != 0;
}

struct Vec {
    float x, y, z;
};
Vec Loc(BYTE* actor) { return *reinterpret_cast<Vec*>(actor + ACTOR_Location); }
float Dist2(const Vec& a, const Vec& b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

constexpr int kMaxGuards = 160;
constexpr int kMaxPlayers = 4;

struct Guard {
    BYTE* pawn;
    BYTE* ctrl;
    BYTE* per;
    Vec loc;
    int mode;
    bool alive;
    bool active;
    int stage;          // highest awareness stage toward any player
    BYTE* seenPlayer;   // a player in sight now (null if none)
    // history (carried across scans by pawn pointer)
    float modeSince;    // when the guard entered his current mode
    float seenSince;    // since when he has had a player in sight (-1 = not in sight)
    float lastContact;  // last time he made a contact call
    float informedUntil;// got a radio call; makes no alert calls of his own until then
    float contactUntil; // got a contact call; no new contact call to him until then
    bool alertCalled;   // made the alert call for this search episode
};

Guard g_guards[kMaxGuards];
int g_numGuards = 0;
BYTE* g_level = nullptr;
DWORD g_levelGen = 0;  // scc::LevelGen() of g_level: a new map's LevelInfo can reuse the old address
float g_nextScan = 0;
int g_scans = 0;

struct Zone {
    Vec at;
    float radius2;
    float until;
};
constexpr int kMaxZones = 16;
Zone g_zones[kMaxZones];
int g_numZones = 0;

struct CheckIn {
    Vec at;
    float due;
    int idx;
};
constexpr int kMaxCheckIns = 32;
CheckIn g_checkIns[kMaxCheckIns];
int g_numCheckIns = 0;

int g_contacts = 0, g_alerts = 0, g_checkInsSent = 0, g_reinforcements = 0;
float g_lastReinforce = -1e9f;
float g_lastNow = 0;

// Guards that died since the last scan.
struct Down {
    Vec loc;
    BYTE* pawn;
    int mode, stage, idx;
};
constexpr int kMaxDowns = 8;
Down g_downs[kMaxDowns];
int g_numDowns = 0;

// Why pawns from the AI list were not used (logged when the guard count changes, so a wrong offset shows up).
struct ScanStats {
    int pawns, noCtrl, ctrlMismatch, noPer, otherVt, accepted, alive;
    DWORD vts[4];
    int nvts;
};
ScanStats g_stats;
int g_loggedGuards = -1;
float g_loggedAt = -1e9f;
bool g_loggedEmpty = false;

void NoteVt(DWORD vt) {
    for (int i = 0; i < g_stats.nvts; ++i)
        if (g_stats.vts[i] == vt) return;
    if (g_stats.nvts < 4) g_stats.vts[g_stats.nvts++] = vt;
}

void LogStats(float now, int np) {
    const ScanStats& s = g_stats;
    bool changed = s.accepted != g_loggedGuards;
    // Guard count changes (spawns, despawns) at most every 5 s; one detailed line if nothing is found after 10 s.
    if (changed && now - g_loggedAt >= 5.0f) {
        g_loggedGuards = s.accepted;
        g_loggedAt = now;
        Log("t=%.1f: %d guards (%d alive) from %d AI pawns, %d players", now, s.accepted, s.alive, s.pawns, np);
    }
    if (!s.accepted && now >= 10.0f && !g_loggedEmpty) {
        g_loggedEmpty = true;
        Log("t=%.1f: no usable guards. AI pawns %d: no controller %d, controller->pawn mismatch %d, no perception %d, "
            "other perception class %d (vtables %08lX %08lX %08lX %08lX)",
            now, s.pawns, s.noCtrl, s.ctrlMismatch, s.noPer, s.otherVt, s.nvts > 0 ? s.vts[0] : 0,
            s.nvts > 1 ? s.vts[1] : 0, s.nvts > 2 ? s.vts[2] : 0, s.nvts > 3 ? s.vts[3] : 0);
    }
}

void ResetLevel(BYTE* level) {
    g_level = level;
    g_levelGen = scc::LevelGen();
    g_numGuards = 0;
    g_numZones = 0;
    g_numCheckIns = 0;
    g_numDowns = 0;
    g_nextScan = 0;
    g_scans = 0;
    g_lastReinforce = -1e9f;
    g_lastNow = 0;
    g_loggedGuards = -1;
    g_loggedAt = -1e9f;
    g_loggedEmpty = false;
    Log("Level %p: squad radio state reset", level);
}

bool InZone(const Vec& p, float now) {
    for (int i = 0; i < g_numZones; ++i)
        if (g_zones[i].until > now && Dist2(g_zones[i].at, p) <= g_zones[i].radius2) return true;
    return false;
}

void AddZone(const Vec& p, float radius, float now, float until) {
    int slot = -1;
    for (int i = 0; i < g_numZones && slot < 0; ++i)
        if (g_zones[i].until <= now) slot = i;
    if (slot < 0 && g_numZones < kMaxZones) slot = g_numZones++;
    if (slot < 0) {  // all live: replace the one that ends first
        slot = 0;
        for (int i = 1; i < g_numZones; ++i)
            if (g_zones[i].until < g_zones[slot].until) slot = i;
    }
    g_zones[slot] = {p, radius * radius, until};
}

void PruneZones(float now) {
    int n = 0;
    for (int i = 0; i < g_numZones; ++i)
        if (g_zones[i].until > now) g_zones[n++] = g_zones[i];
    g_numZones = n;
}

int Players(BYTE* level, BYTE** out) {
    BYTE* game = At<BYTE*>(level, LI_Game);
    if (!game) return 0;
    BYTE** pcs = At<BYTE**>(game, GI_Players);
    int n = At<int>(game, GI_Players + 4);
    int k = 0;
    for (int i = 0; pcs && i < n && i < 8 && k < kMaxPlayers; ++i) {
        BYTE* pawn = pcs[i] ? At<BYTE*>(pcs[i], PC_Pawn) : nullptr;
        if (!pawn || !(At<DWORD>(pawn, ACTOR_Flags64) & 0x100000) || IsDead(pawn)) continue;
        out[k++] = pawn;
    }
    return k;
}

BYTE* NearestPlayer(BYTE* const* players, int np, const Vec& p) {
    BYTE* best = nullptr;
    float bd = 3.4e38f;
    for (int i = 0; i < np; ++i) {
        float d = Dist2(Loc(players[i]), p);
        if (d < bd) {
            bd = d;
            best = players[i];
        }
    }
    return best;
}

bool IsPlayer(BYTE* actor, BYTE* const* players, int np) {
    for (int i = 0; i < np; ++i)
        if (players[i] == actor) return true;
    return false;
}

// Highest stage toward any player, and a player in sight.
void ReadAwareness(Guard& g, BYTE* const* players, int np) {
    g.stage = 0;
    g.seenPlayer = nullptr;
    BYTE* arr = At<BYTE*>(g.per, PER_Enemies);
    int n = At<int>(g.per, PER_Enemies + 4);
    if (!arr || n <= 0 || n > 64) return;
    for (int i = 0; i < n; ++i) {
        BYTE* e = arr + i * ENEMY_Size;
        BYTE* actor = At<BYTE*>(e, ENEMY_Actor);
        if (!actor || !IsPlayer(actor, players, np)) continue;
        int st = At<BYTE>(e, ENEMY_Stage);
        if (st > g.stage) g.stage = st;
        if ((At<WORD>(e, ENEMY_Flags) & 0x100) && !g.seenPlayer) g.seenPlayer = actor;
    }
}

bool Send(Guard& to, int type, const Vec& at, BYTE* instigator, BYTE* sourceCtrl) {
    BYTE ev[0x3C] = {};
    At<int>(ev, 0x00) = type;
    memcpy(ev + 0x08, &at, 12);
    At<BYTE*>(ev, 0x14) = instigator;  // always a living player pawn (the target resolver needs one)
    At<BYTE*>(ev, 0x18) = sourceCtrl;
    At<DWORD>(ev, 0x28) = 1 | (to.mode == 0 ? 2 : 0);
    return reinterpret_cast<PostEventFn>(FN_PostEvent)(to.ctrl, nullptr, ev, 0, 0);
}

// Up to `max` guards (nearest to `from` first) within `radius` that pass `ok`.
template <class Pred>
int PickNearest(const Vec& from, float radius, int max, int self, Pred ok, int* out) {
    int n = 0;
    float r2 = radius * radius;
    bool used[kMaxGuards] = {};
    while (n < max) {
        int best = -1;
        float bd = r2;
        for (int i = 0; i < g_numGuards; ++i) {
            if (i == self || used[i]) continue;
            Guard& g = g_guards[i];
            if (!g.alive || !g.active || !ok(g)) continue;
            float d = Dist2(g.loc, from);
            if (d <= bd) {
                bd = d;
                best = i;
            }
        }
        if (best < 0) break;
        used[best] = true;
        out[n++] = best;
    }
    return n;
}

void ContactCall(int ri, float now) {
    Guard& r = g_guards[ri];
    BYTE* player = r.seenPlayer;
    Vec p = Loc(player);
    int picks[16];
    int max = g_cfg.contactMax > 16 ? 16 : g_cfg.contactMax;
    int n = PickNearest(r.loc, (float)g_cfg.contactRadius, max, ri,
                        [&](const Guard& g) { return g.mode < 2 && g.stage < 3 && g.contactUntil <= now; }, picks);
    r.lastContact = now;
    if (!n) return;
    // Pincer: 1st guard straight at the player, then alternate left / right of the reporter -> player line.
    float dx = p.x - r.loc.x, dy = p.y - r.loc.y;
    float len = sqrtf(dx * dx + dy * dy);
    float sx = 0, sy = 0;
    if (len > 1) {
        sx = -dy / len;
        sy = dx / len;
    }
    int sent = 0;
    for (int k = 0; k < n; ++k) {
        Guard& g = g_guards[picks[k]];
        Vec at = p;
        if (g_cfg.pincer && k > 0 && len > 1) {
            float side = (k % 2) ? 1.0f : -1.0f;
            float off = (float)g_cfg.pincerOffset * (1 + (k - 1) / 2);
            at.x += sx * side * off;
            at.y += sy * side * off;
        }
        bool ok = Send(g, EV_HearGunfire, at, player, r.ctrl);
        g.contactUntil = now + 10.0f;
        g.informedUntil = now + (float)g_cfg.alertZoneTime;
        if (ok) ++sent;
        Log("  contact -> guard %p (%.0f cm away, mode %d, stage %d)%s: %s", g.pawn, sqrtf(Dist2(g.loc, r.loc)),
            g.mode, g.stage, (g_cfg.pincer && k > 0) ? (k % 2 ? " [flank right]" : " [flank left]") : "",
            ok ? "sent" : "no perception");
    }
    ++g_contacts;
    Log("Contact call #%d by guard %p at t=%.1f: player %p at (%.0f, %.0f, %.0f), %d/%d guards told", g_contacts,
        r.pawn, now, player, p.x, p.y, p.z, sent, n);
}

void AlertCall(int ri, float now, BYTE* const* players, int np) {
    Guard& r = g_guards[ri];
    r.alertCalled = true;
    if (InZone(r.loc, now)) return;  // this area already got a call
    BYTE* player = NearestPlayer(players, np, r.loc);
    if (!player) return;
    int picks[16];
    int max = g_cfg.alertMax > 16 ? 16 : g_cfg.alertMax;
    int n = PickNearest(r.loc, (float)g_cfg.alertRadius, max, ri,
                        [&](const Guard& g) { return g.mode == 0 && g.informedUntil <= now; }, picks);
    AddZone(r.loc, (float)g_cfg.alertRadius, now, now + (float)g_cfg.alertZoneTime);
    if (!n) return;
    int sent = 0;
    for (int k = 0; k < n; ++k) {
        Guard& g = g_guards[picks[k]];
        bool ok = Send(g, EV_InterruptedRadioCall, r.loc, player, r.ctrl);
        g.informedUntil = now + (float)g_cfg.alertZoneTime;
        if (ok) ++sent;
        Log("  alert -> guard %p (%.0f cm away): %s", g.pawn, sqrtf(Dist2(g.loc, r.loc)), ok ? "sent" : "no perception");
    }
    ++g_alerts;
    Log("Alert call #%d by guard %p at t=%.1f (searching for %.1f s): %d/%d guards come to (%.0f, %.0f, %.0f)",
        g_alerts, r.pawn, now, now - r.modeSince, sent, n, r.loc.x, r.loc.y, r.loc.z);
}

// Man down: a guard was killed in combat. Guards farther out (up to ReinforceRadius from the body) that aren't
// fighting yet come to the nearest player's position, split left / right of the body -> player line.
void ReinforceCall(const Vec& body, float now, BYTE* const* players, int np) {
    BYTE* player = NearestPlayer(players, np, body);
    if (!player) return;
    Vec p = Loc(player);
    int picks[16];
    int max = g_cfg.reinforceMax > 16 ? 16 : g_cfg.reinforceMax;
    int n = PickNearest(body, (float)g_cfg.reinforceRadius, max, -1,
                        [&](const Guard& g) { return g.mode < 2 && g.contactUntil <= now; }, picks);
    g_lastReinforce = now;
    if (!n) {
        Log("Man down at t=%.1f (%.0f, %.0f, %.0f): no guard out of combat within %.0f cm", now, body.x, body.y,
            body.z, g_cfg.reinforceRadius);
        return;
    }
    float dx = p.x - body.x, dy = p.y - body.y;
    float len = sqrtf(dx * dx + dy * dy);
    float sx = len > 1 ? -dy / len : 0, sy = len > 1 ? dx / len : 0;
    int sent = 0;
    for (int k = 0; k < n; ++k) {
        Guard& g = g_guards[picks[k]];
        Vec at = p;
        if (g_cfg.pincer && k > 0 && len > 1) {
            float side = (k % 2) ? 1.0f : -1.0f;
            float off = (float)g_cfg.pincerOffset * (1 + (k - 1) / 2);
            at.x += sx * side * off;
            at.y += sy * side * off;
        }
        bool ok = Send(g, EV_HearGunfire, at, player, nullptr);
        g.contactUntil = now + 10.0f;
        g.informedUntil = now + (float)g_cfg.alertZoneTime;
        if (ok) ++sent;
        Log("  reinforce -> guard %p (%.0f cm from the body, mode %d)%s: %s", g.pawn, sqrtf(Dist2(g.loc, body)), g.mode,
            (g_cfg.pincer && k > 0) ? (k % 2 ? " [flank right]" : " [flank left]") : "", ok ? "sent" : "no perception");
    }
    ++g_reinforcements;
    Log("Man down #%d at t=%.1f (%.0f, %.0f, %.0f): %d/%d reinforcements sent to player %p", g_reinforcements, now,
        body.x, body.y, body.z, sent, n, player);
}

void RunCheckIns(float now, BYTE* const* players, int np) {
    int keep = 0;
    for (int i = 0; i < g_numCheckIns; ++i) {
        CheckIn c = g_checkIns[i];
        if (c.due > now) {
            g_checkIns[keep++] = c;
            continue;
        }
        if (InZone(c.at, now)) {
            Log("Check-in for the guard killed at (%.0f, %.0f, %.0f) skipped: that area is already alerted", c.at.x,
                c.at.y, c.at.z);
            continue;
        }
        BYTE* player = NearestPlayer(players, np, c.at);
        int pick = -1;
        int n = player ? PickNearest(c.at, (float)g_cfg.checkInRadius, 1, -1,
                                     [&](const Guard& g) { return g.mode == 0 && g.informedUntil <= now; }, &pick)
                       : 0;
        if (!n) {
            Log("Check-in for the guard killed at (%.0f, %.0f, %.0f): nobody relaxed within %.0f cm", c.at.x, c.at.y,
                c.at.z, g_cfg.checkInRadius);
            continue;
        }
        Guard& g = g_guards[pick];
        bool ok = Send(g, EV_InterruptedRadioCall, c.at, player, nullptr);
        g.informedUntil = now + (float)g_cfg.alertZoneTime;
        AddZone(c.at, (float)g_cfg.alertRadius, now, now + (float)g_cfg.alertZoneTime);
        ++g_checkInsSent;
        Log("Check-in #%d at t=%.1f: guard %p (%.0f cm away) goes to check on the missing guard at (%.0f, %.0f, %.0f): %s",
            g_checkInsSent, now, g.pawn, sqrtf(Dist2(g.loc, c.at)), c.at.x, c.at.y, c.at.z, ok ? "sent" : "no perception");
    }
    g_numCheckIns = keep;
}

// A death counts as witnessed only if another living guard near the body has a player in sight right now.
// The victim's own "in sight" flag is not used: during a takedown the player is next to him, so his close-range
// sense sees the player even when the kill is silent and from behind.
bool Witnessed(const Down& d) {
    float r2 = (float)(g_cfg.reinforceRadius * g_cfg.reinforceRadius);
    for (int i = 0; i < g_numGuards; ++i) {
        const Guard& g = g_guards[i];
        if (g.pawn == d.pawn || !g.alive || !g.active || !g.seenPlayer) continue;
        if (Dist2(g.loc, d.loc) <= r2) return true;
    }
    return false;
}

void HandleDeaths(float now, BYTE* const* players, int np) {
    static const char* const kMode[] = {"relaxed", "suspicious", "hunting/fighting"};
    for (int k = 0; k < g_numDowns; ++k) {
        const Down& d = g_downs[k];
        const char* mode = (unsigned)d.mode < 3 ? kMode[d.mode] : "?";
        if (Witnessed(d)) {
            // Man down: someone saw it (or is looking at the player) and calls it in.
            if (d.mode == 2 && g_cfg.reinforce && g_cfg.reinforceMax > 0 &&
                now - g_lastReinforce >= g_cfg.reinforceCooldown)
                ReinforceCall(d.loc, now, players, np);
            else
                Log("Guard %p killed at t=%.1f (%s) in view of another guard", d.pawn, now, mode);
            continue;
        }
        // Nobody saw it: no call now; he misses his check-in later.
        if (!g_cfg.checkIn || g_numCheckIns >= kMaxCheckIns) {
            Log("Guard %p killed unseen at t=%.1f (%s)", d.pawn, now, mode);
            continue;
        }
        float jitter = (float)((d.idx * 7) % 16);  // deterministic spread, so bodies don't all report at once
        g_checkIns[g_numCheckIns++] = {d.loc, now + (float)g_cfg.checkInTime + jitter, d.idx};
        Log("Guard %p killed unseen at t=%.1f (%s); he misses his check-in in %.0f s", d.pawn, now, mode,
            g_cfg.checkInTime + jitter);
    }
}

// A pointer that can be an object: aligned, above the low 64 KB, in user space, with a vtable in the exe.
// (A live object always passes; a stale or wrong pointer usually fails here instead of faulting.)
// User space ends at 2 GB, or near 4 GB with the large-address-aware exe: ask the system.
DWORD UserSpaceEnd() {
    static DWORD end = [] {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return reinterpret_cast<DWORD>(si.lpMaximumApplicationAddress);
    }();
    return end;
}

bool ObjPtr(BYTE* p) {
    DWORD a = reinterpret_cast<DWORD>(p);
    if (a < 0x10000 || (a & 3) || a > UserSpaceEnd() - 4) return false;
    DWORD vt = *reinterpret_cast<DWORD*>(p);
    return vt >= 0x00F00000 && vt < 0x01400000;
}

void Scan(BYTE* aim) {
    BYTE* level = At<BYTE*>(aim, AIM_Level);
    if (!level || *reinterpret_cast<DWORD*>(level) != VT_LevelInfo) return;
    if (level != g_level || scc::LevelGen() != g_levelGen) ResetLevel(level);
    float now = At<float>(level, LI_TimeSeconds);
    // Time went backwards: a checkpoint reload in the same level. Pending check-ins, zones and history belong to
    // the old attempt (those guards are alive again).
    if (now + 1.0f < g_lastNow) {
        Log("Game time went back from %.1f to %.1f (checkpoint reload)", g_lastNow, now);
        ResetLevel(level);
    }
    g_lastNow = now;
    if (now < g_nextScan) return;
    g_nextScan = now + (float)g_cfg.scanInterval;
    ++g_scans;

    BYTE* players[kMaxPlayers];
    int np = Players(level, players);

    // Rebuild the guard table from the live pawn list; history follows the pawn pointer.
    static Guard prev[kMaxGuards];
    int nprev = g_numGuards;
    memcpy(prev, g_guards, sizeof(Guard) * nprev);
    BYTE** pawns = At<BYTE**>(level, LI_AIPawns);
    int count = At<int>(level, LI_AIPawns + 4);
    if (reinterpret_cast<DWORD>(pawns) < 0x10000 || (reinterpret_cast<DWORD>(pawns) & 3)) pawns = nullptr;
    g_numGuards = 0;
    g_numDowns = 0;
    g_stats = ScanStats{};
    for (int i = 0; pawns && i < count && i < 512 && g_numGuards < kMaxGuards; ++i) {
        BYTE* pawn = pawns[i];
        if (!ObjPtr(pawn)) continue;
        ++g_stats.pawns;
        BYTE* ctrl = At<BYTE*>(pawn, PAWN_Controller);
        if (!ObjPtr(ctrl)) {
            ++g_stats.noCtrl;
            continue;
        }
        if (At<BYTE*>(ctrl, CTRL_Pawn) != pawn) {
            ++g_stats.ctrlMismatch;
            continue;
        }
        BYTE* per = At<BYTE*>(ctrl, CTRL_Perception);
        if (!ObjPtr(per)) {
            ++g_stats.noPer;
            continue;
        }
        DWORD pvt = *reinterpret_cast<DWORD*>(per);
        if (pvt != VT_WarriorPerception && pvt != VT_UndercoverPerception) {
            ++g_stats.otherVt;
            NoteVt(pvt);
            continue;
        }
        Guard g{};
        g.pawn = pawn;
        g.ctrl = ctrl;
        g.per = per;
        g.loc = Loc(pawn);
        g.alive = !IsDead(pawn);
        g.active = (At<BYTE>(per, PER_Active) & 1) && !(At<BYTE>(pawn, PAWN_Flags6A) & 1);
        g.mode = At<int>(per, PER_Mode);
        ReadAwareness(g, players, np);
        g.modeSince = now;
        g.seenSince = -1;
        g.lastContact = -1e9f;
        g.informedUntil = 0;
        g.contactUntil = 0;
        for (int k = 0; k < nprev; ++k) {
            const Guard& o = prev[k];
            if (o.pawn != pawn || o.ctrl != ctrl) continue;
            if (!o.alive && g.alive) break;  // a new pawn at a freed address: fresh history
            g.modeSince = (o.mode == g.mode) ? o.modeSince : now;
            g.seenSince = o.seenSince;
            g.lastContact = o.lastContact;
            g.informedUntil = o.informedUntil;
            g.contactUntil = o.contactUntil;
            g.alertCalled = (g.mode == 0) ? false : o.alertCalled;
            // Died since the last scan: decided after the loop, once we know who can see a player right now.
            if (o.alive && !g.alive && g_numDowns < kMaxDowns) g_downs[g_numDowns++] = {o.loc, pawn, o.mode, o.stage, i};
            break;
        }
        if (g.seenPlayer) {
            if (g.seenSince < 0) g.seenSince = now;
        } else {
            g.seenSince = -1;
        }
        ++g_stats.accepted;
        if (g.alive) ++g_stats.alive;
        g_guards[g_numGuards++] = g;
    }
    if (g_scans == 1) Log("First scan at t=%.1f: %d guards, %d players", now, g_numGuards, np);
    LogStats(now, np);
    if (!np) return;
    PruneZones(now);
    HandleDeaths(now, players, np);

    for (int i = 0; i < g_numGuards; ++i) {
        Guard& g = g_guards[i];
        if (!g.alive || !g.active) continue;
        // Contact: in combat with a player in sight for RadioDelay seconds.
        if (g_cfg.contactMax > 0 && g.mode == 2 && g.seenPlayer && now - g.seenSince >= g_cfg.radioDelay &&
            now - g.lastContact >= g_cfg.contactCooldown)
            ContactCall(i, now);
        // Alert: searching (not fighting) for RadioDelay seconds, first-hand (not because of a radio call).
        if (g_cfg.alertMax > 0 && g.mode == 1 && !g.alertCalled && g.informedUntil <= now &&
            now - g.modeSince >= g_cfg.radioDelay)
            AlertCall(i, now, players, np);
    }
    if (g_cfg.checkIn) RunCheckIns(now, players, np);
}

// A fault turns the squad radio off until the level changes (or a checkpoint reload), not for the whole
// session. In co-op a fault on one PC only means the two simulations differ from then on, so it is logged
// loudly; Scan checks its pointers first so a fault should not happen at all.
bool g_squadFaulted = false;
BYTE* g_faultLevel = nullptr;
float g_faultTime = 0;
const DWORD G_NetSession = scc::VA(0x0142DFC4, 0x0142F084);  // != 0: networked lockstep session

bool Networked() {
    __try {
        return *reinterpret_cast<volatile DWORD*>(G_NetSession) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The AI manager's level and its game time, or false.
bool LevelNow(BYTE* aim, BYTE*& level, float& now) {
    __try {
        level = At<BYTE*>(aim, AIM_Level);
        if (!level || *reinterpret_cast<DWORD*>(level) != VT_LevelInfo) return false;
        now = At<float>(level, LI_TimeSeconds);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int __fastcall Hook_Tick(BYTE* self, void*, float dt, int type) {
    int r = g_origTick(self, nullptr, dt, type);
    if (g_cfg.squad && self && *reinterpret_cast<DWORD*>(self) == VT_AIManager) {
        if (g_squadFaulted) {
            BYTE* level = nullptr;
            float now = 0;
            if (LevelNow(self, level, now) && (level != g_faultLevel || now + 1.0f < g_faultTime)) {
                g_squadFaulted = false;
                g_level = nullptr;  // fresh state
                Log("New level or checkpoint reload: squad radio on again after the earlier exception");
            }
        }
        if (!g_squadFaulted) {
            __try {
                Scan(self);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                g_squadFaulted = true;
                g_faultLevel = nullptr;
                g_faultTime = 0;
                LevelNow(self, g_faultLevel, g_faultTime);
                Log("*** Exception %08lX in the squad radio at t=%.1f: it is off until the level changes.%s",
                    GetExceptionCode(), g_faultTime,
                    Networked() ? " CO-OP: if the other PC did not fault too, the session is now out of sync." : "");
            }
        }
    }
    return r;
}

bool InstallSquad() {
    bool ok = true;
    for (const Sig& s : kSquadSigs) {
        if (!CheckBytes(s.va, s.hex)) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    }
    DWORD* slot = reinterpret_cast<DWORD*>(VT_AIManager + SLOT_Tick);
    DWORD cur = *slot;
    if (cur != FN_AIManagerTick) {
        // Another plugin wrapped the slot first: chain only if it points into a loaded module.
        HMODULE m = nullptr;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCSTR>(cur), &m)) {
            Log("AEAIManager vtable +0xA4 holds %08lX (expected %08lX)", cur, FN_AIManagerTick);
            ok = false;
        } else {
            Log("AEAIManager::Tick slot already replaced (-> %08lX); chaining", cur);
        }
    }
    if (!ok) return false;
    g_origTick = reinterpret_cast<TickFn>(cur);
    DWORD v = reinterpret_cast<DWORD>(&Hook_Tick);
    return WriteCode(VT_AIManager + SLOT_Tick, &v, 4);
}

// scc::InstallLevelGen() only knows the retail site. The same shared hook on the Ubisoft Connect exe:
// LoadMap's call 0x7A1D92 -> 0x7955A6 (retail 0x7A186A -> 0x795364). Belongs in scc.h.
bool InstallLevelGen() {
    if (!scc::UbiLayout()) return scc::InstallLevelGen();
    scc::LevelShared* s = scc::LevelBlock();
    if (!s) return false;
    if (s->hooked) return true;
    scc::PatchLock lock;
    if (s->hooked) return true;
    int r = scc::ChainCall5(0x007A1D92, 0x007955A6, reinterpret_cast<void*>(&scc::LevelLoadStub), &scc::g_levelNext);
    if (r > 0) s->hooked = 1;
    return r > 0;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);

    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (_stricmp(BaseName(exe), "Conviction_game.exe") != 0) return TRUE;

    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (ReadNum("MAIN", "Log", 1) != 0) {
        g_log = OpenLog(g_dir, "ConvictionSmartAI");
    }
    const Config& c = g_cfg;
    Log("ConvictionSmartAI loaded (game build: %s)", scc::BuildName(scc::GameBuild()));
    Log("[Senses] VisionRange=%g%% DetectionTime=%g%% HearingRange=%g%% SixthSense=%g s LKPPrediction=%g s",
        c.visionRange, c.detectionTime, c.hearingRange, c.sixthSense, c.lkpPrediction);
    Log("[Search] SearchRadius=%g%% SearchTime=%g%% ReactionDelay=%g%% GroupSearchDelay=%g%% CheckBehind=%g",
        c.searchRadius, c.searchTime, c.reactionDelay, c.groupSearchDelay, c.checkBehind);
    Log("[Combat] PropagationDelay=%g%% PropagationRange=%g%% SuppressRecovery=%g%% SurpriseTime=%g%% GrenadeUpgrade=%d",
        c.propagationDelay, c.propagationRange, c.suppressRecovery, c.surpriseTime, c.grenadeUpgrade);
    Log("[Tactics] Flankers=+%d Chargers=+%d FlankDelay=%g%% ChargeDelay=%g%% GrenadeInterval=%g%% HuntTime=%g%% "
        "RepositionMisses=%d SuppressionBurst=+%d",
        c.flankers, c.chargers, c.flankDelay, c.chargeDelay, c.grenadeInterval, c.huntTime, c.repositionMisses,
        c.suppressionBurst);
    for (int i = 0; i < g_numOverrides; ++i) Log("[Reactions] %s: %s", g_overrides[i].event, g_overrides[i].fields);
    LogSquad("");

    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Not Conviction_game.exe at 0x400000; nothing installed");
        return TRUE;
    }
    if (scc::GameBuild() == scc::BUILD_UNKNOWN) {
        Log("Conviction_game.exe is not a known build (retail 1.04 or Ubisoft Connect 2015); nothing installed");
        return TRUE;
    }
    InstallLevelGen();
    if (!CheckConfigCode()) Log("Unexpected config code in Conviction_game.exe; tuning disabled");
    else Log(InstallReadHook() ? "Tuning: hook installed on FConfigFile::Read (%d targets)"
                               : "Tuning: hook install failed", (int)(sizeof(kTargets) / sizeof(kTargets[0])));
    // Always wrapped (the wrapper checks [Squad] Enable each tick), so ConvictionReload can switch it on or off.
    Log(InstallSquad() ? "Squad radio: AEAIManager::Tick wrapped" : "Squad radio: not installed");
    return TRUE;
}

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// Only [Squad] can change: [Senses] [Search] [Combat] [Tactics] [Reactions] are written into the game's AI INIs
// when it reads them at startup, so those keep their startup values (also for any INI the game reads later).
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;  // not loaded into the game
    bool was = g_cfg.squad && !g_squadFaulted;
    LoadSquad(g_cfg);
    // Check-ins queued before CheckIn was switched off would all fire at once when it comes back on.
    if (!g_cfg.checkIn) g_numCheckIns = 0;
    // A shorter ScanInterval applies now, not after the old one runs out.
    if (g_nextScan > g_lastNow + (float)g_cfg.scanInterval) g_nextScan = g_lastNow + (float)g_cfg.scanInterval;
    // The radio state was not updated while it was off (or after a fault): start fresh on the next tick.
    if (g_cfg.squad && !was) {
        if (g_squadFaulted) Log("Squad radio switched on again after the earlier exception");
        g_squadFaulted = false;
        g_level = nullptr;
    }
    LogSquad("Settings reloaded (Conviction.Sync): ");
    return 1;
}
