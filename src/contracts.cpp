#include "contracts.h"
#include "missions.h"
#include "spawner.h"
#include "teleport.h"
#include "hooks.h"
#include "menu.h"
#include "build.h"
#include "npc.h"
#include "builtins/builtin_store.h"
#include "shop_local.h"       // ShopLocalSpawnIntoGhost: spawn contract cargo into the armory ghost
#include "ghost_container.h"  // GhostHasItem / ContainerEraseItem / GhostContainerId
#include "ghost_persist.h"    // GhostPersistHasItemAt / MarkTaken / LiveLocation: the box ledger
#include "trespass_exempt.h"  // TrespassExemptTick: the admission lease while a contract runs
#include "warehouse_offline.h" // WarehouseOfflineInstall / NoteOwnBox: the engine's order answer
#include "sco/caps.h"
#include "sco/game/contracts.h"
#include "sco/game/features.h"
#include <ctime>
#include <cstring>
#include <cstdio>
#include <sqlite3.h>   // the wallet's ledger opens contracts.db directly (see WalletDbOpen)
#include "sco/signatures.h"
#include <intrin.h>
#include <share.h>
#include <cmath>

using QueryReplyFn    = char(__fastcall*)(const void* capture, const void* reply);
using AcceptFn        = void*(__fastcall*)(uintptr_t broker, void* out, const uint8_t* request);
using FactoryCreateFn = void*(__fastcall*)(uintptr_t factory, void* future, void* request, void* shardGraph);
using GetShardGraphFn = void*(__fastcall*)(uintptr_t store, uintptr_t* graph, const char* shard);
using UrnFromEntityFn = void*(__fastcall*)(void* urn, uint64_t entityId);
using AssignUrnFn     = void*(__fastcall*)(void* dst, const void* src);
using StringInitFn    = void*(__fastcall*)(void* str);
using ResolveFn       = void*(__fastcall*)(void* future, const void* result);

static uintptr_t*      g_missionSystem = nullptr;
static size_t          g_generatorOff  = 0x70;
static QueryReplyFn    g_queryReply    = nullptr;
static AcceptFn        g_acceptStub    = nullptr;
static DWORD           g_autoAccept[4];
static int             g_autoAcceptCount = 0;
static FactoryCreateFn g_factoryCreate = nullptr;
static GetShardGraphFn g_getShardGraph = nullptr;
static uintptr_t*      g_shardStoreOwner = nullptr;
static int32_t         g_shardStoreOff = 0;
static UrnFromEntityFn g_urnFromEntity = nullptr;
static AssignUrnFn     g_assignUrn = nullptr;
static StringInitFn    g_stringInit = nullptr;
static ResolveFn       g_resolve = nullptr;
static uintptr_t       g_offlineServiceVtbl = 0;
using AddMissionFn = void(__fastcall*)(uintptr_t log, const void* missionId, const void* details, int, bool, bool);
using AddPlayerFn  = void(__fastcall*)(uintptr_t log, const void* missionId, uint64_t player);
static AddMissionFn    g_addMission = nullptr;
static AddPlayerFn     g_addPlayer = nullptr;
using LogHandleFn = uint64_t*(__fastcall*)(uintptr_t object, uint64_t* out);
using MakePhaseHandlerFn = void(__fastcall*)(uintptr_t entry, uint64_t logHandle);
static LogHandleFn        g_logHandle = nullptr;
static MakePhaseHandlerFn g_makePhaseHandler = nullptr;
using PhaseActivateFn = void(__fastcall*)(uintptr_t handler, uintptr_t tokens, const uint8_t* token, const int32_t* update,
                                          const uint8_t* guid, bool flag);
static PhaseActivateFn    g_phaseActivate = nullptr;
using HaulingAssignFn = void*(__fastcall*)(uintptr_t dst, uintptr_t src);
static HaulingAssignFn    g_haulingAssign = nullptr;
using CopyDetailsFn = void*(__fastcall*)(void* dst, const void* src);
static CopyDetailsFn   g_copyDetails = nullptr;
using CopyMapFn = void*(__fastcall*)(void* dst, const void* src);
static CopyMapFn       g_copyPropertyMap = nullptr;
static DWORD           g_mainThread = 0;

constexpr size_t kContractMap = 0x9F0;

// Every game address here is one of sco-core's contracts.* rows (sco/game/contracts.h; the
// reputation checks are features.h's contracts.reputation), resolved by the host before
// ResolveContractsApi runs. Each part of the feature asks for its capability and stays off when it
// isn't ready.
namespace cg = sco::game::contracts;

template <typename Cap> static bool CapReady(const Cap* caps, size_t n, const char* name) {
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(caps[i].name, name) != 0) continue;
        const auto result = sco::caps::SetFromSignatures(caps[i].name, caps[i].rows, caps[i].count);
        if (result == sco::Result::Ok && sco::caps::Has(caps[i].name)) return true;
        Log("[contracts] %s unavailable (see the [core] lines in mod.log)", name);
        return false;
    }
    Log("[contracts] sco-core has no capability %s (sco-core too old?)", name);
    return false;
}

static bool ContractsCap(const char* name) {
    size_t n = 0;
    const cg::Capability* caps = cg::Capabilities(n);
    return CapReady(caps, n, name);
}

template <typename T> static T SigAs(const char* id) { return reinterpret_cast<T>(sco::Sig(id)); }

static PRUNTIME_FUNCTION FunctionOf(const void* p, DWORD64& base) {
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(p), &base, nullptr);
    for (int i = 0; rf && i < 8; ++i) {
        const uint8_t* info = reinterpret_cast<const uint8_t*>(base + rf->UnwindData);
        if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) break;
        rf = reinterpret_cast<PRUNTIME_FUNCTION>(const_cast<uint8_t*>(info + 4 + ((info[2] + 1) & ~1) * 2));
    }
    return rf;
}

static void FindOfflineMissionService() {
    if (ContractsCap("contracts.offline_service"))
        g_offlineServiceVtbl = reinterpret_cast<uintptr_t>(sco::Sig("contracts.offline_service_vtbl"));
}

static void FindMissionLogCalls() {
    if (!ContractsCap("contracts.mission_log")) return;
    g_addMission       = SigAs<AddMissionFn>("contracts.add_mission");
    g_logHandle        = SigAs<LogHandleFn>("contracts.log_handle");
    g_makePhaseHandler = SigAs<MakePhaseHandlerFn>("contracts.make_phase_handler");
    g_phaseActivate    = SigAs<PhaseActivateFn>("contracts.phase_activate");
    g_haulingAssign    = SigAs<HaulingAssignFn>("contracts.hauling_assign");
    g_copyDetails      = SigAs<CopyDetailsFn>("contracts.copy_details");
    g_addPlayer        = SigAs<AddPlayerFn>("contracts.add_player");
}

using AddObjectiveFn    = void(__fastcall*)(uintptr_t log, const uint8_t* objective, bool);
using AddActivePlayerFn = void(__fastcall*)(uintptr_t missionEntity, uint64_t player, bool);
static AddObjectiveFn    g_addObjectiveOrig = nullptr;
static AddActivePlayerFn g_addActivePlayerOrig = nullptr;

struct ObjectiveNote { const char* id; const void* parent; uint32_t flags, shortText, longText; int64_t timer; float progress; };
using NotifyObjectiveFn = void(__fastcall*)(uintptr_t log, int event, const uint8_t* mission, uint32_t text, bool silent, void* id,
                                            int value, bool timed);
using ObjectiveHiddenFn = bool(__fastcall*)(uintptr_t log, const uint8_t* mission, const void* parent, bool, bool);
static NotifyObjectiveFn g_notifyObjective = nullptr;
static NotifyObjectiveFn g_notifyObjectiveOrig = nullptr;
static ObjectiveHiddenFn g_objectiveHidden = nullptr;
static thread_local int  t_gameNotifies = 0;
static thread_local bool t_ourNotify = false;
struct NotedObjective { uint8_t mission[16]; uint32_t idHash; DWORD at; };
static NotedObjective g_notedObjectives[32];
static int            g_notedObjectiveNext = 0;

static uint32_t HashText(const char* s) {
    uint32_t h = 2166136261u;
    for (; s && *s; ++s) h = (h ^ static_cast<uint8_t>(*s)) * 16777619u;
    return h;
}

static bool AlreadyNotified(const uint8_t* mission, const char* id) {
    const uint32_t h = HashText(id);
    const DWORD now = GetTickCount();
    for (const NotedObjective& n : g_notedObjectives)
        if (n.at && now - n.at < 60000 && n.idHash == h && !memcmp(n.mission, mission, 16)) return true;
    return false;
}

static void __fastcall NotifyObjectiveHook(uintptr_t log, int event, const uint8_t* mission, uint32_t text, bool silent, void* id,
                                           int value, bool timed) {
    if (!t_ourNotify) {
        ++t_gameNotifies;
        const char* s = nullptr;
        __try { s = id ? *static_cast<const char* const*>(id) : nullptr; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (event == 0 && mission && AlreadyNotified(mission, s)) { FreeCryString(id); return; }
    }
    g_notifyObjectiveOrig(log, event, mission, text, silent, id, value, timed);
}

static void NotifyObjectiveAdded(uintptr_t log, const uint8_t mission[16], const ObjectiveNote& n);

using ProcessQueueFn = char(__fastcall*)(uintptr_t handler);
static ProcessQueueFn    g_processQueueOrig = nullptr;
static thread_local int  t_inProcessQueue = 0;

static char __fastcall ProcessQueueHook(uintptr_t handler) {
    if (t_inProcessQueue) return 0;
    ++t_inProcessQueue;
    const char r = g_processQueueOrig(handler);
    --t_inProcessQueue;
    return r;
}

static void __fastcall AddObjectiveHook(uintptr_t log, const uint8_t* objective, bool flag) {
    __try {
        const char* id = *reinterpret_cast<const char* const*>(objective + 8);
        const uint32_t* m = reinterpret_cast<const uint32_t*>(objective + 0x18);
        Log("[contracts] objective '%s' -> a mission log (mission %08x%08x%08x%08x)", id ? id : "?", m[0], m[1], m[2], m[3]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    const int notified = t_gameNotifies;
    g_addObjectiveOrig(log, objective, flag);
    if (t_gameNotifies == notified) {
        ObjectiveNote n{};
        __try {
            n.id = Rd<const char*>(reinterpret_cast<uintptr_t>(objective) + 8);
            n.parent = objective + 0x10;
            n.flags = Rd<uint32_t>(reinterpret_cast<uintptr_t>(objective) + 0x74);
            n.shortText = Rd<uint32_t>(reinterpret_cast<uintptr_t>(objective) + 0x28);
            n.longText = Rd<uint32_t>(reinterpret_cast<uintptr_t>(objective) + 0x2C);
            n.timer = Rd<int64_t>(reinterpret_cast<uintptr_t>(objective) + 0xB8);
            n.progress = Rd<float>(reinterpret_cast<uintptr_t>(objective) + 0xC8);
        } __except (EXCEPTION_EXECUTE_HANDLER) { n.id = nullptr; }
        NotifyObjectiveAdded(log, objective + 0x18, n);
    }
}

static void __fastcall AddActivePlayerHook(uintptr_t missionEntity, uint64_t player, bool flag) {
    Log("[contracts] mission entity %p takes on player %llu", reinterpret_cast<void*>(missionEntity), player);
    g_addActivePlayerOrig(missionEntity, player, flag);
}

static AddActivePlayerFn g_addActivePlayer = nullptr;

static void HookMissionDiagnostics() {
    const bool ready = ContractsCap("contracts.mission_diagnostics");
    uint8_t* fn = ready ? sco::Sig("contracts.add_active_objective") : nullptr;
    const bool objective = fn
        && HookFunction(fn, 15, reinterpret_cast<void*>(&AddObjectiveHook), reinterpret_cast<void**>(&g_addObjectiveOrig));
    fn = ready ? sco::Sig("contracts.add_active_player") : nullptr;
    const bool player = fn
        && HookFunction(fn, 11, reinterpret_cast<void*>(&AddActivePlayerHook), reinterpret_cast<void**>(&g_addActivePlayerOrig));
    if (player) g_addActivePlayer = reinterpret_cast<AddActivePlayerFn>(fn);
    fn = ready ? sco::Sig("contracts.notify_ui_objective") : nullptr;
    if (fn && HookFunction(fn, 5, reinterpret_cast<void*>(&NotifyObjectiveHook), reinterpret_cast<void**>(&g_notifyObjectiveOrig)))
        g_notifyObjective = reinterpret_cast<NotifyObjectiveFn>(fn);
    if (ready) g_objectiveHidden = SigAs<ObjectiveHiddenFn>("contracts.is_objective_hidden");
    fn = ready ? sco::Sig("contracts.warehouse_process_queue") : nullptr;
    const bool queue = fn
        && HookFunction(fn, 6, reinterpret_cast<void*>(&ProcessQueueHook), reinterpret_cast<void**>(&g_processQueueOrig));
    Log("[contracts] mission diagnostics: objective hook %s, active player hook %s, UI objective notice %s (hidden check %s), "
        "warehouse order queue %s", objective ? "ok" : "MISSING", player ? "ok" : "MISSING", g_notifyObjective ? "ok" : "MISSING",
        g_objectiveHidden ? "ok" : "MISSING", queue ? "guarded" : "MISSING");
}

using CreateLogEntryFn = void*(__fastcall*)(uintptr_t entity, const uint8_t* details, bool);
static CreateLogEntryFn g_createLogEntryOrig = nullptr;
struct Joining { uint8_t mission[16]; uintptr_t entity; };
constexpr int  kMaxOurs = 16;
static uint8_t  g_ours[kMaxOurs][16];
static uint64_t g_oursPlayer[kMaxOurs];
static uint8_t* g_oursDetails[kMaxOurs];
static int      g_oursNext = 0;
static Joining  g_joining[kMaxOurs];
static int      g_joiningCount = 0;
static SRWLOCK  g_joinLock = SRWLOCK_INIT;

static void NoteOurMission(const uint8_t* mission, uint64_t player, uint8_t* details) {
    AcquireSRWLockExclusive(&g_joinLock);
    memcpy(g_ours[g_oursNext], mission, 16);
    g_oursPlayer[g_oursNext] = player;
    g_oursDetails[g_oursNext] = details;
    g_oursNext = (g_oursNext + 1) % kMaxOurs;
    ReleaseSRWLockExclusive(&g_joinLock);
}

static uint8_t* MissionDetails(const uint8_t* mission) {
    uint8_t* details = nullptr;
    AcquireSRWLockShared(&g_joinLock);
    for (int i = 0; i < kMaxOurs && !details; ++i)
        if (!memcmp(g_ours[i], mission, 16)) details = g_oursDetails[i];
    ReleaseSRWLockShared(&g_joinLock);
    return details;
}

static uint64_t MissionPlayer(const uint8_t* mission) {
    uint64_t player = 0;
    AcquireSRWLockShared(&g_joinLock);
    for (int i = 0; i < kMaxOurs && !player; ++i)
        if (!memcmp(g_ours[i], mission, 16)) player = g_oursPlayer[i];
    ReleaseSRWLockShared(&g_joinLock);
    return player ? player : LocalPlayerEntityId();
}

static void* __fastcall CreateLogEntryHook(uintptr_t entity, const uint8_t* details, bool flag) {
    void* const result = g_createLogEntryOrig(entity, details, flag);
    uint8_t mission[16] = {};
    __try { memcpy(mission, details + 0x80, 16); } __except (EXCEPTION_EXECUTE_HANDLER) { return result; }
    static const uint8_t none[16] = {};
    if (!memcmp(mission, none, 16)) return result;
    bool ours = false;
    AcquireSRWLockExclusive(&g_joinLock);
    for (int i = 0; i < kMaxOurs && !ours; ++i) ours = !memcmp(g_ours[i], mission, 16);
    if (ours && g_joiningCount < kMaxOurs) {
        memcpy(g_joining[g_joiningCount].mission, mission, 16);
        g_joining[g_joiningCount++].entity = entity;
    }
    ReleaseSRWLockExclusive(&g_joinLock);
    const uint32_t* m = reinterpret_cast<const uint32_t*>(mission);
    Log("[contracts] mission entity %p gets its details: mission %08x%08x%08x%08x%s", reinterpret_cast<void*>(entity),
        m[0], m[1], m[2], m[3], ours ? " (ours)" : "");
    return result;
}

static void HookMissionEntity() {
    uint8_t* fn = sco::caps::Has("contracts.mission_diagnostics") ? sco::Sig("contracts.create_mission_log_entry") : nullptr;
    const bool ok = fn && HookFunction(fn, 15, reinterpret_cast<void*>(&CreateLogEntryHook), reinterpret_cast<void**>(&g_createLogEntryOrig));
    Log("[contracts] mission entity hook %s, add player %s", ok ? "ok" : "MISSING", g_addActivePlayer ? "ok" : "MISSING");
}

using ModuleInitFn   = void(__fastcall*)(uintptr_t module);
using AuthorityFn    = void(__fastcall*)(uintptr_t module, const uint8_t* event, uintptr_t, uintptr_t, uintptr_t);
using EntryAnswerFn  = void(__fastcall*)(const uintptr_t* capture, const uint8_t* result);
using ToPlayerLogsFn = void(__fastcall*)(uintptr_t missionEntity, const uint8_t* objective);
using StartMissionFn = void(__fastcall*)(uintptr_t module, int reason);
static ModuleInitFn   g_moduleInit = nullptr;
static ModuleInitFn   g_moduleInitOrig = nullptr;
static AuthorityFn    g_authorityOrig = nullptr;
static EntryAnswerFn  g_entryAnswerOrig = nullptr;
static ToPlayerLogsFn g_toPlayerLogsOrig = nullptr;
static StartMissionFn g_startMission = nullptr;
static uint8_t*       g_createObjective = nullptr;
using LocIdFn = void(__fastcall*)(uint32_t* id, const char* key);
static LocIdFn        g_locId = nullptr;
constexpr size_t kModuleState = cg::kModuleState, kModuleMission = cg::kModuleMission;
constexpr size_t kModuleHasInstance = cg::kModuleHasInstance, kModuleInstanceFailed = cg::kModuleInstanceFailed,
                 kCreateInstanceSlot = cg::kModuleCreateInstance;
constexpr DWORD  kStartAfterMs = 2500, kAnswerWaitMs = 2000, kWatchMs = 30000;
struct Module { uintptr_t module; DWORD since, preparedAt; bool authority, done, seen, prepared; };
constexpr int  kMaxModules = 256;
static Module  g_modules[kMaxModules];
static int     g_moduleNext = 0;
static SRWLOCK g_moduleLock = SRWLOCK_INIT;

static bool IsOurMission(const uint8_t* id) {
    static const uint8_t none[16] = {};
    if (!memcmp(id, none, 16)) return false;
    bool ours = false;
    AcquireSRWLockShared(&g_joinLock);
    for (int i = 0; i < kMaxOurs && !ours; ++i) ours = !memcmp(g_ours[i], id, 16);
    ReleaseSRWLockShared(&g_joinLock);
    return ours;
}

static bool ModuleMission(uintptr_t module, uint8_t id[16]) {
    __try {
        if (Rd<uintptr_t>(Rd<uintptr_t>(module) + cg::kModuleInitSlot) != reinterpret_cast<uintptr_t>(g_moduleInit)) return false;
        memcpy(id, reinterpret_cast<const uint8_t*>(module + kModuleMission), 16);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static int ModuleState(uintptr_t module) {
    __try { return Rd<int>(module + kModuleState); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void __fastcall ModuleInitHook(uintptr_t module) {
    g_moduleInitOrig(module);
    AcquireSRWLockExclusive(&g_moduleLock);
    g_modules[g_moduleNext] = { module, GetTickCount(), 0, false, false, false, false };
    g_moduleNext = (g_moduleNext + 1) % kMaxModules;
    ReleaseSRWLockExclusive(&g_moduleLock);
}

static void __fastcall AuthorityHook(uintptr_t module, const uint8_t* event, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
    uint8_t id[16];
    if (ModuleMission(module, id) && IsOurMission(id)) {
        AcquireSRWLockExclusive(&g_moduleLock);
        for (Module& m : g_modules) if (m.module == module) m.authority = true;
        ReleaseSRWLockExclusive(&g_moduleLock);
        bool gained = false;
        __try { gained = event && *event; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        Log("[contracts] our mission module %p %s authority (state %d)", reinterpret_cast<void*>(module), gained ? "gained" : "lost", ModuleState(module));
    }
    g_authorityOrig(module, event, a3, a4, a5);
}

static void __fastcall EntryAnswerHook(const uintptr_t* capture, const uint8_t* result) {
    uintptr_t module = 0;
    uint8_t id[16];
    __try { module = capture ? capture[0] : 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    const bool ours = module && ModuleMission(module, id) && IsOurMission(id);
    const int before = ours ? ModuleState(module) : 0;
    g_entryAnswerOrig(capture, result);
    if (ours) {
        bool ok = false;
        __try { ok = result && *result == 1; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        Log("[contracts] mission service answered our mission module %p: %s, state %d -> %d", reinterpret_cast<void*>(module),
            ok ? "found" : "NOT found", before, ModuleState(module));
    }
}

static void __fastcall ToPlayerLogsHook(uintptr_t missionEntity, const uint8_t* objective) {
    uint8_t id[16] = {};
    const char* name = nullptr;
    __try { memcpy(id, objective + 0x18, 16); name = *reinterpret_cast<const char* const*>(objective + 8); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (IsOurMission(id)) Log("[contracts] our mission's objective '%s' goes to its players' mission logs", name ? name : "?");
    g_toPlayerLogsOrig(missionEntity, objective);
}

using StopMissionFn = void(__fastcall*)(uintptr_t module, int reason);
static StopMissionFn g_stopMission = nullptr;

static void HookMissionModules() {
    const bool ready = ContractsCap("contracts.mission_modules");
    uint8_t* init = ready ? sco::Sig("contracts.module_initialize") : nullptr;
    uint8_t* start = ready ? sco::Sig("contracts.module_start_mission") : nullptr;
    const bool ok = init && start
        && HookFunction(init, 5, reinterpret_cast<void*>(&ModuleInitHook), reinterpret_cast<void**>(&g_moduleInitOrig));
    if (ok) { g_moduleInit = reinterpret_cast<ModuleInitFn>(init); g_startMission = reinterpret_cast<StartMissionFn>(start); }
    if (ready) g_stopMission = SigAs<StopMissionFn>("contracts.stop_mission");

    uint8_t* fn = ready ? sco::Sig("contracts.module_authority") : nullptr;
    const bool authority = fn && HookFunction(fn, 11, reinterpret_cast<void*>(&AuthorityHook), reinterpret_cast<void**>(&g_authorityOrig));
    fn = ready ? sco::Sig("contracts.module_entry_answer") : nullptr;
    const bool answer = fn && HookFunction(fn, 6, reinterpret_cast<void*>(&EntryAnswerHook), reinterpret_cast<void**>(&g_entryAnswerOrig));
    fn = ready ? sco::Sig("contracts.objective_to_player_logs") : nullptr;
    const bool logs = fn && HookFunction(fn, 10, reinterpret_cast<void*>(&ToPlayerLogsHook), reinterpret_cast<void**>(&g_toPlayerLogsOrig));
    g_createObjective = ready ? sco::Sig("contracts.create_objective") : nullptr;
    g_locId = ready ? SigAs<LocIdFn>("contracts.loc_id") : nullptr;
    if (!g_locId) g_createObjective = nullptr;
    Log("[contracts] mission modules: start %s, authority %s, service answer %s, objectives to logs %s, create objective %s",
        ok ? "ok" : "MISSING", authority ? "ok" : "MISSING", answer ? "ok" : "MISSING", logs ? "ok" : "MISSING",
        g_createObjective ? "ok" : "MISSING");
}

constexpr float kMissionStreamRadius = 1.0e11f;
static uintptr_t* g_missionSettings = nullptr;

static void FindMissionStreamRadius() {
    const bool ok = ContractsCap("contracts.stream_radius");
    if (ok) g_missionSettings = SigAs<uintptr_t*>("contracts.mission_settings");
    Log("[contracts] mission stream radius %s", ok ? "ok" : "MISSING");
}

static void WidenMissionStreamRadius() {
    const uintptr_t settings = g_missionSettings ? *g_missionSettings : 0;
    if (!settings) return;
    __try {
        float& radius = *reinterpret_cast<float*>(settings + cg::kStreamRadius);
        if (radius >= kMissionStreamRadius) return;
        Log("[contracts] mission entities stay loaded from anywhere (stream radius %.0f m -> %.0f m)", radius, kMissionStreamRadius);
        radius = kMissionStreamRadius;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

struct ObjectiveParams {
    uint32_t  title, description;
    uint32_t  type, order;
    uint32_t  a, b, c, flags;
    uint8_t   parent[16];
    uintptr_t id, subtitle;
    uint64_t  r40, r48, q50;
    uint8_t   b58, r59[7];
    uint64_t  q60;
};
static_assert(sizeof(ObjectiveParams) == 0x68, "CreateObjective params");
struct MarkerParams {
    const uintptr_t* objective;
    const void* entities;
    const char* label;
    double    pos[3];
    uint64_t  zoneHost;
    uint8_t   b38, b39, r3A[2];
    float     distance;
    int32_t   mode;
    uint8_t   hasPlayers, r45[3];
    const void* players;
    uint8_t   b50, r51[7];
    uint8_t   guid[16];
    float     offset[3];
    uint32_t  r74;
    uintptr_t text;
    uint8_t   b80, b81, r82[6];
};
static_assert(sizeof(MarkerParams) == 0x88, "SetObjectiveMarker params");
constexpr size_t kMasterMission = 0x1B8, kEntityMissionId = 0x2A0;

static bool ContainsNoCase(const char* s, const char* sub);

// ---- contract cargo -----------------------------------------------------------------------------
// Static definition-name -> exact entity class names, loaded from data/contract_cargo.txt (generated
// from DCB XML; class names are verbatim and case-sensitive -- FindClassByName does NOT fold case).
// A delivery contract whose definition resolves here spawns those items into the armory ghost at the
// pickup step and only completes when those exact entities are present in the ghost at the drop-off.
constexpr int kMaxCargoDefs    = 256;    // 47 Covalex delivery definitions today, headroom for more
constexpr int kMaxCargoPerDef  = 8;      // XML shows at most 6 ItemN per career contract
struct CargoDef {
    char   name[96];
    char   classes[kMaxCargoPerDef][96];
    int    count;
};
static CargoDef g_cargoDefs[kMaxCargoDefs];
static int      g_cargoDefCount = 0;
static bool     g_cargoLoaded   = false;

static bool CargoEnabled() {
    static bool cached = false, read = false;
    if (!read) {
        char buf[8] = {};
        cached = GetEnvironmentVariableA("SCO_CONTRACT_CARGO", buf, sizeof(buf)) == 0 || buf[0] != '0';
        read = true;
    }
    return cached;
}

static void LoadContractCargo() {
    if (g_cargoLoaded) return;
    g_cargoLoaded = true;
    char path[MAX_PATH];
    if (!ModLogSibling(path, MAX_PATH, "contract_cargo.txt")) return;
    FILE* f = _fsopen(path, "r", _SH_DENYNO);
    if (!f) { Log("[contracts] contract_cargo.txt not found; delivery contracts use the old distance-only chain"); return; }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n#")] = 0;
        char* p = line + strspn(line, " \t");
        if (!*p) continue;
        char* name = p;
        char* space = strchr(p, ' ');
        if (!space) continue;               // a definition with no classes is not a cargo contract
        *space = 0;
        if (g_cargoDefCount >= kMaxCargoDefs) { Log("[!] contracts: contract_cargo.txt has more than %d rows", kMaxCargoDefs); break; }
        CargoDef& d = g_cargoDefs[g_cargoDefCount];
        memset(&d, 0, sizeof(d));
        strncpy_s(d.name, sizeof(d.name), name, _TRUNCATE);
        p = space + 1;
        while (*p && d.count < kMaxCargoPerDef) {
            p += strspn(p, " \t");
            if (!*p) break;
            const size_t n = strcspn(p, " \t");
            if (n && n < sizeof(d.classes[0])) {
                memcpy(d.classes[d.count], p, n);
                d.classes[d.count][n] = 0;
                ++d.count;
            }
            p += n;
        }
        if (d.count) ++g_cargoDefCount;      // name-only rows are ignored, not counted
    }
    fclose(f);
    Log("[contracts] loaded %d cargo definition(s) from contract_cargo.txt (feature %s)",
        g_cargoDefCount, CargoEnabled() ? "on" : "off");
}

static const CargoDef* CargoDefOf(const char* defName) {
    if (!defName || !*defName) return nullptr;
    for (int i = 0; i < g_cargoDefCount; ++i)
        if (strcmp(g_cargoDefs[i].name, defName) == 0) return &g_cargoDefs[i];
    return nullptr;
}

// Fallback for HaulCargo_* contracts (listed in contract_cargo.txt only when the DCB generator
// names the definition after a single-resource template; mixed-load definitions there carry no
// MissionItem at all). Two classes of HaulCargo definition exist, and they must be told apart:
//   * dedicated template, e.g. haulcargo_atob_small_tungsten -> exactly one ResourceType, so any
//     commodity word in the debug name (HaulCargo_AToB_Small_Tungsten) names that resource;
//   * mixed template, e.g. haulcargo_atob_bulk_mixed_ironhydrofuelpressicespiritsconstmats ->
//     five resources whose SCU split is decided at runtime, so a word match would spawn a handful
//     of the wrong box. Those fall back to one default commodity and warn loudly.
// Every class below names its own ResourceType in the DCB (carryable_tbo_fl_1scu_commodity_*.xml
// -> ResourceType.<name>), so a ResourceType token maps to the identical class name the game ships.
// A null class is a tombstone: the resource exists but has no 1-SCU box (2/4/8/24 SCU only), and must
// not fall through to a looser token or the default commodity.
struct HaulingResourceClass { const char* resource; const char* className; };
static const HaulingResourceClass kHaulingResourceMap[] = {
    { "Agriculturalsupplies", "carryable_tbo_fl_1scu_commodity_organic_agriculturalsupplies" },
    { "Aluminum",             "carryable_tbo_fl_1scu_commodity_metal_aluminum" },
    { "Carbon",               "carryable_tbo_fl_1scu_commodity_nonmetal_carbon" },
    { "Constructionmaterials","carryable_tbo_fl_1scu_commodity_processedgoods_constructionmaterials" },
    { "Copper",               "carryable_tbo_fl_1scu_commodity_metal_copper" },
    { "Corundum",             "carryable_tbo_fl_1scu_commodity_mineral_corundum" },
    { "Detatrine",            "carryable_tbo_fl_1scu_commodity_processedgoods_genericexplosive_detatrine" },
    { "Distilledspirits",     "carryable_tbo_fl_1scu_commodity_processedgoods_distilledspirits" },
    { "Electronicequipment",  "carryable_tbo_fl_1scu_commodity_processedgoods_electronicsequipment" },
    { "Hydrogen",             "carryable_tbo_fl_1scu_commodity_gas_hydrogen" },
    { "Iron",                 "carryable_tbo_fl_1scu_commodity_metal_iron" },
    { "Medicalsupplies",      "carryable_tbo_fl_1scu_commodity_processedgoods_medicalsupplies" },
    { "Moldsample",           "carryable_tbo_fl_1scu_commodity_organic_moldsample" },
    { "Moldtreatment",        "carryable_tbo_fl_1scu_commodity_organic_moldtreatment" },
    { "Partyfavors",          "carryable_tbo_fl_1scu_commodity_processedgoods_partyfavors" },
    { "Plasmafuel",           "carryable_tbo_fl_1scu_commodity_processedgoods_plasmafuel" },
    { "Potassium",            "carryable_tbo_fl_1scu_commodity_metal_potassium" },
    { "Pressurizedice",       "carryable_tbo_fl_1scu_commodity_mineral_pressurized_ice" },
    { "Processedfood",        "carryable_tbo_fl_1scu_commodity_processedgoods_processedfood" },
    { "Quartz",               "carryable_tbo_fl_1scu_commodity_mineral_quartz" },
    { "Rantadung",            "carryable_tbo_fl_1scu_commodity_organic_rantadung" },
    { "Rmc",                  "carryable_tbo_fl_1scu_commodity_metal_rmc" },
    { "Scrap",                "carryable_tbo_fl_1scu_commodity_waste_scrap" },
    { "Shipammunition",       "carryable_tbo_fl_1scu_commodity_processedgoods_shipammunition" },
    { "Silicon",              "carryable_tbo_fl_1scu_commodity_nonmetal_silicon" },
    { "Slamunprocessed",      "carryable_tbo_fl_1scu_commodity_organic_slam_unprocessed" },
    { "Souvenirs",            "carryable_tbo_fl_1scu_commodity_processedgoods_souvenirs" },
    { "Tin",                  "carryable_tbo_fl_1scu_commodity_metal_tin" },
    { "Titanium",             "carryable_tbo_fl_1scu_commodity_metal_titanium" },
    { "Tungsten",             "carryable_tbo_fl_1scu_commodity_metal_tungsten" },
    { "Ventfilters",          "carryable_tbo_fl_1scu_commodity_processedgoods_ventfilters" },
    { "Waste",                "carryable_tbo_fl_1scu_commodity_waste_waste" },
    { "Widow",                "carryable_tbo_fl_1scu_commodity_processedgoods_widow" },
    { "Laranite",              nullptr },   // 2/4/8/16/24/32 SCU only
    { "Agricium",              nullptr },
    { "Mercury",               nullptr },
};
constexpr const char* kHaulCargoDefault = "carryable_tbo_fl_1scu_commodity_processedgoods_processedfood";

// Names in a HaulCargo definition are matched, so a box recovered for them can be a broader class
// than the resource the deliver leg names (Scrap -> construction-material scrap, OrganiMass -> organ
// harvesting). These pairs let the deliver check accept such a box for its leg.
struct HaulingAlias { const char* resourceClass; const char* boxClass; };
static const HaulingAlias kHaulingAliases[] = {
    { "carryable_tbo_fl_1scu_commodity_waste_scrap", "carryable_tbo_fl_1scu_commodity_processedgoods_constructionmaterialsscraps" },
    { "carryable_tbo_fl_1scu_commodity_organic_organimass", "carryable_tbo_fl_1scu_commodity_processedgoods_organharvesting" },
    { "carryable_tbo_fl_1scu_commodity_mineral_quartz", "carryable_tbo_fl_1scu_commodity_mineral_raw_quartz" },
    { "carryable_tbo_fl_1scu_commodity_metal_iron", "carryable_tbo_fl_1scu_commodity_metal_ore_iron" },
    { "carryable_tbo_fl_1scu_commodity_metal_titanium", "carryable_tbo_fl_1scu_commodity_metal_ore_titanium" },
    { "carryable_tbo_fl_1scu_commodity_metal_tungsten", "carryable_tbo_fl_1scu_commodity_metal_ore_tungsten" },
    { nullptr, nullptr },
};

// Token match is case-insensitive on purpose: ResourceType names are CamelCase but the debug names
// squeeze them together and vary the case (Slam_Unprocessed / unproccessed, MedSup / MedicalSupplies).
static int HaulingCargoClassesFor(const char* contract, char out[][96], int maxOut) {
    if (!contract || !*contract || maxOut <= 0) return 0;
    int n = 0;
    for (const HaulingResourceClass& m : kHaulingResourceMap) {
        if (n >= maxOut) break;
        if (!ContainsNoCase(contract, m.resource)) continue;
        if (!m.className) {
            Log("[!] contracts: '%s': resource '%s' ships no 1-SCU box; this definition is left "
                "without cargo", contract, m.resource);
            return 0;
        }
        bool dup = false;
        for (int i = 0; i < n; ++i) if (strcmp(out[i], m.className) == 0) { dup = true; break; }
        if (!dup) strncpy_s(out[n++], 96, m.className, _TRUNCATE);
    }
    if (n == 0 && ContainsNoCase(contract, "HaulCargo")) {
        strncpy_s(out[n++], 96, kHaulCargoDefault, _TRUNCATE);
        Log("[!] contracts: '%s': no single commodity in the definition name (runtime-mixed hauling "
            "order); all boxes default to processed food - counts are exact, the commodity is not", contract);
    }
    return n;
}

struct Plan {
    uint8_t mission[16];
    const char* contract;
    bool done;
    bool detached;           // v7: no mission module -> left to the engine, still open to a log takeover
    DWORD builtAt;
    const CargoDef* cargo;   // static mapping row (from contract_cargo.txt), or null
};
static Plan g_plans[kMaxOurs];
static int  g_planNext = 0;

static void NotePlan(const uint8_t mission[16], const char* contract) {
    LoadContractCargo();
    Plan& p = g_plans[g_planNext];
    g_planNext = (g_planNext + 1) % kMaxOurs;
    memcpy(p.mission, mission, 16);
    p.contract = contract;
    p.done = false;
    p.detached = false;
    p.builtAt = 0;
    p.cargo = CargoEnabled() ? CargoDefOf(contract) : nullptr;
    if (p.cargo)
        Log("[contracts] '%s': cargo map hit -> %d class(es)", contract ? contract : "?", p.cargo->count);
}

static void NoteBuilt(const uint8_t mission[16]) {
    for (Plan& p : g_plans)
        if (!memcmp(p.mission, mission, 16)) p.builtAt = GetTickCount() | 1;
}

enum class Act : uint8_t { None, Travel, Deliver, Fight, Search, Away };
struct Step { Act act; const char* id; const char* title; const char* text; };
struct Flow { const char* name; const char* kinds; Step steps[2]; };
static const Flow kFlows[] = {
    { "salvage", "Salvage",
      { { Act::Travel, "GoToLocation", "@TravelObjective_Marker_1", "@TravelObjective_Marker_1" },
        { Act::Search, "Salvage", "@FPSSalvage_obj_marker_01", "@BasicSalvage_obj_marker_01" } } },
    { "mining", "Mine|Mining|Rockcracker|ScanRocks|ResourceGathering",
      { { Act::Travel, "GoToLocation", "@TravelObjective_Marker_1", "@TravelObjective_Marker_1" },
        { Act::Search, "MineResources", "@mg_battaglia_mining_objective_short_001", "@mg_battaglia_mining_objective_short_001" } } },
    { "recovery", "Recover|BlackBox|RetrieveCargo|MissingPerson|Rescue",
      { { Act::Travel, "GoToLocation", "@TravelObjective_Marker_1", "@TravelObjective_Marker_1" },
        { Act::Search, "RecoverCargo", "@mg_battaglia_recover_cargo_obj_short_02", "@mg_battaglia_recover_cargo_obj_long_02" } } },
    { "delivery", "HaulCargo|AtoB|ToMulti|ToSingle|Supply|Bulk|Courier|Delivery|Hauling|Covalex|Transport",
      { { Act::Travel, "PickUpShipment", "@delivery_obj_short_02", "@delivery_obj_long_02" },
        { Act::Deliver, "DeliverShipment", "@delivery_obj_short_03", "@HaulCargo_obj_short_02" } } },
    { "race", "Race",
      { { Act::Travel, "Race", "@missionManager_DeathRace_Finish", "@MissionManager_GrimHex_Race_Checkpoint_Long" }, {} } },
    { "combat", "Kill|Eliminate|Bounty|Criminal|HeadHunter|Certification|Defend|Escort|Patrol|Ambush|Bombing|Wave|Hijack|"
                "Mercenary|FacilityDelve|Destroy|Disable|BoardShip|ASD|FPS|Assassin|Sweep",
      { { Act::Travel, "GoToLocation", "@TravelObjective_Marker_1", "@outlawsweep_obj_long_01" },
        { Act::Fight, "EliminateHostiles", "@basesweep_obj_marker_01", "@sectorsweep_obj_long_02" } } },
    { "job", "",
      { { Act::Travel, "GoToLocation", "@TravelObjective_Marker_1", "@TravelObjective_Marker_1" },
        { Act::Search, "SearchArea", "@SP_InvisibleTimer_Obj", "@SP_InvisibleTimer_Long" } } },
};

static int LogFault(const EXCEPTION_POINTERS* ep, const char* what);

static bool MatchesAny(const char* contract, const char* kinds) {
    char kind[48];
    for (const char* k = kinds; *k; ) {
        const size_t n = strcspn(k, "|");
        if (n && n < sizeof(kind)) {
            memcpy(kind, k, n);
            kind[n] = 0;
            if (ContainsNoCase(contract, kind)) return true;
        }
        k += n + (k[n] == '|');
    }
    return false;
}

static const Flow& FlowFor(const char* contract) {
    for (const Flow& f : kFlows)
        if (*f.kinds && contract && MatchesAny(contract, f.kinds)) return f;
    return kFlows[sizeof(kFlows) / sizeof(kFlows[0]) - 1];
}

struct StandIn { const char* kind; const char* missionId; const char* name; };
static const StandIn kStandIns[] = {
    { "KillShip",          "97953a13-55d5-4996-907e-9c6606979a62", "Pirate scout" },
    { "EliminateSpecific", "97953a13-55d5-4996-907e-9c6606979a62", "Pirate scout" },
    { "Criminals",         "97953a13-55d5-4996-907e-9c6606979a62", "Pirate scout" },
    { "Bounty",            "97953a13-55d5-4996-907e-9c6606979a62", "Pirate scout" },
    { "Defend",            "654df1da-26ec-4449-a62c-c6a4cc1749dc", "Combat assist (NPC asks for help)" },
    { "Escort",            "654df1da-26ec-4449-a62c-c6a4cc1749dc", "Combat assist (NPC asks for help)" },
    { "",                  "ae6044a5-48ed-46c5-9ccf-4dfd1aec2719", "Pirate blockade" },
};
static const char* const kGroundEnemies[] = {
    "PU_Human_Enemy_GroundCombat_NPC_Ninetails_grunt", "PU_Human_Enemy_GroundCombat_NPC_Ninetails_soldier",
    "PU_Human_Enemy_GroundCombat_NPC_GenericCriminal", "PU_Human_Enemy_GroundCombat_NPC_Ninetails_cqc",
    "PU_Human_Enemy_GroundCombat_NPC_Ninetails_sniper", "PU_Human_Enemy_GroundCombat_NPC_Grunt",
};
constexpr double kNearSpaceM = 5000.0, kNearGroundM = 600.0, kProbeM = 8000.0, kDecideSpaceM = 1500.0, kGroundProbeM = 250.0;
constexpr double kSearchSpaceM = 3000.0, kSearchGroundM = 250.0, kMinDropoffM = 2000.0, kAwayM = 20000.0, kHomeM = 2000.0;
// A contract without a mission module is not abandoned after a few seconds any more: the engine
// prints the objective markers (our pickup/drop-off points) tens of seconds after accept - 47 s
// in the 21:57 run - so the plan stays open for the log takeover for two minutes.
constexpr DWORD  kSearchMs = 20000, kDetachedAfterMs = 120000, kOwnEntityWaitMs = 10000;
constexpr float  kHostilesMinM = 1500.0f, kHostilesMaxM = 3000.0f;

using EndMissionFn = void*(__fastcall*)(uintptr_t log, const uint8_t* mission, int state, int players, int reason,
                                        const char* text, uint32_t loc);
static EndMissionFn g_endMission = nullptr;
using EmFinishedFn = char(__fastcall*)(uintptr_t manager, const uint64_t* entity, uint32_t reason);
static EmFinishedFn g_emFinishedOrig = nullptr;
static volatile LONG g_emFinished = -1;
using FindEntryFn     = uintptr_t(__fastcall*)(uintptr_t log, const uint8_t* mission);
using TotalRewardFn   = int(__fastcall*)(uintptr_t entry);
using UpdateBalanceFn = char(__fastcall*)(uintptr_t wallet, uint8_t currency, int64_t delta);
static FindEntryFn     g_findEntry = nullptr;
static FindEntryFn     g_findEntryAny = nullptr;
static TotalRewardFn   g_totalReward = nullptr;
static UpdateBalanceFn g_updateBalance = nullptr;

static uintptr_t LogEntry(uintptr_t log, const uint8_t mission[16]) {
    if (g_findEntryAny) return g_findEntryAny(log, mission);
    return g_findEntry ? g_findEntry(log, mission) : 0;
}

constexpr int kMaxNpcs = 8, kDone = 99, kPending = -1;
// v6: the box count comes from the order's own Count (a bulk order is 13-19 boxes, a latebulk one
// dozens), so the old 16 would truncate a real order. 512 is far above any template seen.
constexpr int kMaxContractUnits = 512;
constexpr int kMaxDeliverLegs = 6;

// ---- engine orders (v6) --------------------------------------------------------------------------
// The engine expands every accepted contract into warehouse orders and logs them itself:
//   MissionWarehouseOrder Queued add warehouse order ... missionId <m>, phaseId <p>, N orders:
//       Type: Deliver, LocationId: RR_HUR_LEO, Class: Carryable_..., Count: 7
//       Type: Pickup,  LocationId: Stanton1_DistributionCentre_Hurston_Cassillo, Class: ..., Count: 7
// Count is the number of BOXES (7 x a 4-SCU box = 28 SCU), and the same contract prints one Pickup
// and one Deliver order with the same Count (logbackups 13 Dec 22:07, lines 4227-4229).
// Offline the very next step fails -- "Failed to Get EntityDocumentWarehouseOrder Docs" and
// "Request 1 to add warehouse orders failed" -- so NO order is ever spawned by the engine. That
// failure is the "engine can't deliver" state the takeover keys on.
// Plaintext names are taken as they are: the class name is byte-exact for FindClassByName, the
// Type name decides pickup vs deliver. No GUID constants are invented.
constexpr int  kOrderTypeDeliver = 1, kOrderTypePickup = 2;
constexpr int  kMaxEngineOrders = 32;
struct EngineOrder {
    uint8_t mission[16];
    uint8_t phase[16];
    int     type;             // kOrderTypePickup / kOrderTypeDeliver, known by name
    uint32_t locationId;      // numeric id when the log printed one, else 0
    char    typeName[24];     // "Pickup" / "Deliver"
    char    locationName[72];   // "RR_HUR_LEO"
    char    className[96];
    int     count;
};
static EngineOrder g_orders[kMaxEngineOrders];
static int        g_orderCount = 0;
// The engine's objective markers are created by the game itself (before the warehouse answer
// fails). Their AddToPlayerDataBank lines carry the world position of pickup and dropoff. We keep
// those positions as the 100 m gate's target instead of guessing a location entity from a name.
struct ObjectiveSpot {
    uint8_t mission[16];
    int     type;             // kOrderTypePickup / kOrderTypeDeliver
    double  world[3];         // marker-local position as printed (ZonePos / CreateMarker position)
    uint64_t markerEntity;    // CreateMarker's markerEntityId: the entity standing at this spot
    uint64_t zoneHost;        // CreateMarker's zoneHostId: zone the marker is parented to
    char    id[96];           // "pickup_<phase>_0" / "dropoff_<phase>_0"
    bool    valid;
};
static ObjectiveSpot g_objectiveSpots[kMaxEngineOrders * 2];
static int           g_objectiveSpotCount = 0;
static SRWLOCK       g_objectiveSpotLock = SRWLOCK_INIT;
static SRWLOCK    g_orderLock = SRWLOCK_INIT;
static char       g_orderLogPath[MAX_PATH];
static bool       g_orderLogFound = false;
static DWORD      g_orderScanAt = 0;
static uint64_t   g_orderLogSize = 0;
constexpr DWORD   kOrderScanMs = 2000;

static const char* ContractsGameDir(char path[MAX_PATH]) {
    // data\game-path.txt is the launcher's own record of the game's Bin64; that is what the
    // engine writes Game.log next to, so it is the only trustworthy answer. (Walking up from
    // data\mod.log lands on RUN\, which never holds a Game.log.)
    char file[MAX_PATH];
    if (!ModLogSibling(file, MAX_PATH, "game-path.txt")) return nullptr;
    HANDLE h = CreateFileA(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    char raw[1024] = {};
    DWORD got = 0;
    ReadFile(h, raw, sizeof(raw) - 1, &got, nullptr);
    CloseHandle(h);
    raw[got] = 0;
    // Strip the UTF-8 BOM the launcher writes, then the line ending.
    const char* p = raw;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    size_t n = strlen(p);
    while (n && (p[n - 1] == '\r' || p[n - 1] == '\n' || p[n - 1] == ' ' || p[n - 1] == '\t')) --n;
    if (!n || n + 1 >= MAX_PATH) return nullptr;
    memcpy(path, p, n);
    path[n] = 0;
    return path;
}

static bool OrderLogPath(char path[MAX_PATH]) {
    // game-path.txt names the game's Bin64, but the engine writes Game.log one level up (LIVE\).
    char dir[MAX_PATH];
    if (!ContractsGameDir(dir)) return false;
    char up[MAX_PATH];
    strcpy_s(up, MAX_PATH, dir);
    char* back = strrchr(up, '\\');
    if (back) *back = 0;
    // Bin64 first (cheap), then its parent, which is where the log actually lives.
    for (const char* d : { dir, up }) {
        sprintf_s(path, MAX_PATH, "%s\\Game.log", d);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return true;
        char pattern[MAX_PATH];
        sprintf_s(pattern, MAX_PATH, "%s\\logbackups\\Game Build*.log", d);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        bool found = false;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            sprintf_s(path, MAX_PATH, "%s\\logbackups\\%s", d, fd.cFileName);
            found = true;
        } while (FindNextFileA(h, &fd));   // the newest name wins: the date and time sort themselves
        FindClose(h);
        if (found) return true;
    }
    return false;
}

// `src` is what the log printed after the label (e.g. "Deliver, LocationId: RR_HUR_LEO, Class: ...").
// Every field is copied up to the next comma, so a name with a space survives and never a comma.
static void OrderField(const char* src, const char* label, char* out, size_t n) {
    out[0] = 0;
    const char* p = src ? strstr(src, label) : nullptr;
    if (!p) return;
    p += strlen(label);
    while (*p == ' ' || *p == '\t' || *p == '"') ++p;
    size_t i = 0;
    while (p[i] && p[i] != ',' && p[i] != ']' && p[i] != '"' && i + 1 < n) { out[i] = p[i]; ++i; }
    while (i && (out[i - 1] == ' ' || out[i - 1] == '\t')) --i;
    out[i] = 0;
    // The log prints the type as "plaintextType: Deliver" in newer builds and "Type: Deliver" in
    // older ones; strip a leading "plaintext" if it made it into the value.
    if (!strncmp(out, "plaintext", 9)) memmove(out, out + 9, strlen(out + 9) + 1);
}

static void FreezeOrder(const uint8_t* mission, const uint8_t* phase, const char* body) {
    if (!mission || !body) return;
    char typeName[24], locationName[72], className[96], countText[16];
    OrderField(body, "Type:", typeName, sizeof(typeName));
    OrderField(body, "LocationId:", locationName, sizeof(locationName));
    OrderField(body, "Class:", className, sizeof(className));
    OrderField(body, "Count:", countText, sizeof(countText));
    const int type = !strcmp(typeName, "Pickup") ? kOrderTypePickup : !strcmp(typeName, "Deliver") ? kOrderTypeDeliver : 0;
    const int count = atoi(countText ? countText : "");
    if (!type || !className[0] || count <= 0) return;
    AcquireSRWLockExclusive(&g_orderLock);
    // Same mission + same class + same type replaces (a re-shown order must not double the boxes).
    int slot = -1;
    for (int i = 0; i < g_orderCount && slot < 0; ++i)
        if (!memcmp(g_orders[i].mission, mission, 16) && g_orders[i].type == type && !strcmp(g_orders[i].className, className))
            slot = i;
    if (slot < 0) {
        if (g_orderCount >= kMaxEngineOrders) {
            memmove(g_orders, g_orders + 1, sizeof(g_orders[0]) * (kMaxEngineOrders - 1));
            --g_orderCount;
        }
        slot = g_orderCount++;
    }
    EngineOrder& o = g_orders[slot];
    memset(&o, 0, sizeof(o));
    memcpy(o.mission, mission, 16);
    if (phase) memcpy(o.phase, phase, 16);
    o.type = type;
    strncpy_s(o.typeName, sizeof(o.typeName), typeName, _TRUNCATE);
    strncpy_s(o.locationName, sizeof(o.locationName), locationName, _TRUNCATE);
    strncpy_s(o.className, sizeof(o.className), className, _TRUNCATE);
    o.count = count;
    // Numeric ids appear in the same log when a location resolves ("Warehouse location error ... locationId[1797233956]").
    ReleaseSRWLockExclusive(&g_orderLock);
    const uint32_t* m = reinterpret_cast<const uint32_t*>(mission);
    Log("[contracts] order from the game's log: mission %08x%08x%08x%08x %s '%s' at '%s' x%d",
        m[0], m[1], m[2], m[3], o.typeName, o.className, o.locationName, o.count);
}

// "missionId 9e3779ec-..., phaseId c109..., 2 orders:" on the parent line, then one "    Type: ..."
// line per order. Mission and phase ids are printed in the plain 8-4-4-4-12 form.
// The engine prints mission ids as text GUIDs (8-4-4-4-12) but the 16 bytes we hand it in the
// accept request / keep in Plan are in a different field order: the log's text bytes are our bytes
// with the two dword pairs swapped and every dword byte-reversed (verified on 21:28 and 21:57
// runs). This map is its own inverse, so the same call converts log text -> our layout.
static void MissionLayoutSwap(const uint8_t in[16], uint8_t out[16]) {
    for (int i = 0; i < 16; ++i) out[i] = in[i < 8 ? 7 - i : 23 - i];
}

static bool ParseHexId(const char* s, uint8_t out[16]) {
    static const char kHex[] = "0123456789abcdef";
    int nib = 0;
    for (; s && *s && nib < 32; ++s) {
        if (*s == '-') continue;
        const char* p = strchr(kHex, (*s >= 'A' && *s <= 'F') ? (char)(*s + 32) : *s);
        if (!p) return false;
        if (nib & 1) out[nib / 2] = static_cast<uint8_t>((out[nib / 2] & 0xF0) | (p - kHex));
        else         out[nib / 2] = static_cast<uint8_t>((p - kHex) << 4);
        ++nib;
    }
    return nib == 32;
}

// The position in both log lines is local to the marker's zone host, not the world: the engine's
// CreateMarker line names that host ("zoneHostId [200000349196]"), the AddToPlayerDataBank line
// only repeats the ZonePos. Keep both together so the caller can turn the local point into a world
// point with ZoneFromId(zoneHost) + LocalToWorld before measuring any distance.
static void FreezeObjectiveSpot(const char* line, bool markerLine) {
    const char* m = strstr(line, markerLine ? "missionId [" : "missionId[");
    const char* o = strstr(line, markerLine ? "objectiveId [" : "objectiveId[");
    if (!m || !o) return;
    m += markerLine ? 11 : 10;
    o += markerLine ? 13 : 12;
    uint8_t mission[16] = {};
    if (!ParseHexId(m, mission)) return;
    { uint8_t ours[16]; MissionLayoutSwap(mission, ours); memcpy(mission, ours, 16); }
    const char* close = strchr(o, ']');
    if (!close || close <= o) return;
    const size_t n = static_cast<size_t>(close - o);
    if (n >= sizeof(ObjectiveSpot::id)) return;
    const bool pickup = !strncmp(o, "pickup_", 7);
    const bool dropoff = !strncmp(o, "dropoff_", 8);
    if (!pickup && !dropoff) return;
    const char* pos = markerLine ? strstr(line, "position [") : strstr(line, "ZonePos:");
    if (!pos) return;
    const char* xs = strstr(pos, "x: ");
    const char* ys = strstr(pos, "y: ");
    const char* zs = strstr(pos, "z: ");
    if (!xs || !ys || !zs) return;
    double w[3] = { strtod(xs + 3, nullptr), strtod(ys + 3, nullptr), strtod(zs + 3, nullptr) };
    if (!isfinite(w[0]) || !isfinite(w[1]) || !isfinite(w[2])) return;
    uint64_t markerEntity = 0;
    uint64_t zoneHost = 0;
    if (markerLine) {
        const char* e = strstr(line, "markerEntityId [");
        if (e) markerEntity = strtoull(e + 16, nullptr, 10);
        const char* z = strstr(line, "zoneHostId [");
        if (z) zoneHost = strtoull(z + 12, nullptr, 10);
    }
    AcquireSRWLockExclusive(&g_objectiveSpotLock);
    for (int i = 0; i < g_objectiveSpotCount; ++i) {
        ObjectiveSpot& s = g_objectiveSpots[i];
        if (s.type != (pickup ? kOrderTypePickup : kOrderTypeDeliver) || memcmp(s.mission, mission, 16)) continue;
        memcpy(s.world, w, sizeof(w));
        if (markerEntity) s.markerEntity = markerEntity;
        if (zoneHost) s.zoneHost = zoneHost;
        memcpy(s.id, o, n);
        s.id[n] = 0;
        s.valid = true;
        ReleaseSRWLockExclusive(&g_objectiveSpotLock);
        return;
    }
    if (g_objectiveSpotCount < static_cast<int>(sizeof(g_objectiveSpots) / sizeof(g_objectiveSpots[0]))) {
        ObjectiveSpot& s = g_objectiveSpots[g_objectiveSpotCount++];
        s = ObjectiveSpot{};
        s.type = pickup ? kOrderTypePickup : kOrderTypeDeliver;
        memcpy(s.mission, mission, 16);
        memcpy(s.world, w, sizeof(w));
        s.markerEntity = markerEntity;
        s.zoneHost = zoneHost;
        memcpy(s.id, o, n);
        s.id[n] = 0;
        s.valid = true;
    }
    ReleaseSRWLockExclusive(&g_objectiveSpotLock);
}

static bool CopyObjectiveId(char* out, const char* id) {
    if (!out || !id || !*id) return false;
    strncpy_s(out, 96, id, _TRUNCATE);
    return true;
}
static bool ObjectiveSpotsFor(const uint8_t mission[16], double pickup[3], double dropoff[3],
                              char pickupId[96], char dropoffId[96], uint64_t* pickupEntity = nullptr,
                              uint64_t* dropoffEntity = nullptr, uint64_t* pickupZoneHost = nullptr,
                              uint64_t* dropoffZoneHost = nullptr) {
    bool gotPickup = false, gotDropoff = false;
    if (pickupId) pickupId[0] = 0;
    if (dropoffId) dropoffId[0] = 0;
    if (pickupEntity) *pickupEntity = 0;
    if (dropoffEntity) *dropoffEntity = 0;
    if (pickupZoneHost) *pickupZoneHost = 0;
    if (dropoffZoneHost) *dropoffZoneHost = 0;
    AcquireSRWLockShared(&g_objectiveSpotLock);
    for (int i = 0; i < g_objectiveSpotCount; ++i) {
        const ObjectiveSpot& s = g_objectiveSpots[i];
        if (!s.valid || memcmp(s.mission, mission, 16)) continue;
        if (s.type == kOrderTypePickup && !gotPickup) {
            memcpy(pickup, s.world, sizeof(double) * 3);
            if (pickupEntity) *pickupEntity = s.markerEntity;
            if (pickupZoneHost) *pickupZoneHost = s.zoneHost;
            if (CopyObjectiveId(pickupId, s.id)) gotPickup = true;
        } else if (s.type == kOrderTypeDeliver && !gotDropoff) {
            memcpy(dropoff, s.world, sizeof(double) * 3);
            if (dropoffEntity) *dropoffEntity = s.markerEntity;
            if (dropoffZoneHost) *dropoffZoneHost = s.zoneHost;
            if (CopyObjectiveId(dropoffId, s.id)) gotDropoff = true;
        }
    }
    ReleaseSRWLockShared(&g_objectiveSpotLock);
    return gotPickup && gotDropoff;
}

static void OrderLogScan() {
    if (g_orderScanAt && GetTickCount() - g_orderScanAt < kOrderScanMs) return;
    g_orderScanAt = GetTickCount();
    if (!g_orderLogFound) {
        if (!OrderLogPath(g_orderLogPath)) {
            // Say it once so a missing data\game-path.txt is a log line, not a silent no-op.
            static bool warned = false;
            if (!warned) {
                warned = true;
                Log("[!] contracts: no game log found (data\\game-path.txt -> Game.log); "
                    "order Count/Class will fall back to the DCB table");
            }
            return;
        }
        g_orderLogFound = true;
        // Start a little before the end: a contract accepted just before this module came up still
        // has its order line in that tail, while a multi-megabyte log is not re-read from the top.
        HANDLE first = CreateFileA(g_orderLogPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (first != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER s;
            if (GetFileSizeEx(first, &s)) {
                constexpr uint64_t kTail = 512 * 1024;
                g_orderLogSize = static_cast<uint64_t>(s.QuadPart) > kTail ? static_cast<uint64_t>(s.QuadPart) - kTail : 0;
            }
            CloseHandle(first);
        }
        Log("[contracts] engine orders are read from '%s' (from byte %llu onward)", g_orderLogPath,
            static_cast<unsigned long long>(g_orderLogSize));
        return;
    }
    HANDLE h = CreateFileA(g_orderLogPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size)) { CloseHandle(h); return; }
    if (static_cast<uint64_t>(size.QuadPart) < g_orderLogSize) g_orderLogSize = 0;   // the log was rotated
    // The ids a per-order line inherits: the parent `Queued add warehouse order` line directly above.
    // They stay valid across the "    Type: ..." lines that follow it, and are replaced by the next
    // parent line.
    uint8_t mission[16] = {}, phase[16] = {};
    bool haveIds = false;
    while (g_orderLogSize < static_cast<uint64_t>(size.QuadPart)) {
        char line[2048];
        DWORD got = 0;
        LARGE_INTEGER at;
        at.QuadPart = static_cast<LONGLONG>(g_orderLogSize);
        if (!SetFilePointerEx(h, at, nullptr, FILE_BEGIN)) break;
        if (!ReadFile(h, line, sizeof(line) - 1, &got, nullptr) || !got) break;
        line[got] = 0;
        char* const nl = strchr(line, '\n');
        if (!nl) {
            // An over-long line (no newline in a full buffer) must not stall the scan forever:
            // drop the chunk and carry on. A short tail without a newline is half a line: wait.
            if (got == sizeof(line) - 1) { g_orderLogSize += got; continue; }
            break;
        }
        g_orderLogSize += static_cast<uint64_t>(nl - line) + 1;
        *nl = 0;
        if (char* cr = strchr(line, '\r')) *cr = 0;

        if (strstr(line, "MissionWarehouseOrder") && strstr(line, "Queued add warehouse order")) {
            const char* m = strstr(line, "missionId ");
            const char* p = strstr(line, "phaseId ");
            haveIds = ParseHexId(m ? m + 10 : nullptr, mission) && ParseHexId(p ? p + 8 : nullptr, phase);
            if (haveIds) { uint8_t ours[16]; MissionLayoutSwap(mission, ours); memcpy(mission, ours, 16); }
            // The parent line repeats the first order after "orders: [" -- take that one too.
            const char* first = strstr(line, "orders: [");
            if (haveIds && first) FreezeOrder(mission, phase, first + 8);
            continue;
        }
        // A per-order line carries no ids of its own: "    Type: Deliver, LocationId: ..., Count: 7".
        if (haveIds && strstr(line, "Type:") && strstr(line, "Count:")) FreezeOrder(mission, phase, line);
        // The engine's own objective markers carry the world positions of pickup and dropoff.
        if (strstr(line, "AddToPlayerDataBank") && strstr(line, "ZonePos:") &&
            strstr(line, "objectiveId[")) FreezeObjectiveSpot(line, false);
        // The CreateMarker line carries the zoneHostId the marker's position is local to.
        if (strstr(line, "CLocalMissionPhaseMarker::CreateMarker") && strstr(line, "zoneHostId [") &&
            strstr(line, "objectiveId [")) FreezeObjectiveSpot(line, true);
    }
    CloseHandle(h);
}

// The order's boxes for one end of the contract. Pickup orders name the station the cargo has to be
// STOCKED FROM, Deliver orders the one it has to be handed over at.
static int OrderCountFor(const uint8_t* mission, int type) {
    int n = 0;
    AcquireSRWLockShared(&g_orderLock);
    for (int i = 0; i < g_orderCount; ++i)
        if (g_orders[i].type == type && !memcmp(g_orders[i].mission, mission, 16)) n += g_orders[i].count;
    ReleaseSRWLockShared(&g_orderLock);
    return n;
}

static int OrderClassFor(const uint8_t* mission, int type, char* out, size_t n) {
    int found = 0;
    out[0] = 0;
    AcquireSRWLockShared(&g_orderLock);
    for (int i = 0; i < g_orderCount; ++i) {
        if (g_orders[i].type != type || memcmp(g_orders[i].mission, mission, 16)) continue;
        if (!found) strncpy_s(out, n, g_orders[i].className, _TRUNCATE);
        ++found;
    }
    ReleaseSRWLockShared(&g_orderLock);
    return found;
}


struct ContractUnit {
    uint64_t id;                 // Engine-assigned EntityId from ShopLocalSpawnIntoGhost
    char     className[96];
    int      intendedLeg;        // Index into deliverLegs[] (0..deliverLegCount-1)
    int      deliveredAt;        // -1 = not delivered; >= 0 = locked at deliver leg index
};

struct DeliverLeg {
    int64_t  locId;              // Station id when known (0 = whichever location the player stands in)
    uint64_t entityId;           // Drop-off entity id (distance fallback)
    char     className[96];      // Cargo this leg takes; empty = any (HaulCargo default commodity)
    char     locationName[72];   // Engine order's location name ("RR_HUR_LEO"), for the log
    int      requiredUnits;      // Boxes this leg wants (set once the boxes have landed)
    int      deliveredUnits;     // Boxes locked to this leg
    bool     done;
    bool     wantGhost;          // the order demands a hand-over: every box must still be in the ghost
};

struct Running {
    uint8_t mission[16];
    const char* contract;
    const Flow* flow;
    const StandIn* hostiles;
    uint64_t meId;
    uint64_t target;
    uint64_t dropoff;
    uint64_t homeZone; double home[3];
    int step;
    uintptr_t objective;
    int ground;
    bool started;
    DWORD since;
    uint64_t npcs[kMaxNpcs]; int npcCount;
    // Contracts v4.2+: two-phase (Pickup -> Deliver) with 3-tuple verification
    // (owner_key == leg.locId, entity_id == unit.id, intendedLeg == d).
    const CargoDef* cargoDef;
    DeliverLeg      deliverLegs[kMaxDeliverLegs];
    int             deliverLegCount = 0;
    int             deliversDone = 0;
    ContractUnit    units[kMaxContractUnits];
    int             unitCount = 0;
    int             issuedUnits = 0;
    int             deliveredUnits = 0;
    int             rewardTotal = 0;
    int             paidTotal = 0;
    bool            cargoIssued = false;
    DWORD           cargoIssuedAt = 0;
    // v6: the box count is the engine order's Count, never an estimate, and the cargo is stocked
    // into the ghost only once the player stands at the pickup point with the ghost ready.
    int             orderPickupCount = 0;   // Sum of the mission's Pickup order counts (0 = no order)
    int             orderDeliverCount = 0;  // Sum of the mission's Deliver order counts
    bool            orderCountKnown = false;
    bool            orderApprox = false;    // mixed load / no order: the money uses the template tiers
    // v7: the engine's own objective markers are kept; their ZonePos lines from Game.log give us
    // the two world points without a mission module, a mission entity, or a location-name map.
    uintptr_t       keptMe = 0;             // CMissionEntity that owns the engine's objectives
    bool            spotsKnown = false;     // pickupWorld / dropoffWorld came from the markers
    double          pickupWorld[3] = {};
    double          dropoffWorld[3] = {};
    uint64_t        pickupZone = 0;         // zoneHostId of the pickup marker (zone of pickupWorld)
    uint64_t        dropoffZone = 0;        // zoneHostId of the dropoff marker
    char            pickupObjId[96] = {};
    char            dropoffObjId[96] = {};
    bool            pickupObjDone = false;
    bool            dropoffObjDone = false;
    DWORD           debounceAt = 0;         // one distance decision per second
    double          lastDistM = -1.0;
    bool            pickedUp = false;       // the pickup boxes are in the ghost and were counted
    // v6.1: the shelf check. The first box is stocked on its own and the ghost table is read back a
    // few seconds later; only a box that really lands there lets the rest of the order be stocked.
    bool            cargoProbed = false;
    DWORD           cargoProbeAt = 0;
    uint64_t        cargoProbeId = 0;
    bool            orderTakeover = false;  // v7: the engine's failure was turned into "order ready"
};
static Running g_running[kMaxOurs];
static int     g_runningCount = 0;

// ---- keep the engine's own objective markers alive ----------------------------------------------
// The engine builds pickup/dropoff objectives itself right after accept. Offline, the warehouse
// answer fails and CMissionEntity::AddRemoveObjectiveMarkerPlayer(a3 == 0) removes them. We only
// suppress that removal for a hauling contract whose orders we are taking over; every other
// add/remove goes through unchanged. The same hook remembers the CMissionEntity pointer, which is
// later used to finish those engine objectives when our own pickup/delivery gates pass.
using AddRemoveMarkerFn = char(__fastcall*)(uintptr_t me, uint64_t* marker, bool add, uint8_t flag);
static AddRemoveMarkerFn g_addRemoveMarkerOrig = nullptr;
struct KeptMe { uint8_t mission[16]; uintptr_t me; };
static KeptMe  g_keptMe[kMaxOurs];
static int     g_keptCount = 0;
static SRWLOCK g_keptLock = SRWLOCK_INIT;

static bool MissionBytesMatch(const uint8_t got[16], const uint8_t want[16], int* layout) {
    for (int mode = 0; mode < 5; ++mode) {
        uint8_t c[16];
        for (int i = 0; i < 16; ++i) {
            int src = i;
            if (mode == 1) src = (i & ~3) | (3 - (i & 3));   // reverse each 4-byte group
            else if (mode == 2) src = 15 - i;                  // reverse all 16
            else if (mode == 3) src = (i + 8) & 15;            // swap the two 8-byte halves
            else if (mode == 4) src = i < 8 ? 7 - i : 23 - i;  // log text GUID layout (MissionLayoutSwap)
            c[i] = got[src];
        }
        if (!memcmp(c, want, 16)) { if (layout) *layout = mode; return true; }
    }
    return false;
}

static bool GuidAtMe(uintptr_t me, const uint8_t want[16], int* layout) {
    if (!me) return false;
    uint8_t got[16] = {};
    __try { memcpy(got, reinterpret_cast<const void*>(me + 0x2A0), 16); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    static int probed = 0;
    if (!probed) {
        probed = 1;
        const uint64_t* q = reinterpret_cast<const uint64_t*>(got);
        Log("[contracts] marker hook: CMissionEntity %p +0x2A0 = %016llx %016llx", reinterpret_cast<void*>(me),
            static_cast<unsigned long long>(q[0]), static_cast<unsigned long long>(q[1]));
    }
    return MissionBytesMatch(got, want, layout);
}

static void RememberKeptMe(const uint8_t mission[16], uintptr_t me) {
    AcquireSRWLockExclusive(&g_keptLock);
    for (int i = 0; i < g_keptCount; ++i)
        if (!memcmp(g_keptMe[i].mission, mission, 16)) { g_keptMe[i].me = me; ReleaseSRWLockExclusive(&g_keptLock); return; }
    if (g_keptCount < kMaxOurs) {
        memcpy(g_keptMe[g_keptCount].mission, mission, 16);
        g_keptMe[g_keptCount].me = me;
        ++g_keptCount;
    }
    ReleaseSRWLockExclusive(&g_keptLock);
}

static uintptr_t CachedMissionEntity(const uint8_t mission[16]) {
    uintptr_t me = 0;
    AcquireSRWLockShared(&g_keptLock);
    for (int i = 0; i < g_keptCount; ++i)
        if (!memcmp(g_keptMe[i].mission, mission, 16)) { me = g_keptMe[i].me; break; }
    ReleaseSRWLockShared(&g_keptLock);
    return me;
}

static char __fastcall AddRemoveMarkerHook(uintptr_t me, uint64_t* marker, bool add, uint8_t flag) {
    __try {
        int layout = -1;
        for (int i = 0; i < kMaxOurs; ++i) {
            Plan& p = g_plans[i];
            if (!p.contract || !memcmp(p.mission, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16)) continue;
            if (!GuidAtMe(me, p.mission, &layout)) continue;
            // Do not require the orders to be parsed yet: the engine removes the markers within
            // ~70 ms of printing the orders, long before the 2 s log scan has them.
            // Cache the mission entity on both add and remove: the engine's AddToPlayerDataBank
            // keeps re-adding the marker every few seconds, so `add` calls happen even when no
            // removal ever does.
            const bool fresh = CachedMissionEntity(p.mission) != me;
            RememberKeptMe(p.mission, me);
            if (fresh) {
                static DWORD saidAt = 0;
                const DWORD now = GetTickCount();
                if (now - saidAt > 1000) {
                    saidAt = now;
                    Log("[contracts] marker hook: CMissionEntity %p is ours ('%s', layout %d, add=%d)",
                        reinterpret_cast<void*>(me), p.contract ? p.contract : "?", layout, add ? 1 : 0);
                }
            }
            if (!add) {
                static DWORD said = 0;
                const DWORD now = GetTickCount();
                if (now - said > 1000) {
                    said = now;
                    Log("[contracts] kept engine objective marker for '%s' (warehouse failure ignored, layout %d)",
                        p.contract ? p.contract : "?", layout);
                }
                return 1;   // do not touch the engine's objective list
            }
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_addRemoveMarkerOrig ? g_addRemoveMarkerOrig(me, marker, add, flag) : 0;
}

// The engine's CObjectiveMarkerComponent::RemoveFromPlayerDataBank (RVA 0x1CF6B50) is NOT hooked:
// detouring it and calling vtable slot 0x718 hits an int3 stub in 4.10.201 and crashes the game.
// Its marker lines in Game.log are read before the removal, so problem 1's coordinates are safe.
static void InstallObjectiveMarkerGuard() {
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] contracts: no image base for the objective marker guard"); return; }
    // CMissionEntity::AddRemoveObjectiveMarkerPlayer - keeps the older guard and caches the me.
    uint8_t* const fn = base + 0x1BD9DD0;
    static const uint8_t prologue[8] = { 0x4C, 0x8B, 0xDC, 0x45, 0x88, 0x4B, 0x20, 0x57 };
    bool same = false;
    __try { same = memcmp(fn, prologue, sizeof(prologue)) == 0; } __except (EXCEPTION_EXECUTE_HANDLER) { same = false; }
    if (!same) { Log("[!] contracts: AddRemoveObjectiveMarkerPlayer prologue mismatch at %p - not hooked", fn); return; }
    if (!HookFunction(fn, sizeof(prologue), reinterpret_cast<void*>(&AddRemoveMarkerHook),
                      reinterpret_cast<void**>(&g_addRemoveMarkerOrig))) {
        Log("[!] contracts: AddRemoveObjectiveMarkerPlayer detour failed");
        return;
    }
    Log("[+] contracts: kept engine objectives hooked at RVA 0x1BD9DD0 (removal only)");
}

using SendCommsFn = void(__fastcall*)(uintptr_t log, const uint8_t* record, const uint8_t* mission, float delay, bool flag);
static SendCommsFn g_sendComms = nullptr;
enum CommsEvent { kCommsAccept, kCommsArrive, kCommsHostiles, kCommsCleared };
struct GiverComms {
    const char* keys;
    const char* accept; const char* ambushAccept; const char* defendShipAccept; const char* defendAccept; const char* patrolAccept;
    const char* ambushArrive; const char* hostilesStart; const char* hostilesCleared; const char* defendShipStart; const char* defendShipCleared;
};
static const GiverComms kGiverComms[] = {
    { "Foxwell",
      "0d405ab0b48777f644b6d6b650ba7682", "5e4c695c3d70f79327847d53056f06a1", "464d1bfeb19f787b4c0b380edff237bf",
      "074550b1e5109e1f48276d23e58370ae", "2545e6ecbb2b42731c229bd28aba5caa", "014a790b7e9da4c29f40679d8e3fe4a1",
      "fa47a47ec5223c4b102e0583c800478d", "d84d0235ab1fc1f05a12cdcad89c6baf", "454944ef1826dbd38270d9320ccb46a0", "b04ef7bbc751198ec26618a1363f458d" },
    { "CFP|CitizensForProsperity",
      "b64fd13a618775520c217cfa2f8e19a5", "e1449c1712b7f7d1a4e5df681b8d0ba9", "d341f00c1bab41bdfe39ef65d027a4a0",
      "e6414fd7e2c995541f62865070e494bd", "8249d8e2bc746faae033052b0215b190", "65422ffb0727e4aa7c1d188c6d1ff1bb",
      "4b4ee6f02dafaf929ddde57e8b98f0a3", "cb47a5c4cb4a97b58da3bf1de81dd0b9", "17413538965ad28dd830eac956a98a98", "9849803d728e7b50e183c86a07275381" },
    { "HeadHunters",
      "e1496fc798b018c7c247a345a88a549d", "e241cd4b2e715e8b45a79bb6ce4b6dbb", "fb4a6ba6c016bfcdc35a34af48b52892",
      "e046bee69b6ab22eaed67c1b18cdaaa2", "5d43b9396faafa288a265616d21f89ae", "914bb1e68b709a10c8ac5d76ebeceeac",
      "e24b57135d59fad2af2f8246ed8d53a0", "ac420e2883254b1fed4adec409da7795", "8040682b917cbd1a1d5a11199b8b0a9f", "b6416a42c98c0b9bdd86daa0deea0998" },
    { "NorthRock",
      "7041d7e6ac8f2728bd200080254c3586", nullptr, nullptr, nullptr, nullptr, "d84ad5bf0bd8d84bfb82cbe8a19fd598",
      "bd402b0e817510ba1b1205b8458cf493", "634a5b1dc813b587650ba139545665b2", nullptr, nullptr },
    { "BountyHuntersGuild",
      "ba41112e072b7736b2b7a21be7020fb4", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr },
};

static bool MatchesAny(const char* contract, const char* kinds);

static const char* CommsRecord(const char* contract, CommsEvent event) {
    const GiverComms* g = nullptr;
    for (const GiverComms& c : kGiverComms)
        if (MatchesAny(contract, c.keys)) { g = &c; break; }
    if (!g) return nullptr;
    const bool ambush = ContainsNoCase(contract, "Ambush"), defendShip = ContainsNoCase(contract, "DefendShip");
    const bool defend = !defendShip && (ContainsNoCase(contract, "Defend") || ContainsNoCase(contract, "Escort"));
    switch (event) {
    case kCommsAccept:
        if (ContainsNoCase(contract, "BountyHuntersGuild")) {
            if (ContainsNoCase(contract, "Super") || ContainsNoCase(contract, "VeryHard")) return "dc4c362cb526bc0f505254d08f8213b0";
            if (ContainsNoCase(contract, "Hard")) return "794ec4e2e1e4f033f033a5c4f0e2f0a6";
            if (ContainsNoCase(contract, "Intro")) return "bd41e346559e35c428a13298ff5f85a2";
        }
        if (ambush && g->ambushAccept) return g->ambushAccept;
        if (defendShip && g->defendShipAccept) return g->defendShipAccept;
        if (defend && g->defendAccept) return g->defendAccept;
        if (ContainsNoCase(contract, "Patrol") && g->patrolAccept) return g->patrolAccept;
        return g->accept;
    case kCommsArrive:   return ambush ? g->ambushArrive : nullptr;
    case kCommsHostiles: return defendShip && g->defendShipStart ? g->defendShipStart : g->hostilesStart;
    case kCommsCleared:  return defendShip && g->defendShipCleared ? g->defendShipCleared : g->hostilesCleared;
    }
    return nullptr;
}

static uintptr_t EntityById(uint64_t id);

static void SendComms(const char* contract, const uint8_t mission[16], CommsEvent event, float delay = 0.0f) {
    static const char* const kNames[] = { "accept", "arrival", "hostiles inbound", "hostiles cleared" };
    const char* hex = g_sendComms && contract ? CommsRecord(contract, event) : nullptr;
    if (!hex || strlen(hex) != 32) return;
    uint8_t record[16];
    for (int i = 0; i < 16; ++i) {
        char byte[3] = { hex[i * 2], hex[i * 2 + 1], 0 };
        record[i] = static_cast<uint8_t>(strtoul(byte, nullptr, 16));
    }
    const uint64_t id = MissionPlayer(mission);
    const uintptr_t player = id ? EntityById(id) : 0;
    const uintptr_t log = player ? EntityComponent(player, "SCPlayerMissionLog") : 0;
    if (!log) return;
    g_sendComms(log, record, mission, delay, true);
    Log("[contracts] '%s': %s comms sent", contract, kNames[event]);
}

static char __fastcall EmFinishedHook(uintptr_t manager, const uint64_t* entity, uint32_t reason) {
    uint64_t id = 0;
    __try { id = entity ? *entity : 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    Log("[contracts] an environmental mission ended (entity %llu, reason %u)", static_cast<unsigned long long>(id), reason);
    InterlockedExchange(&g_emFinished, static_cast<LONG>(reason));
    return g_emFinishedOrig(manager, entity, reason);
}

// Entity ids reported by game.actors.died, 32 deep. Unknown id 0 is ignored, preserving the
// old detour's bookkeeping behavior.
static volatile LONG64 g_deaths[32];
static volatile LONG   g_deathNext = 0;

// Did this entity die recently? Pure over the ring, so it needs no game and no hook: what the game
// pack's event puts in the ring is all it looks at.
static bool DiedRecently(uint64_t id) {
    if (!id) return false;
    for (const volatile LONG64& d : g_deaths) if (static_cast<uint64_t>(d) == id) return true;
    return false;
}

// Called by the contracts built-in's game.actors.died subscription on the game thread.
void RecordContractDeath(uint64_t id) {
    if (id) InterlockedExchange64(&g_deaths[InterlockedIncrement(&g_deathNext) & 31], static_cast<LONG64>(id));
}

static const char* CryText(uintptr_t s) { return s ? reinterpret_cast<const char*>(s) : ""; }
static const char* g_objectiveStep = "";

static uintptr_t EntityById(uint64_t id) { return id ? VCall<uintptr_t>(*g_tp.entitySystem, 0x120, id) : 0; }

static double Distance(const double a[3], const double b[3]) {
    const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return sqrt(dx * dx + dy * dy + dz * dz);
}

static uintptr_t MissionEntityOf(uintptr_t module, uint64_t& id) {
    const uintptr_t entity = Rd<uint64_t>(module + 8) & kPtrMask;
    uintptr_t me = entity ? EntityComponent(entity, "MissionEntity") : 0;
    if (!me) return 0;
    id = EntityIdOfComponent(me);
    const uint64_t master = Rd<uint64_t>(me + kMasterMission);
    if (!master || master == id) return master ? me : 0;
    const uintptr_t e = EntityById(master);
    id = master;
    return e ? EntityComponent(e, "MissionEntity") : 0;
}

static uintptr_t MissionEntityById(uint64_t meId, uintptr_t& entity) {
    entity = EntityById(meId);
    const uintptr_t me = entity ? EntityComponent(entity, "MissionEntity") : 0;
    return me && Rd<uintptr_t>(Rd<uintptr_t>(me) + cg::kEntityCreateObjectiveSlot) == reinterpret_cast<uintptr_t>(g_createObjective) ? me : 0;
}

static void EndOurObjective(uintptr_t me, const uintptr_t* id) {
    VCall<void>(me, cg::kEntityEndObjective, 3, false, id, false, 0u);
}

// ---- arrival by zone parent chain (distance is not usable: the engine's Vec3Out on these
// entities returns a value in a different frame than the marker world positions). Two zones are
// "the same place" if their parent chains share any zone id; standing in a hangar whose parent is
// the DistributionCentre therefore counts as arriving at the marker parented to that centre.
constexpr int kMaxZoneChain = 24;
struct ZoneChain { uint64_t id[kMaxZoneChain]; int n = 0; };

static ZoneChain ReadZoneIds(uintptr_t zone) {
    ZoneChain c;
    __try {
        for (uintptr_t z = zone; z && c.n < kMaxZoneChain; z = ZoneParent(z)) {
            const uint64_t id = ZoneId(z);
            if (id) c.id[c.n++] = id;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return c;
}

static bool SamePlace(const ZoneChain& a, const ZoneChain& b) {
    for (int i = 0; i < a.n; ++i)
        for (int j = 0; j < b.n; ++j)
            if (a.id[i] == b.id[j]) return true;
    return false;
}

static bool AtZoneHost(uintptr_t player, uint64_t hostId) {
    if (!hostId) return false;
    const uintptr_t target = ZoneFromId(hostId);
    if (!target) return false;
    const uintptr_t here = VCall<uintptr_t>(player, 0x6B8);
    if (!here) return false;
    return SamePlace(ReadZoneIds(here), ReadZoneIds(target));
}

static bool TargetOf(const Running& r, double world[3], uintptr_t& zone) {
    const Act act = r.flow->steps[r.step].act;
    const bool drop = act == Act::Deliver;
    if (act == Act::Away || (drop && !r.dropoff)) {
        zone = ZoneFromId(r.homeZone);
        if (!zone) return false;
        LocalToWorld(zone, r.home, world);
        return true;
    }
    // v7: a hauling contract taken over from the log has no mission module and no target entity;
    // its two points came from the engine's own objective markers, so use those world coordinates.
    if (r.spotsKnown) {
        const double* const p = drop ? r.dropoffWorld : r.pickupWorld;
        memcpy(world, p, sizeof(double) * 3);
        zone = ZoneFromId(r.homeZone);
        return true;
    }
    const uintptr_t e = EntityById(drop ? r.dropoff : r.target);
    if (!e) return false;
    Vec3Out(e, 0x318, world);
    zone = VCall<uintptr_t>(e, 0x6B8);
    return zone != 0;
}

static uintptr_t PlanetZoneOf(uintptr_t zone) {
    for (int i = 0; zone && i < 16; ++i) {
        const uintptr_t parent = ZoneParent(zone);
        if (!parent) return 0;
        if (!ZoneParent(parent)) return zone;
        zone = parent;
    }
    return 0;
}

static bool UpAt(uintptr_t planet, const double world[3], double up[3]) {
    const double zero[3] = {};
    double centre[3];
    LocalToWorld(planet, zero, centre);
    double len = 0;
    for (int i = 0; i < 3; ++i) { up[i] = world[i] - centre[i]; len += up[i] * up[i]; }
    len = sqrt(len);
    if (len < 1) return false;
    for (int i = 0; i < 3; ++i) up[i] /= len;
    return true;
}

static int ProbeGround(uintptr_t zone, const double at[3], double distance) {
    const uintptr_t planet = PlanetZoneOf(zone);
    double up[3];
    if (!planet || !UpAt(planet, at, up)) return 0;
    double from[3], to[3], hit[3];
    for (int i = 0; i < 3; ++i) { from[i] = at[i] + up[i] * 25.0; to[i] = at[i] - up[i] * kGroundProbeM; }
    if (GroundRay(zone, from, to, hit)) return 1;
    return distance < kDecideSpaceM ? 0 : -1;
}

static void MarkStep(const Running& r, uintptr_t me, const uintptr_t* objective, const char* label) {
    const bool drop = r.flow->steps[r.step].act == Act::Deliver;
    uint64_t ids[1] = { drop ? r.dropoff : r.target };
    struct { uint64_t* b; uint64_t* e; uint64_t* c; } marked = { ids, ids + (ids[0] ? 1 : 0), ids + 1 };
    MarkerParams m{};
    m.objective = objective;
    m.entities = &marked;
    m.label = label;
    if (!ids[0]) { memcpy(m.pos, r.home, sizeof(m.pos)); m.zoneHost = r.homeZone; }
    m.b50 = 1;
    g_stringInit(&m.text);
    uintptr_t marker = 0;
    g_objectiveStep = "SetObjectiveMarker";
    VCall<void*>(me, cg::kEntitySetMarker, &marker, &m);
    Log("[contracts] marker for '%s' on %s: %s", CryText(*objective), ids[0] ? "the target entity" : "the spot you took the contract at",
        marker && *CryText(marker) ? "set" : "NOT set");
}

static void StartStep(Running& r, DWORD now) {
    const Step& s = r.flow->steps[r.step];
    r.objective = 0; r.started = false; r.since = now; r.npcCount = 0;
    if (r.spotsKnown) {
        // v7: the engine built the objectives; we only drive the existing pickup/dropoff gates.
        Log("[contracts] '%s' step %d/%s: using the engine's own objective '%s'", r.contract, r.step + 1,
            r.flow->name, r.step ? r.dropoffObjId : r.pickupObjId);
        return;
    }
    uintptr_t entity = 0;
    const uintptr_t me = MissionEntityById(r.meId, entity);
    if (!me) { Log("[contracts] '%s': the mission entity is gone; step %d has no objective", r.contract, r.step + 1); return; }
    g_objectiveStep = "building an objective";
    ObjectiveParams p{};
    g_locId(&p.title, s.title);
    g_locId(&p.description, s.text);
    p.order = static_cast<uint32_t>(r.step);
    p.flags = 8;
    p.q50 = 0xFFFF;
    memcpy(p.parent, r.mission, 16);
    if (!MakeCryString(&p.id, s.id)) g_stringInit(&p.id);
    g_stringInit(&p.subtitle);
    uintptr_t id = 0;
    g_objectiveStep = "CreateObjective";
    VCall<void*>(me, cg::kEntityCreateObjectiveSlot, &id, &p, true);
    const bool added = id && *CryText(id);
    Log("[contracts] '%s' step %d/%s: objective '%s' (%s / %s): %s", r.contract, r.step + 1, r.flow->name, added ? CryText(id) : s.id,
        s.title, s.text, added ? "added" : "NOT added");
    if (!added) return;
    r.objective = id;
    if (s.act == Act::Travel || s.act == Act::Deliver) MarkStep(r, me, &r.objective, s.title);
}

// The paid-out ledger: one row per mission in contracts.db, beside the wallet. rewardTotal and
// paidTotal are the two numbers a restart must not recompute, or a contract pays twice.
// The wallet and the payout rows live on one handle, defined in the wallet section far below.
static sqlite3* g_walletDb;
static bool WalletDbOpen();
static void WalletQueueDelta(int64_t amount, int currency, const char* reason);

constexpr int kMaxRewardRows = 64;
struct RewardRow { uint8_t mission[16]; int reward; int paid; };
static RewardRow g_rewardRows[kMaxRewardRows];
static int       g_rewardCount = 0;

static int RewardRowIndex(const uint8_t mission[16]) {
    for (int i = 0; i < g_rewardCount; ++i)
        if (!memcmp(g_rewardRows[i].mission, mission, 16)) return i;
    return -1;
}

static void LoadRewardRows() {
    if (!WalletDbOpen()) return;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(g_walletDb, "SELECT mission, reward, paid FROM contract_reward", -1, &q, nullptr) != SQLITE_OK) {
        Log("[!] contracts: could not read contract_reward: %s", sqlite3_errmsg(g_walletDb));
        return;
    }
    while (sqlite3_step(q) == SQLITE_ROW && g_rewardCount < kMaxRewardRows) {
        const void* const blob = sqlite3_column_blob(q, 0);
        if (!blob || sqlite3_column_bytes(q, 0) != 16) continue;
        RewardRow& row = g_rewardRows[g_rewardCount++];
        memcpy(row.mission, blob, 16);
        row.reward = sqlite3_column_int(q, 1);
        row.paid   = sqlite3_column_int(q, 2);
    }
    sqlite3_finalize(q);
    Log("[contracts] loaded %d contract reward row(s) from contracts.db", g_rewardCount);
}

// reward and paid are always written together. A row that cannot be written is logged and the caller
// keeps the in-memory value: the worst case is a duplicated payout after a crash, never a lost one.
static bool SaveRewardRow(const uint8_t mission[16], int reward, int paid) {
    if (!WalletDbOpen()) return false;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(g_walletDb,
                           "INSERT OR REPLACE INTO contract_reward(mission, reward, paid) VALUES(?1,?2,?3)",
                           -1, &q, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_blob(q, 1, mission, 16, SQLITE_TRANSIENT);
    sqlite3_bind_int(q, 2, reward);
    sqlite3_bind_int(q, 3, paid);
    const int rc = sqlite3_step(q);
    const bool ok = rc == SQLITE_DONE;
    sqlite3_finalize(q);
    if (!ok) Log("[!] contracts: could not write the payout row (%d): %s", rc, sqlite3_errmsg(g_walletDb));
    return ok;
}

// Upserts the mission's row and mirrors it into the running contract. Called when the reward is first
// read and on every payment, so a crash between two pays resumes from what was really paid.
static void NoteReward(const uint8_t mission[16], int reward, int paid, Running* r) {
    int i = RewardRowIndex(mission);
    if (i < 0) {
        if (g_rewardCount >= kMaxRewardRows) {
            // Nothing bounds how many contracts a player takes; drop the oldest row rather than refuse
            // to pay. Only a contract nobody ever finished can be affected.
            memmove(g_rewardRows, g_rewardRows + 1, sizeof(g_rewardRows[0]) * (kMaxRewardRows - 1));
            --g_rewardCount;
        }
        i = g_rewardCount++;
        memcpy(g_rewardRows[i].mission, mission, 16);
    }
    g_rewardRows[i].reward = reward;
    g_rewardRows[i].paid   = paid;
    SaveRewardRow(mission, reward, paid);
    if (r) { r->rewardTotal = reward; r->paidTotal = paid; }
}

// ---- contract cargo: issue at pickup, verify at the drop-off station, remove on finish/abandon ----
// Data model (v4.2): the order is a set of pickups and a set of delivers, each unordered, and every
// pickup is done before a deliver counts. The engine hands us one class list per definition, so with
// more than one cargo class the deliver legs are class-bucketed: a leg still knows its station
// (measured), its class (known) and its box count, but not which box a player sorted into which leg -
// the XML states no such assignment, so inventing one would only add a way to be wrong.
constexpr DWORD kIssueWaitMs = 15000;

// Deliver legs from the definition. contract_cargo.txt carries one class per deliver leg (the DCB
// generator writes the MissionItem list in deliver order), and HaulCargo names give one class per
// commodity in the name, also in order, so leg i takes class i. locId stays 0: the XML states which
// station each leg belongs to, but the running game never hands us that id next to the class list, so
// the station is whichever location the player is standing in when the leg's boxes land. The class is
// what still makes a leg exact - another commodity's box, or a shop box, cannot fill it.
static void BuildLegsFromDef(Running& r) {
    r.deliverLegCount = 0;
    for (int i = 0; i < r.cargoDef->count && r.deliverLegCount < kMaxDeliverLegs; ++i) {
        DeliverLeg& L = r.deliverLegs[r.deliverLegCount];
        L = DeliverLeg{};
        L.entityId = r.dropoff;
        // The count waits for the boxes: SyncLegWants raises it to the class's real share.
        strncpy_s(L.className, sizeof(L.className), r.cargoDef->classes[i], _TRUNCATE);
        L.wantGhost = true;   // a delivery contract hands the boxes over: they must reach the ghost
        ++r.deliverLegCount;
    }
    if (!r.deliverLegCount) {
        DeliverLeg& L = r.deliverLegs[0];
        L = DeliverLeg{};
        L.entityId = r.dropoff;
        L.wantGhost = true;
        r.deliverLegCount = 1;
    }
}


// ---- DCB fallback for the box count (v6) ---------------------------------------------------------
// Only used when the engine never logged an order for the contract (a scripted start, or a log that
// rolled before the order line). Every row is one haulcargo_* definition as its DCB template states
// it: the largest box it can use, the total minSCU of all its hauling orders, and minSCU / box
// rounded up. This is still an ESTIMATE - the real split is the server's, which is why the order's
// Count always wins and this path logs `[!] order not captured; using SCU math`.
struct ScuRow { const char* name; int boxScu; int minScu; int boxes; };
static const ScuRow kScuMath[] = {
    { "haulcargo_atob_bulk", 32, 400, 13 },
    { "haulcargo_atob_bulk_carbon", 32, 400, 13 },
    { "haulcargo_atob_bulk_cleanair_cryopods", 32, 400, 13 },
    { "haulcargo_atob_bulk_cleanair_medicalsupplies", 8, 616, 77 },
    { "haulcargo_atob_bulk_cleanair_medicalsupplies_interstellar", 8, 1304, 163 },
    { "haulcargo_atob_bulk_cleanair_moldsample", 16, 2992, 187 },
    { "haulcargo_atob_bulk_cleanair_moldtreatment", 16, 2992, 187 },
    { "haulcargo_atob_bulk_cleanair_resources", 32, 400, 13 },
    { "haulcargo_atob_bulk_cleanair_ventfilters", 16, 2992, 187 },
    { "haulcargo_atob_bulk_mixed_ironhydrofuelpressicespiritsconstmats", 24, 560, 24 },
    { "haulcargo_atob_bulk_potasium", 32, 400, 13 },
    { "haulcargo_atob_bulk_waste", 32, 400, 13 },
    { "haulcargo_atob_firesale_liquidopium", 16, 62, 4 },
    { "haulcargo_atob_firesale_liquidopium_large", 16, 2500, 157 },
    { "haulcargo_atob_firesale_liquidopium_medium", 16, 550, 35 },
    { "haulcargo_atob_gobling_intro", 1, 3, 3 },
    { "haulcargo_atob_gobling_large", 4, 180, 45 },
    { "haulcargo_atob_gobling_medium", 4, 48, 12 },
    { "haulcargo_atob_gobling_small", 1, 8, 8 },
    { "haulcargo_atob_gobling_template", 1, 3, 3 },
    { "haulcargo_atob_large_mixed_carbonpotassiumconstrmatswidow", 16, 212, 14 },
    { "haulcargo_atob_latebulk", 32, 640, 20 },
    { "haulcargo_atob_latebulk_agriculturalsupplies", 32, 640, 20 },
    { "haulcargo_atob_latebulk_aluminum", 32, 640, 20 },
    { "haulcargo_atob_latebulk_copper", 32, 640, 20 },
    { "haulcargo_atob_latebulk_potassium", 32, 640, 20 },
    { "haulcargo_atob_latebulk_processedfood", 32, 640, 20 },
    { "haulcargo_atob_latebulk_quartz", 32, 640, 20 },
    { "haulcargo_atob_latebulk_silicon", 32, 640, 20 },
    { "haulcargo_atob_small", 4, 6, 2 },
    { "haulcargo_atob_small_agriculturalsupplies", 4, 6, 2 },
    { "haulcargo_atob_small_aluminum", 4, 6, 2 },
    { "haulcargo_atob_small_carbon", 4, 6, 2 },
    { "haulcargo_atob_small_cleanair_medicalsupplies", 1, 6, 6 },
    { "haulcargo_atob_small_cleanair_medicalsupplies_interstellar", 1, 6, 6 },
    { "haulcargo_atob_small_cleanair_moldsamples", 1, 8, 8 },
    { "haulcargo_atob_small_cleanair_moldtreatment", 1, 6, 6 },
    { "haulcargo_atob_small_cleanair_moldtreatment_interstellar", 1, 8, 8 },
    { "haulcargo_atob_small_cleanair_resources", 4, 6, 2 },
    { "haulcargo_atob_small_cleanair_ventfilters", 1, 8, 8 },
    { "haulcargo_atob_small_constructionmaterials", 4, 6, 2 },
    { "haulcargo_atob_small_copper", 4, 6, 2 },
    { "haulcargo_atob_small_eletronicequipment", 4, 6, 2 },
    { "haulcargo_atob_small_hydrogen", 4, 6, 2 },
    { "haulcargo_atob_small_medicalsupplies", 4, 6, 2 },
    { "haulcargo_atob_small_potassium", 4, 6, 2 },
    { "haulcargo_atob_small_processedfood", 4, 6, 2 },
    { "haulcargo_atob_small_quartz", 4, 6, 2 },
    { "haulcargo_atob_small_rantadung", 4, 8, 2 },
    { "haulcargo_atob_small_shipammo", 4, 6, 2 },
    { "haulcargo_atob_small_silicon", 4, 6, 2 },
    { "haulcargo_atob_small_slam_unproccessed", 4, 6, 2 },
    { "haulcargo_atob_small_tungsten", 4, 6, 2 },
    { "haulcargo_atob_small_waste", 4, 6, 2 },
    { "haulcargo_atob_supply", 8, 50, 7 },
    { "haulcargo_atob_supply_carbon", 8, 50, 7 },
    { "haulcargo_atob_supply_cleanair_medicalsupplies", 4, 256, 64 },
    { "haulcargo_atob_supply_cleanair_medicalsupplies_interstellar", 4, 176, 44 },
    { "haulcargo_atob_supply_cleanair_moldsamples", 8, 296, 37 },
    { "haulcargo_atob_supply_cleanair_moldtreatment", 8, 296, 37 },
    { "haulcargo_atob_supply_cleanair_resources", 8, 50, 7 },
    { "haulcargo_atob_supply_cleanair_ventfilters", 8, 296, 37 },
    { "haulcargo_atob_supply_potassium", 8, 50, 7 },
    { "haulcargo_atob_supply_waste", 8, 50, 7 },
    { "haulcargo_atob_wtp_agriculturalsupplies", 1, 3, 3 },
    { "haulcargo_atob_wtp_medicalsupplies", 1, 3, 3 },
    { "haulcargo_atob_wtp_processedfood", 1, 3, 3 },
    { "haulcargo_atob_yardrushandfiresale", 16, 1, 1 },
    { "haulcargo_multi2tosingle_bulk", 32, 400, 13 },
    { "haulcargo_multi2tosingle_bulk_carbon", 32, 400, 13 },
    { "haulcargo_multi2tosingle_bulk_potassium", 32, 400, 13 },
    { "haulcargo_multi2tosingle_bulk_waste", 32, 400, 13 },
    { "haulcargo_multi2tosingle_small", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_aluminum", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_carbon", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_copper", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_hydrogen", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_potassium", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_quartz", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_silicon", 4, 8, 2 },
    { "haulcargo_multi2tosingle_small_waste", 4, 8, 2 },
    { "haulcargo_multi2tosingle_supply", 8, 50, 7 },
    { "haulcargo_multi2tosingle_supply_carbon", 8, 50, 7 },
    { "haulcargo_multi2tosingle_supply_potassium", 8, 50, 7 },
    { "haulcargo_multi2tosingle_supply_souv", 8, 42, 6 },
    { "haulcargo_multi2tosingle_supply_waste", 8, 50, 7 },
    { "haulcargo_multi3tosingle_bulk", 32, 396, 13 },
    { "haulcargo_multi3tosingle_bulk_carbon", 32, 396, 13 },
    { "haulcargo_multi3tosingle_bulk_potassium", 32, 396, 13 },
    { "haulcargo_multi3tosingle_bulk_waste", 32, 396, 13 },
    { "haulcargo_multi3tosingle_small", 4, 6, 2 },
    { "haulcargo_multi3tosingle_small_aluminum", 4, 6, 2 },
    { "haulcargo_multi3tosingle_small_copper", 4, 6, 2 },
    { "haulcargo_multi3tosingle_small_hydrogen", 4, 6, 2 },
    { "haulcargo_multi3tosingle_small_potassium", 4, 6, 2 },
    { "haulcargo_multi3tosingle_small_quartz", 4, 6, 2 },
    { "haulcargo_multi3tosingle_small_silicon", 4, 6, 2 },
    { "haulcargo_multi3tosingle_small_waste", 4, 6, 2 },
    { "haulcargo_multi3tosingle_supply", 8, 48, 6 },
    { "haulcargo_multi3tosingle_supply_carbon", 8, 48, 6 },
    { "haulcargo_multi3tosingle_supply_potassium", 8, 48, 6 },
    { "haulcargo_multi3tosingle_supply_waste", 8, 48, 6 },
    { "haulcargo_multi4tosingle_bulk", 32, 400, 13 },
    { "haulcargo_multi4tosingle_bulk_carbon", 32, 400, 13 },
    { "haulcargo_multi4tosingle_bulk_potassium", 32, 400, 13 },
    { "haulcargo_multi4tosingle_bulk_waste", 32, 400, 13 },
    { "haulcargo_multi4tosingle_small", 4, 6, 2 },
    { "haulcargo_multi4tosingle_small_waste", 4, 6, 2 },
    { "haulcargo_multi4tosingle_supply", 8, 48, 6 },
    { "haulcargo_multi4tosingle_supply_carbon", 8, 48, 6 },
    { "haulcargo_multi4tosingle_supply_potassium", 8, 48, 6 },
    { "haulcargo_multi4tosingle_supply_waste", 8, 48, 6 },
    { "haulcargo_singletomulti2_bulk", 32, 400, 13 },
    { "haulcargo_singletomulti2_bulk_waste", 32, 400, 13 },
    { "haulcargo_singletomulti2_small", 4, 8, 2 },
    { "haulcargo_singletomulti2_small_agriculturalsupplies", 4, 8, 2 },
    { "haulcargo_singletomulti2_small_carbon", 4, 8, 2 },
    { "haulcargo_singletomulti2_small_copper", 4, 8, 2 },
    { "haulcargo_singletomulti2_small_hydrogen", 4, 8, 2 },
    { "haulcargo_singletomulti2_small_processedfood", 4, 8, 2 },
    { "haulcargo_singletomulti2_small_quartz", 4, 8, 2 },
    { "haulcargo_singletomulti2_supply", 8, 50, 7 },
    { "haulcargo_singletomulti2_supply_carbon", 8, 50, 7 },
    { "haulcargo_singletomulti2_supply_potassium", 8, 50, 7 },
    { "haulcargo_singletomulti2_supply_waste", 8, 50, 7 },
    { "haulcargo_singletomulti3_bulk", 32, 396, 13 },
    { "haulcargo_singletomulti3_bulk_waste", 32, 396, 13 },
    { "haulcargo_singletomulti3_medium_mixed_agrisuppshydrofuelpressiceconstrmats", 4, 60, 15 },
    { "haulcargo_singletomulti3_small", 4, 6, 2 },
    { "haulcargo_singletomulti3_small_copper", 4, 6, 2 },
    { "haulcargo_singletomulti3_small_hydrogen", 4, 6, 2 },
    { "haulcargo_singletomulti3_small_processedfood", 4, 6, 2 },
    { "haulcargo_singletomulti3_supply", 8, 48, 6 },
    { "haulcargo_singletomulti3_supply_carbon", 8, 48, 6 },
    { "haulcargo_singletomulti3_supply_potassium", 8, 48, 6 },
    { "haulcargo_singletomulti3_supply_waste", 8, 48, 6 },
    { "haulcargo_singletomulti3_wtp", 2, 6, 3 },
    { "haulcargo_singletomulti4_bulk", 32, 400, 13 },
    { "haulcargo_singletomulti4_bulk_waste", 32, 400, 13 },
    { "haulcargo_singletomulti4_small", 4, 6, 2 },
    { "haulcargo_singletomulti4_small_agriculturalsupplies", 4, 6, 2 },
    { "haulcargo_singletomulti4_small_hydrogen", 4, 6, 2 },
    { "haulcargo_singletomulti4_small_processedfood", 4, 6, 2 },
    { "haulcargo_singletomulti4_supply", 8, 48, 6 },
    { "haulcargo_singletomulti4_supply_carbon", 8, 48, 6 },
    { "haulcargo_singletomulti4_supply_potassium", 8, 48, 6 },
    { "haulcargo_singletomulti4_supply_waste", 8, 48, 6 },
};

static const ScuRow* ScuRowOf(const char* contract) {
    if (!contract || !*contract) return nullptr;
    // The definitions the log and the mission use are the template names (haulcargo_atob_...).
    for (const ScuRow& r : kScuMath)
        if (!_strnicmp(contract, r.name, strlen(r.name))) return &r;
    return nullptr;
}

// ---- issuing ----------------------------------------------------------------------------------
// The stow into the ghost is asynchronous. A box counts as issued only once the mirror reports it
// live under the player's location key, so issuedUnits never includes boxes that do not exist in a
// container the deliver check can see. That also freezes the money denominator at "the boxes that
// really exist" rather than "the boxes we asked for".
//
// v6 box count. The engine expands the contract into one Pickup order and one Deliver order and
// prints `Count: 7` for both (logbackups 13 Dec 22:07, 4227-4229); 7 is the number of 4-SCU boxes,
// not a SCU figure. What the engine then does offline is fail -- `Request 1 to add warehouse orders
// failed` -- so nothing is spawned and we stock the order's own Count into the ghost ourselves.
// When no order was logged the count falls back to the DCB range and says so with [!].
static int OrderBoxesFor(const Running& r) {
    if (r.orderPickupCount > 0) return r.orderPickupCount;   // the order is the truth: no estimate
    if (!r.cargoDef) return 0;
    if (const ScuRow* row = ScuRowOf(r.contract)) {
        Log("[!] contracts: '%s': order not captured; using SCU math (%d SCU / %d per box = %d box(es), "
            "a range - the order's Count is exact)", r.contract, row->minScu, row->boxScu, row->boxes);
        return row->boxes;
    }
    // Nothing better is known: one box per listed class (the smallest honest number).
    Log("[!] contracts: '%s': order not captured and the definition has no DCB row either; %d box(es) "
        "as the minimum guess", r.contract, r.cargoDef->count);
    return r.cargoDef->count;
}

static void BuildLegsFromOrder(Running& r) {
    // Deliver legs straight from the order: the class and the count a deliver leg takes are the
    // order's own, so the leg that says `RR_HUR_LEO ... Count: 7` wants exactly those 7 boxes of
    // that class. The order's LocationId name is kept for the log; the entity id still comes from
    // the mission (the name-to-entity map does not exist offline).
    int legs = 0;
    AcquireSRWLockShared(&g_orderLock);
    for (int i = 0; i < g_orderCount && legs < kMaxDeliverLegs; ++i) {
        const EngineOrder& o = g_orders[i];
        if (o.type != kOrderTypeDeliver || memcmp(o.mission, r.mission, 16)) continue;
        DeliverLeg& L = r.deliverLegs[legs];
        L = DeliverLeg{};
        L.entityId = r.dropoff;
        strncpy_s(L.className, sizeof(L.className), o.className, _TRUNCATE);
        strncpy_s(L.locationName, sizeof(L.locationName), o.locationName, _TRUNCATE);
        L.locId = o.locationId;            // 0 when the log carries only a name
        L.requiredUnits = o.count;         // the order's Count, not a share worked out later
        L.wantGhost = true;                // a hand-over order: the boxes must reach the ghost
        ++legs;
    }
    ReleaseSRWLockShared(&g_orderLock);
    r.deliverLegCount = legs;
}

// The engine's own pickup/dropoff objectives are left alone during the haul: neither completing
// nor deleting them from the mission log. Touching them (EndObjective / service 0xB8) risks an
// engine int3 in 4.10.201; the contract's own gates drive the cargo and the payout.
static void CompleteKeptObjective(Running& r, bool pickup) {
    if (pickup) r.pickupObjDone = true; else r.dropoffObjDone = true;
}

static void IssueContractCargo(Running& r, DWORD now) {
    if (r.cargoIssued || !CargoEnabled()) return;
    if (!r.cargoDef) return;
    int boxes = OrderBoxesFor(r);
    if (boxes <= 0) return;
    const uint64_t ghost = GhostContainerId();
    if (!ghost) {
        // No ghost host: nothing can be stocked, and spawning anywhere else is what v6 forbids.
        static DWORD said = 0;
        if (now - said >= 3000) {
            said = now;
            Log("[contracts] '%s': the ghost container is not spawned yet - the %d box(es) wait for it",
                r.contract, boxes);
        }
        return;
    }
    r.cargoIssued = true;
    r.cargoIssuedAt = now;
    // The Pickup orders, in the order the engine printed them: one line per class with its own
    // Count. The Tungsten grade, for example, is 3x the 4-SCU box AND 1x the 1-SCU box -- spreading
    // boxes over classes round-robin (the old way) would stock 4 boxes of the 4-SCU class and no
    // small one. Only Pickup orders are stocked: the deliver side verifies those same boxes.
    AcquireSRWLockShared(&g_orderLock);
    for (int i = 0; i < g_orderCount && r.unitCount < kMaxContractUnits; ++i) {
        const EngineOrder& o = g_orders[i];
        if (o.type != kOrderTypePickup || memcmp(o.mission, r.mission, 16)) continue;
        for (int b = 0; b < o.count && r.unitCount < kMaxContractUnits; ++b) {
            uint64_t id = 0;
            bool ok = false;
            __try { ok = ShopLocalSpawnIntoGhost(o.className, id); } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
            if (!ok || !id) {
                Log("[!] contracts: '%s': a box of '%s' could NOT be stocked into the ghost", r.contract, o.className);
                continue;
            }
            ContractUnit& u = r.units[r.unitCount];
            u = ContractUnit{};
            u.id = id;
            u.intendedLeg = -1;
            u.deliveredAt = -1;
            strncpy_s(u.className, sizeof(u.className), o.className, _TRUNCATE);
            ++r.unitCount;
            WarehouseOfflineNoteOwnBox(id);
        }
    }
    ReleaseSRWLockShared(&g_orderLock);
    if (!r.unitCount)
        Log("[!] contracts: '%s': no box could be stocked; it cannot be delivered", r.contract);
    else
        Log("[contracts] '%s': issued %d box(es) into the ghost (order Count %d, ghost 0x%llx)", r.contract,
            r.unitCount, boxes, static_cast<unsigned long long>(ghost));
}

// ---- pickup gate (v6) --------------------------------------------------------------------------
// Three conditions, in this order:
//   1. the contract is on its deliver leg (the pickup point was reached),
//   2. the player stands within 100 m of the pickup entity (one decision per second),
//   3. the ghost container host exists -- no inventory UI has to be opened first.
// Then the order's Count boxes are stocked into the ghost and the pickup objective is closed. The
// engine's own state for this order is "add warehouse orders failed" (it cannot spawn offline), so
// the engine never fills the shelf; that is exactly the state this takeover covers.
constexpr double kHaulRadiusM = 100.0;
constexpr DWORD  kPickupDebounceMs = 1000;

// ---- the ghost's cargo shelf has to be OUR shelf -------------------------------------------------
// ShopLocalSpawnIntoGhost spawns each box out of sight below the player and stows it into the armory
// ghost. The ghost is a container host, not a shelf the player can walk up to, so a box left in it
// is a hidden box rather than hauled cargo -- which is why the old flow needed "open the inventory
// once": the ghost's table is what the inventory UI shows. Before handing out a whole order that
// lesson is checked on ONE box: stock it, and if it is not in the ghost a few seconds later, hand the
// order back with a log line instead of stocking boxes nobody can reach.

static void TickPickupGate(Running& r, DWORD now) {
    if (r.cargoIssued || r.pickedUp || !r.cargoDef) return;
    if (r.step < 0 || r.step >= 2) return;
    const Act act = r.flow->steps[r.step].act;
    if (act != Act::Deliver) return;   // still travelling to the pickup point
    if (now - r.debounceAt < kPickupDebounceMs) return;
    r.debounceAt = now;
    uintptr_t actor = 0, player = 0;
    if (!GetLocalPlayer(actor, player)) return;
    double you[3];
    Vec3Out(player, 0x318, you);
    double at[3] = {};
    uintptr_t zone = 0;
    double dist = -1.0;
    if (TargetOf(r, at, zone)) dist = Distance(at, you);
    r.lastDistM = dist;
    // Arrival is decided by the marker's zone parent chain, not distance: the engine's position
    // readback is in a different frame, so dist is logged for diagnostics but never gates.
    const bool byZone = AtZoneHost(player, r.pickupZone);
    if (!byZone && (dist < 0.0 || dist > kHaulRadiusM)) return;   // not at the pickup yet
    const uint64_t ghost = GhostContainerId();
    if (!ghost) {
        static DWORD said = 0;
        if (now - said >= 5000) {
            said = now;
            Log("[contracts] '%s': you're at the pickup point (%.0f m) but the ghost container is not spawned "
                "yet - nothing is stocked until it is", r.contract, dist);
        }
        return;
    }
    Log("[contracts] '%s': at the pickup point (zone host %llu, %s; %.0f m) with the ghost ready (0x%llx) - stocking the order",
        r.contract, static_cast<unsigned long long>(r.pickupZone), byZone ? "zone chain" : "distance",
        dist, static_cast<unsigned long long>(ghost));
    // The one-box self-check (see above): the first time this threshold is crossed, stock the first
    // box's class into the ghost and report whether it actually landed in the ghost's table. The
    // order is only handed back on the first failure -- `probed` keeps it from looping.
    if (!r.cargoProbed) {
        r.cargoProbed = true;
        r.cargoProbeAt = now;
        r.cargoProbeId = 0;
        const char* const first = r.cargoDef->classes[0];
        bool ok = false;
        __try { ok = ShopLocalSpawnIntoGhost(first, r.cargoProbeId); } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        if (ok) WarehouseOfflineNoteOwnBox(r.cargoProbeId);
        Log("[contracts] '%s': shelf check - first box of '%s' %s (entity 0x%llx)", r.contract, first,
            ok ? "queued into the ghost" : "could NOT be queued",
            static_cast<unsigned long long>(r.cargoProbeId));
        return;
    }
    IssueContractCargo(r, now);
    if (r.cargoIssued) {
        r.pickedUp = true;
        if (r.spotsKnown) CompleteKeptObjective(r, true);
    }
}

// Told apart from TickPickupGate: the shelf check needs a few seconds for the stow to land, and the
// pickup gate debounces itself, so it is read here every tick.
static void TickShelfCheck(Running& r, DWORD now) {
    if (!r.cargoProbed || r.cargoIssued) return;
    if (now - r.cargoProbeAt < 4000) return;
    const uint64_t ghost = GhostContainerId();
    bool landed = false;
    if (r.cargoProbeId && ghost) {
        __try { landed = GhostHasItem(ghost, r.cargoProbeId); } __except (EXCEPTION_EXECUTE_HANDLER) { landed = false; }
    }
    if (landed) {
        Log("[contracts] '%s': shelf check passed - the box is in the ghost's table, stocking the rest", r.contract);
        return;   // the pickup gate's next pass calls IssueContractCargo
    }
    Log("[!] contracts: '%s' is NOT taken over: a box stocked into the ghost does not end up in the ghost's "
        "shelf table (entity 0x%llx). Stocking the order would hand out cargo that is nowhere. Log line for "
        "the fix, not a guess: the ghost's table needs to be the one the freight elevator shows",
        r.contract, static_cast<unsigned long long>(r.cargoProbeId));
    r.cargoProbed = false;
    r.pickedUp = false;
    r.cargoIssued = false;
    r.orderTakeover = false;   // our objectives are dropped; CIG's own remain untouched
}

static int UnitsLeft(const Running& r) {
    int n = 0;
    for (int i = 0; i < r.unitCount; ++i)
        if (r.units[i].id && r.units[i].deliveredAt == -1) ++n;
    return n;
}

// How many boxes a leg of class `cls` should take out of the ones still undelivered. With the class
// not known (HaulCargo definitions that fell back to the default commodity) the single leg takes all.
static bool LegClassMatches(const char* cls, const ContractUnit& u) {
    if (!cls[0]) return true;                       // no class known: the leg takes anything
    // Exact name first. The alias list covers the HaulCargo fallback, where a class is only known
    // through a broad name (Scrap boxes are filed under construction-material scrap in the DCB).
    if (strcmp(u.className, cls) == 0) return true;
    for (const HaulingAlias* a = kHaulingAliases; a->resourceClass; ++a)
        if (!strcmp(cls, a->resourceClass) && !strcmp(u.className, a->boxClass)) return true;
    return false;
}

static int LegWant(const Running& r, int leg) {
    const char* const cls = r.deliverLegs[leg].className;
    if (!cls[0]) return UnitsLeft(r);
    int n = 0;
    for (int i = 0; i < r.unitCount; ++i) {
        const ContractUnit& u = r.units[i];
        if (u.id && u.deliveredAt == -1 && LegClassMatches(cls, u)) ++n;
    }
    return n;
}

// A leg takes exactly its own class: the class check and the entity id together are what makes the
// verification a triple instead of a pair.
static bool LegTakes(const Running& r, int leg, const ContractUnit& u) {
    return LegClassMatches(r.deliverLegs[leg].className, u);
}

// Raises each leg's want to every box of its class that actually landed, and drops a class whose
// boxes all failed to spawn - a leg that can never be filled would otherwise block the payout. Only
// called while boxes exist (from RefreshIssuedUnits), never before the spawn.
static void SyncLegWants(Running& r) {
    int kept = 0;
    for (int d = 0; d < r.deliverLegCount; ++d) {
        // The order's Count is the leg's requirement when it was captured; the landed boxes only
        // cap it (a spawn that failed must not leave a leg that can never be filled).
        int want = r.deliverLegs[d].requiredUnits > 0 && r.orderCountKnown ? r.deliverLegs[d].requiredUnits : LegWant(r, d);
        const int landed = LegWant(r, d);
        if (want > landed) {
            if (r.orderCountKnown)
                Log("[!] contracts: '%s': leg %d asked for %d box(es) but only %d of its class landed",
                    r.contract, d + 1, want, landed);
            want = landed;
        }
        if (want <= 0) continue;
        if (kept != d) r.deliverLegs[kept] = r.deliverLegs[d];
        r.deliverLegs[kept].requiredUnits = want;
        ++kept;
    }
    if (kept != r.deliverLegCount) {
        Log("[contracts] '%s': %d deliver leg(s) have no box of their class and are dropped", r.contract,
            r.deliverLegCount - kept);
        r.deliverLegCount = kept;
        if (!kept) Log("[!] contracts: '%s': no deliver leg survives - it cannot pay", r.contract);
    }
}

// Promotes the boxes that reached the ghost into issuedUnits, and reads the reward once. Reading it
// here (mission log still alive) is what lets the last payment be exact: once the engine ends the
// contract the log is gone and the reward reads 0.
static void RefreshIssuedUnits(Running& r, DWORD now) {
    if (!r.cargoIssued || r.issuedUnits >= r.unitCount) return;
    // v6: "reached the ghost" is read off the ghost's own 80B table by entity id, exactly what the
    // deliver check uses. The mirror's location key is no longer a precondition - a box that landed
    // in the ghost counts even before the projection wrote a row for it.
    const uint64_t ghost = GhostContainerId();
    if (!ghost) {
        if (now - r.cargoIssuedAt >= kIssueWaitMs)
            Log("[!] contracts: '%s': the ghost container is gone; %d box(es) can't be counted", r.contract, r.unitCount);
        return;
    }
    int live = 0;
    for (int i = 0; i < r.unitCount; ++i) {
        const ContractUnit& u = r.units[i];
        if (!u.id || u.deliveredAt != -1) continue;
        bool inGhost = false;
        __try { inGhost = GhostHasItem(ghost, u.id); } __except (EXCEPTION_EXECUTE_HANDLER) { inGhost = false; }
        if (inGhost) ++live;
    }
    if (live > r.issuedUnits) {
        r.issuedUnits = live;
        Log("[contracts] '%s': %d of %d box(es) are live in the ghost (0x%llx)", r.contract, r.issuedUnits,
            r.unitCount, static_cast<unsigned long long>(ghost));
        SyncLegWants(r);
    }
    if (r.rewardTotal <= 0 && r.issuedUnits > 0) {
        uintptr_t actor = 0, player = 0;
        const uintptr_t log = g_endMission && GetLocalPlayer(actor, player) ? EntityComponent(player, "SCPlayerMissionLog") : 0;
        const uintptr_t entry = log && g_findEntry ? g_findEntry(log, r.mission) : 0;
        const int reward = entry && g_totalReward ? g_totalReward(entry) : 0;
        if (reward > 0) {
            // A row from an earlier session already knows what was paid; keep that paid amount.
            const int row = RewardRowIndex(r.mission);
            const int paid = row >= 0 ? g_rewardRows[row].paid : 0;
            NoteReward(r.mission, reward, paid, &r);
            Log("[contracts] '%s': reward %d aUEC cached (%d already paid)", r.contract, r.rewardTotal, r.paidTotal);
        }
    }
    if (now - r.cargoIssuedAt >= kIssueWaitMs && r.issuedUnits < r.unitCount)
        Log("[!] contracts: '%s': only %d of %d box(es) reached the ghost within %lu s; the rest stay lost",
            r.contract, r.issuedUnits, r.unitCount, static_cast<unsigned long>(kIssueWaitMs / 1000));
}

static void Finish(Running& r);

// ---- station stays ------------------------------------------------------------------------------
// When the definition does not name a station (locId 0), "the station" is the location the player is
// in when a leg's boxes first land. Those boxes belong to that stay and to no other: carrying them to
// the next station and unloading there is not a delivery of that leg, and would otherwise hand a
// multi-stop contract its whole payout at the first stop.
constexpr int kMaxStations = kMaxDeliverLegs + 2;
struct StationStay { uint8_t mission[16]; uint32_t loc; uint32_t legs; DWORD since; };
static StationStay g_stays[kMaxOurs];
static SRWLOCK     g_stayLock = SRWLOCK_INIT;

static void NoteStation(const uint8_t mission[16], uint32_t loc) {
    if (!loc) return;
    AcquireSRWLockExclusive(&g_stayLock);
    StationStay* slot = nullptr;
    StationStay* oldest = &g_stays[0];
    for (StationStay& s : g_stays) {
        if (!memcmp(s.mission, mission, 16) && s.loc == loc) { slot = &s; break; }
        if (!s.loc || s.since < oldest->since) oldest = &s;
    }
    if (!slot) {
        slot = oldest;
        memcpy(slot->mission, mission, 16);
        slot->loc = loc;
        slot->legs = 0;
    }
    slot->since = GetTickCount();
    ReleaseSRWLockExclusive(&g_stayLock);
}

static uint32_t StayLegs(const uint8_t mission[16], uint32_t loc) {
    uint32_t legs = 0;
    AcquireSRWLockShared(&g_stayLock);
    for (const StationStay& s : g_stays)
        if (s.loc && s.loc == loc && !memcmp(s.mission, mission, 16)) { legs = s.legs; break; }
    ReleaseSRWLockShared(&g_stayLock);
    return legs;
}

static void MarkStayLeg(const uint8_t mission[16], uint32_t loc, int leg) {
    AcquireSRWLockExclusive(&g_stayLock);
    for (StationStay& s : g_stays)
        if (s.loc == loc && !memcmp(s.mission, mission, 16)) { s.legs |= 1u << leg; s.since = GetTickCount(); break; }
    ReleaseSRWLockExclusive(&g_stayLock);
}

static void ForgetStays(const uint8_t mission[16]) {
    AcquireSRWLockExclusive(&g_stayLock);
    for (StationStay& s : g_stays)
        if (!memcmp(s.mission, mission, 16)) memset(&s, 0, sizeof(s));
    ReleaseSRWLockExclusive(&g_stayLock);
}

// ---- paying -----------------------------------------------------------------------------------
// Proportional, integer, completed by the last box: reward * delivered / issued at every step, then
// reward - paidTotal once delivered == issued, so rounding never leaves a few aUEC behind.
// v6 keeps this as the main path for every delivery contract whose box count is known. The only
// exception is an "approximate" order - a mixed load (several resources, split at runtime) or a
// contract whose order was never logged - where there is no honest per-box denominator: those use
// the template's own partial-reward tiers (76-99% x0.76, 51-75% x0.45, 26-50% x0.15, 0-25% x0).
static int PartialTier(int delivered, int issued) {
    if (issued <= 0) return 0;
    const int pct = static_cast<int>(static_cast<long long>(delivered) * 100 / issued);
    if (pct >= 76) return 76;
    if (pct >= 51) return 45;
    if (pct >= 26) return 15;
    return 0;
}

static void PayProportional(Running& r) {
    const int issued = r.issuedUnits > 0 ? r.issuedUnits : r.unitCount;
    if (r.rewardTotal <= 0 || issued <= 0) return;
    int target = 0;
    const bool approx = r.orderApprox || !r.orderCountKnown;
    if (approx) {
        const int tier = PartialTier(r.deliveredUnits, issued);
        target = static_cast<int>(static_cast<long long>(r.rewardTotal) * tier / 100);
        Log("[contracts] '%s': approximate order (%s) -> %d%% of the reward tier (%d/%d box(es))", r.contract,
            r.orderApprox ? "mixed load" : "no order logged", tier, r.deliveredUnits, issued);
    } else {
        target = static_cast<int>(static_cast<long long>(r.rewardTotal) * r.deliveredUnits / issued);
    }
    if (r.deliveredUnits >= issued) target = r.rewardTotal;
    const int delta = target - r.paidTotal;
    if (delta <= 0) return;
    r.paidTotal = target;
    NoteReward(r.mission, r.rewardTotal, r.paidTotal, &r);
    WalletQueueDelta(delta, 1, "contract:cargo-leg");
    Log("[contracts] '%s': %d/%d box(es) delivered -> paid %d (total %d/%d aUEC, %s)", r.contract,
        r.deliveredUnits, issued, delta, r.paidTotal, r.rewardTotal, approx ? "tier" : "per box");
}

// ---- delivery check ---------------------------------------------------------------------------
// v6: a hand-over leg completes only when every box this leg wants is still in the ghost container,
// matched by the entity id the spawn returned (GhostHasItem scans the ghost's own 80B table), and
// the player stands within 100 m of the drop-off. A leg that names a numeric location also has to
// be at that location; an order that only printed a location NAME is judged by distance alone,
// because offline there is no name-to-id map to match it against.
static void TickDeliveries(Running& r, DWORD now) {
    if (!r.deliverLegCount) return;
    // Boxes only exist after the pickup step, so issuing is the "deliveries are open" gate.
    // Written as "explicitly issued" because default-initialised BOOLs cannot be trusted to be false.
    if (!r.cargoIssued) return;
    // v6: the deliver end is checked from the ghost container's own 80B table (GhostHasItem), which
    // needs no location key and no mirror row. GhostPersistLiveLocation is not required any more:
    // the boxes were stocked by entity id and the order demands exactly those ids still in the ghost.
    const uint64_t ghost = GhostContainerId();
    if (!ghost) return;
    uint32_t live = 0;
    const bool haveLoc = GhostPersistLiveLocation(live) && live;
    // Distance to the drop-off, once per second, exactly like the pickup end. The order's location
    // name is informational: the mission's own drop-off entity is what is measured.
    bool atDropoff = false;
    uintptr_t actor = 0, player = 0;
    if (GetLocalPlayer(actor, player)) {
        // Zone parent chain is the arrival test; distance is diagnostics only.
        atDropoff = AtZoneHost(player, r.dropoffZone);
        if (r.debounceAt == 0 || now - r.debounceAt >= kPickupDebounceMs) {
            double you[3], at[3] = {};
            Vec3Out(player, 0x318, you);
            uintptr_t zone = 0;
            if (TargetOf(r, at, zone)) r.lastDistM = Distance(at, you);
        }
    }
    for (int d = 0; d < r.deliverLegCount; ++d) {
        DeliverLeg& L = r.deliverLegs[d];
        if (L.done) continue;
        if (!L.wantGhost) continue;               // only a hand-over leg completes anything
        if (L.locId && static_cast<uint32_t>(L.locId) != live) continue;
        if (!atDropoff && r.lastDistM >= 0.0 && r.lastDistM > kHaulRadiusM) continue;   // not at the drop (zone chain or distance)
        int landed = 0;
        int present = 0, total = 0;
        for (int i = 0; i < r.unitCount; ++i) {
            ContractUnit& u = r.units[i];
            if (!u.id || u.deliveredAt >= 0) continue;
            if (!LegTakes(r, d, u)) continue;
            ++total;
            // The hard rule: the box must still be in the CURRENT ghost container, checked by entity
            // id (GhostHasItem is a read-only scan of the ghost's own 80B table).
            bool inGhost = false;
            __try { inGhost = GhostHasItem(ghost, u.id); } __except (EXCEPTION_EXECUTE_HANDLER) { inGhost = false; }
            if (!inGhost) continue;
            ++present;
            u.deliveredAt = d;
            ++L.deliveredUnits;
            ++r.deliveredUnits;
            ++landed;
        }
        if (landed) {
            if (haveLoc && !L.locId) MarkStayLeg(r.mission, live, d);
            Log("[contracts] '%s': %d box(es) in the ghost for leg %d (%s, %d/%d)", r.contract, landed, d + 1,
                L.locationName[0] ? L.locationName : "no location name", L.deliveredUnits, L.requiredUnits);
        }
        if (L.requiredUnits > 0 && L.deliveredUnits >= L.requiredUnits) {
            L.done = true;
            ++r.deliversDone;
            Log("[contracts] '%s': delivery %d/%d done - %d/%d box(es) in the ghost", r.contract, r.deliversDone,
                r.deliverLegCount, present, total);
            PayProportional(r);
            if (r.deliversDone >= r.deliverLegCount) { Finish(r); return; }
        } else if (total > 0) {
            static DWORD said = 0;
            if (now - said >= 5000) {
                said = now;
                Log("[contracts] '%s': leg %d wants %d box(es) in the ghost, %d of %d are there (%.0f m from the drop-off)",
                    r.contract, d + 1, L.requiredUnits, present, total, r.lastDistM);
            }
        }
    }
}

// ---- removal ----------------------------------------------------------------------------------
// Takes back what is still ours in the ghost. The engine's own eraser keeps the container counters
// right, and the mirror row is marked taken so a replay never brings the box back. Boxes the player
// already carried into a ship or a backpack are left where they are: the ghost is the only basin we
// can reach, and pulling cargo out of a ship is worse than letting it go. Delivered boxes are the
// mission giver's once they are delivered (all = false skips them); on a completed contract they are
// taken as well, wherever the player still stands, and marked taken so no station replays them.
static void RemoveContractCargo(Running& r, bool all, int* issued = nullptr) {
    int expected = 0, removed = 0;
    const uint64_t ghost = GhostContainerId();
    uint32_t loc = 0;
    const bool haveLoc = GhostPersistLiveLocation(loc) && loc;
    for (int i = 0; i < r.unitCount; ++i) {
        ContractUnit& u = r.units[i];
        if (!u.id) continue;
        if (!all && u.deliveredAt >= 0) continue;   // a delivered box was already settled
        ++expected;
        bool ok = false;
        if (ghost) __try { ok = ContainerEraseItem(ghost, u.id); } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        if (ok) ++removed;
        if (haveLoc) GhostPersistMarkTaken(loc, u.id);
        u.id = 0;
        u.deliveredAt = -2;
    }
    if (issued) *issued = expected;
    if (expected)
        Log("[contracts] '%s': removed %d/%d box(es) from the ghost%s", r.contract, removed, expected,
            removed < expected ? " - the rest is not in the ghost, it stays with you" : "");
    r.unitCount = 0;
    r.issuedUnits = 0;
    ForgetStays(r.mission);
}

// Drop-off gate for the fallbacks only: a cargo contract whose station never resolved, or one with
// no legs at all. The main path never reaches this - there the boxes themselves finish the step.
static bool CanDeliver(const Running& r, DWORD now) {
    if (!r.cargoDef || !CargoEnabled()) return true;
    if (r.deliverLegCount) return false;
    if (r.issuedUnits > 0) return true;
    // Throttle "how far behind the mirror is" to once per second.
    static DWORD lastLog = 0;
    if (now - lastLog >= 1000) {
        lastLog = now;
        Log("[contracts] '%s': no box has reached the ghost yet (%d queued) - not completing", r.contract, r.unitCount);
    }
    return false;
}

static void Finish(Running& r);

static void NextStep(Running& r, DWORD now) {
    uintptr_t entity = 0;
    if (r.objective) if (const uintptr_t me = MissionEntityById(r.meId, entity)) EndOurObjective(me, &r.objective);
    if (r.step >= 0 && r.step < 2 && r.flow->steps[r.step].act == Act::Fight && r.started) SendComms(r.contract, r.mission, kCommsCleared);
    const int ground = r.ground;
    if (++r.step >= 2 || r.flow->steps[r.step].act == Act::None) { Finish(r); return; }
    // v6: the pickup boxes are NOT issued here. Reaching the pickup point only opens step 1; the
    // contract cargo is stocked into the ghost by TickPickupGate once the player stands within
    // 100 m of the pickup and the ghost container exists (no inventory UI has to be opened first).
    StartStep(r, now);
    r.ground = r.flow->steps[r.step].act == Act::Deliver ? -1 : ground;
}

static int HostileCount(const char* contract) {
    if (ContainsNoCase(contract, "VeryEasy") || ContainsNoCase(contract, "Intro")) return 3;
    if (ContainsNoCase(contract, "VeryHard") || ContainsNoCase(contract, "Super")) return 7;
    if (ContainsNoCase(contract, "Hard")) return 6;
    if (ContainsNoCase(contract, "Medium")) return 5;
    return 4;
}

static int SpawnGroundHostiles(Running& r, uintptr_t zone, const double at[3]) {
    const uintptr_t planet = PlanetZoneOf(zone);
    const uint64_t zoneId = ZoneId(zone);
    double up[3];
    if (!planet || !zoneId || !UpAt(planet, at, up)) return 0;
    double a[3] = { 1, 0, 0 };
    if (fabs(up[0]) > 0.9) { a[0] = 0; a[1] = 1; }
    double t1[3] = { up[1] * a[2] - up[2] * a[1], up[2] * a[0] - up[0] * a[2], up[0] * a[1] - up[1] * a[0] };
    const double l1 = sqrt(t1[0] * t1[0] + t1[1] * t1[1] + t1[2] * t1[2]);
    for (double& v : t1) v /= l1;
    const double t2[3] = { up[1] * t1[2] - up[2] * t1[1], up[2] * t1[0] - up[0] * t1[2], up[0] * t1[1] - up[1] * t1[0] };
    double atL[3], tipW[3], tipL[3], u[3];
    for (int i = 0; i < 3; ++i) tipW[i] = at[i] + up[i];
    if (!WorldToLocal(zone, at, atL) || !WorldToLocal(zone, tipW, tipL)) return 0;
    for (int i = 0; i < 3; ++i) u[i] = tipL[i] - atL[i];
    const double lu = sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    for (double& v : u) v /= lu;
    double rot[4] = { -u[1], u[0], 0, 1 + u[2] };
    const double lr = sqrt(rot[0] * rot[0] + rot[1] * rot[1] + rot[3] * rot[3]);
    if (lr < 1e-6) { rot[0] = 1; rot[1] = 0; rot[3] = 0; } else for (double& v : rot) v /= lr;
    const int want = HostileCount(r.contract);
    const int kinds = static_cast<int>(sizeof(kGroundEnemies) / sizeof(kGroundEnemies[0]));
    for (int i = 0; i < want && r.npcCount < kMaxNpcs; ++i) {
        const double angle = i * 6.283185307179586 / want + 0.4, radius = 10.0 + (i % 3) * 8.0;
        double p[3], from[3], to[3], hit[3], local[3];
        for (int k = 0; k < 3; ++k) p[k] = at[k] + (t1[k] * cos(angle) + t2[k] * sin(angle)) * radius;
        for (int k = 0; k < 3; ++k) { from[k] = p[k] + up[k] * 4.0; to[k] = p[k] - up[k] * 40.0; }
        if (GroundRay(zone, from, to, hit)) memcpy(p, hit, sizeof(p));
        for (int k = 0; k < 3; ++k) p[k] += up[k] * 0.1;
        if (!WorldToLocal(zone, p, local)) continue;
        const char* cls = kGroundEnemies[(i + r.mission[3]) % kinds];
        uint64_t id = 0;
        const char* err = SpawnEntityInZone(cls, zoneId, local, rot, id);
        if (err || !id) { Log("[contracts] couldn't put %s at the location: %s", cls, err ? err : "no entity"); continue; }
        r.npcs[r.npcCount++] = id;
    }
    return r.npcCount;
}

static void StartFight(Running& r, uintptr_t zone, const double at[3]) {
    r.started = true;
    const bool arriveComms = CommsRecord(r.contract, kCommsArrive) != nullptr;
    SendComms(r.contract, r.mission, kCommsArrive);
    SendComms(r.contract, r.mission, kCommsHostiles, arriveComms ? 8.0f : 0.0f);
    if (r.ground == 1 && SpawnGroundHostiles(r, zone, at)) {
        Log("[contracts] '%s': %d hostiles on foot at the location", r.contract, r.npcCount);
        return;
    }
    if (r.ground == 1) Log("[contracts] '%s': no hostiles could be put on the ground there; pirates in the sky instead", r.contract);
    r.ground = 0;
    Log("[contracts] '%s': hostiles inbound ('%s')", r.contract, r.hostiles->name);
    StartMissionNearPlayer(r.hostiles->missionId, r.hostiles->name, kHostilesMinM, kHostilesMaxM);
}

static void UpdateGroundHostiles(Running& r) {
    for (int i = 0; i < r.npcCount; ) {
        if (DiedRecently(r.npcs[i]) || !EntityById(r.npcs[i])) { r.npcs[i] = r.npcs[--r.npcCount]; continue; }
        ++i;
    }
}

static uint64_t DropoffFor(const uint8_t mission[16], uint64_t target) {
    uintptr_t mods[16];
    int n = 0;
    AcquireSRWLockShared(&g_moduleLock);
    for (const Module& m : g_modules) {
        uint8_t id[16];
        if (m.module && n < 16 && ModuleMission(m.module, id) && !memcmp(id, mission, 16)) mods[n++] = m.module;
    }
    ReleaseSRWLockShared(&g_moduleLock);
    const uintptr_t t = EntityById(target);
    if (!t) return 0;
    double at[3];
    Vec3Out(t, 0x318, at);
    uint64_t best = 0;
    double farthest = kMinDropoffM;
    for (int i = 0; i < n; ++i) {
        const uint64_t id = EntityIdOfComponent(mods[i]);
        const uintptr_t e = id && id != target ? EntityById(id) : 0;
        if (!e) continue;
        double p[3];
        Vec3Out(e, 0x318, p);
        const double d = Distance(p, at);
        if (d > farthest) { farthest = d; best = id; }
    }
    return best;
}

static void StartContract(uintptr_t module, Plan& plan) {
    plan.done = true;
    uint64_t meId = 0;
    g_objectiveStep = "finding the mission entity";
    const uintptr_t me = MissionEntityOf(module, meId);
    if (!me || !meId) { Log("[contracts] our mission has no mission entity to put objectives on"); return; }
    if (!g_createObjective || Rd<uintptr_t>(Rd<uintptr_t>(me) + cg::kEntityCreateObjectiveSlot) != reinterpret_cast<uintptr_t>(g_createObjective)) {
        Log("[contracts] the mission entity isn't the CMissionEntity we know; no objectives added");
        return;
    }
    if (g_runningCount >= kMaxOurs) { Log("[contracts] too many running contracts; this one gets no objectives"); return; }
    Running& r = g_running[g_runningCount++];
    r = Running{};
    memcpy(r.mission, plan.mission, 16);
    r.contract = plan.contract ? plan.contract : "?";
    r.cargoDef = CargoEnabled() ? plan.cargo : nullptr;
    if (r.cargoDef) {
        Log("[contracts] '%s': cargo contract - %d class(es) from the order table", r.contract, r.cargoDef->count);
    } else if (CargoEnabled() && plan.contract) {
        // No contract_cargo.txt row: either a HaulCargo definition (the DCB generator drops its
        // MissionItem for mixed loads) or a delivery definition that never had one. Recover the class
        // list from the definition name, and share the recovered row so the plan stays consistent.
        char classes[kMaxCargoPerDef][96];
        const int n = HaulingCargoClassesFor(plan.contract, classes, kMaxCargoPerDef);
        if (n > 0) {
            if (g_cargoDefCount < kMaxCargoDefs) {
                CargoDef& d = g_cargoDefs[g_cargoDefCount++];
                memset(&d, 0, sizeof(d));
                strncpy_s(d.name, sizeof(d.name), plan.contract, _TRUNCATE);
                for (int i = 0; i < n; ++i) strncpy_s(d.classes[i], sizeof(d.classes[i]), classes[i], _TRUNCATE);
                d.count = n;
                r.cargoDef = &d;
            }
            Log("[contracts] '%s': cargo recovered from the definition name - %d class(es)", r.contract, n);
        }
    }
    r.flow = &FlowFor(r.contract);
    r.hostiles = &kStandIns[sizeof(kStandIns) / sizeof(kStandIns[0]) - 1];
    for (const StandIn& s : kStandIns)
        if (*s.kind && ContainsNoCase(r.contract, s.kind)) { r.hostiles = &s; break; }
    r.meId = meId;
    r.target = EntityIdOfComponent(module);
    if (!r.target || !EntityById(r.target)) r.target = meId;
    r.ground = -1;
    uintptr_t actor = 0, player = 0;
    if (GetLocalPlayer(actor, player)) {
        const uintptr_t zone = VCall<uintptr_t>(player, 0x6B8);
        r.homeZone = zone ? ZoneId(zone) : 0;
        Vec3Out(player, 0x2B8, r.home);
        if (g_addActivePlayer) g_addActivePlayer(me, LocalPlayerEntityId(), true);
    }
    if (r.flow->steps[1].act == Act::Deliver) {
        r.dropoff = DropoffFor(r.mission, r.target);
        // Cargo contracts run the two-phase machine from here on: the pickup issue happens once the
        // player stands at the pickup point (IssueContractCargo), and only boxes that reach a
        // drop-off station are paid for.
        if (r.cargoDef && r.cargoDef->count) {
            OrderLogScan();
            r.orderPickupCount  = OrderCountFor(r.mission, kOrderTypePickup);
            r.orderDeliverCount = OrderCountFor(r.mission, kOrderTypeDeliver);
            r.orderCountKnown   = r.orderPickupCount > 0;
            if (r.orderCountKnown) {
                BuildLegsFromOrder(r);
                if (!r.deliverLegCount) BuildLegsFromDef(r);
                if (r.orderDeliverCount > 0 && r.orderDeliverCount != r.orderPickupCount)
                    Log("[!] contracts: '%s': order sum mismatch - pickup %d box(es), deliver %d", r.contract,
                        r.orderPickupCount, r.orderDeliverCount);
                Log("[contracts] '%s': order says %d box(es)%s", r.contract, r.orderPickupCount,
                    r.orderDeliverCount > 0 ? ", the same amount to deliver" : "");
            } else {
                BuildLegsFromDef(r);
                // mixed loads list several resources and get their split at runtime: no Count exists
                // for them, so the money falls back to the template's partial-reward tiers.
                r.orderApprox = ContainsNoCase(r.contract, "mixed");
                Log("[!] contracts: '%s': no logged order yet (mixed %d) - the box count is a DCB figure",
                    r.contract, r.orderApprox ? 1 : 0);
            }
            const int row = RewardRowIndex(r.mission);
            if (row >= 0) {
                r.rewardTotal = g_rewardRows[row].reward;
                r.paidTotal   = g_rewardRows[row].paid;
                Log("[contracts] '%s': picks up where it left off - reward %d, %d already paid", r.contract,
                    r.rewardTotal, r.paidTotal);
            }
        }
    }
    double at[3] = {}, you[3] = {};
    if (const uintptr_t t = EntityById(r.target)) Vec3Out(t, 0x318, at);
    if (player) Vec3Out(player, 0x318, you);
    const uintptr_t tz = EntityById(r.target) ? VCall<uintptr_t>(EntityById(r.target), 0x6B8) : 0;
    Log("[contracts] '%s': %s contract, location %.1f km away in zone '%s'%s", r.contract, r.flow->name, Distance(at, you) / 1000.0,
        tz ? ZoneName(tz) : "?", r.flow->steps[1].act == Act::Deliver ? (r.dropoff ? ", drop-off at another site" : ", drop-off back here") : "");
    StartStep(r, GetTickCount());
    SendComms(r.contract, r.mission, kCommsAccept);
}

static bool ModuleRunsScript(uintptr_t module, const char*& path) {
    path = "?";
    __try {
        if (const char* p = Rd<const char*>(module + 0x90)) path = p;
        if (!Rd<uint8_t>(module + kModuleHasInstance) && !Rd<uint8_t>(module + kModuleInstanceFailed))
            VCall<void>(module, kCreateInstanceSlot, uintptr_t(0));
        return Rd<uint8_t>(module + kModuleHasInstance) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void StartScriptedContract(uintptr_t module, Plan& plan, const char* path) {
    plan.done = true;
    uint64_t meId = 0;
    const uintptr_t me = MissionEntityOf(module, meId);
    const uint64_t player = MissionPlayer(plan.mission);
    if (me && player && g_addActivePlayer) g_addActivePlayer(me, player, true);
    Log("[contracts] '%s': runs CIG's way on its own script (%s)%s", plan.contract ? plan.contract : "?", path,
        me ? "" : " - but its mission entity wasn't found, so its markers may not reach you");
    SendComms(plan.contract ? plan.contract : "", plan.mission, kCommsAccept);
}

static void StartContractSafe(uintptr_t module, const uint8_t mission[16]) {
    for (Plan& plan : g_plans) {
        if (plan.done || memcmp(plan.mission, mission, 16)) continue;
        __try {
            const char* path = "?";
            if (ModuleRunsScript(module, path)) StartScriptedContract(module, plan, path);
            else StartContract(module, plan);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[contracts] fault while starting our contract (%s)", g_objectiveStep);
        }
        return;
    }
}

// v7: take over a hauling contract straight from the engine's own log. The engine built the
// objectives and printed both positions; we only need a Running so the existing 100 m/ghost gates
// can stock and deliver. No mission module, no meId search, no second objective is created.
static void StartHaulFromLog(Plan& plan, const double pickup[3], const double dropoff[3],
                             const char pickupId[96], const char dropoffId[96], uintptr_t me,
                             uint64_t pickupEntity, uint64_t dropoffEntity,
                             uint64_t pickupZoneHost, uint64_t dropoffZoneHost) {
    if (g_runningCount >= kMaxOurs) return;
    for (int i = 0; i < g_runningCount; ++i)
        if (!memcmp(g_running[i].mission, plan.mission, 16)) return;
    Running& r = g_running[g_runningCount++];
    r = Running{};
    memcpy(r.mission, plan.mission, 16);
    r.contract = plan.contract ? plan.contract : "?";
    r.cargoDef = CargoEnabled() ? plan.cargo : nullptr;
    if (!r.cargoDef && CargoEnabled() && plan.contract) {
        char classes[kMaxCargoPerDef][96];
        const int n = HaulingCargoClassesFor(plan.contract, classes, kMaxCargoPerDef);
        if (n > 0 && g_cargoDefCount < kMaxCargoDefs) {
            CargoDef& d = g_cargoDefs[g_cargoDefCount++];
            memset(&d, 0, sizeof(d));
            strncpy_s(d.name, sizeof(d.name), plan.contract, _TRUNCATE);
            for (int k = 0; k < n; ++k) strncpy_s(d.classes[k], sizeof(d.classes[k]), classes[k], _TRUNCATE);
            d.count = n;
            r.cargoDef = &d;
        }
    }
    r.flow = &FlowFor(r.contract);
    r.hostiles = &kStandIns[sizeof(kStandIns) / sizeof(kStandIns[0]) - 1];
    for (const StandIn& s : kStandIns)
        if (*s.kind && ContainsNoCase(r.contract, s.kind)) { r.hostiles = &s; break; }
    r.meId = 0;
    r.target = 0;
    r.dropoff = 0;
    r.keptMe = me;
    r.spotsKnown = true;
    r.pickupZone = pickupZoneHost;
    r.dropoffZone = dropoffZoneHost;
    Log("[contracts] '%s': zone hosts pickup=%llu dropoff=%llu (parent-chain arrival gates)", r.contract,
        static_cast<unsigned long long>(pickupZoneHost), static_cast<unsigned long long>(dropoffZoneHost));
    // The logged ZonePos is local to the marker's zone, not the world position the player is
    // measured in. The engine's marker entity is spawned at the real world spot: read its world
    // transform (the same Vec3Out(e,0x318) used for every other target). No zone-vtable call here:
    // ZoneFromId(zoneHostId) calls an unimplemented engine slot and raises an int3 in 4.10.201.
    double pw[3] = { pickup[0], pickup[1], pickup[2] };
    double dw[3] = { dropoff[0], dropoff[1], dropoff[2] };
    __try {
        if (pickupEntity) {
            const uintptr_t e = EntityById(pickupEntity);
            if (e) {
                Vec3Out(e, 0x318, pw);
                Log("[contracts] pickup marker entity %llu -> world (%.1f %.1f %.1f) [local %.1f %.1f %.1f]",
                    static_cast<unsigned long long>(pickupEntity), pw[0], pw[1], pw[2], pickup[0], pickup[1], pickup[2]);
            } else Log("[!] contracts: pickup marker entity %llu not found - position stays local",
                       static_cast<unsigned long long>(pickupEntity));
        }
        if (dropoffEntity) {
            const uintptr_t e = EntityById(dropoffEntity);
            if (e) {
                Vec3Out(e, 0x318, dw);
                Log("[contracts] dropoff marker entity %llu -> world (%.1f %.1f %.1f) [local %.1f %.1f %.1f]",
                    static_cast<unsigned long long>(dropoffEntity), dw[0], dw[1], dw[2], dropoff[0], dropoff[1], dropoff[2]);
            } else Log("[!] contracts: dropoff marker entity %llu not found - position stays local",
                       static_cast<unsigned long long>(dropoffEntity));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] contracts: fault reading a marker entity's world position - positions stay local");
        memcpy(pw, pickup, sizeof(double) * 3);
        memcpy(dw, dropoff, sizeof(double) * 3);
    }
    memcpy(r.pickupWorld, pw, sizeof(double) * 3);
    memcpy(r.dropoffWorld, dw, sizeof(double) * 3);
    strncpy_s(r.pickupObjId, sizeof(r.pickupObjId), pickupId, _TRUNCATE);
    strncpy_s(r.dropoffObjId, sizeof(r.dropoffObjId), dropoffId, _TRUNCATE);
    r.ground = -1;
    uintptr_t actor = 0, player = 0;
    if (GetLocalPlayer(actor, player)) {
        const uintptr_t zone = VCall<uintptr_t>(player, 0x6B8);
        r.homeZone = zone ? ZoneId(zone) : 0;
        Vec3Out(player, 0x2B8, r.home);
    }
    OrderLogScan();
    r.orderPickupCount  = OrderCountFor(r.mission, kOrderTypePickup);
    r.orderDeliverCount = OrderCountFor(r.mission, kOrderTypeDeliver);
    r.orderCountKnown   = r.orderPickupCount > 0;
    if (r.orderCountKnown) {
        BuildLegsFromOrder(r);
        if (!r.deliverLegCount) BuildLegsFromDef(r);
    } else {
        BuildLegsFromDef(r);
        r.orderApprox = ContainsNoCase(r.contract, "mixed");
    }
    const int row = RewardRowIndex(r.mission);
    if (row >= 0) { r.rewardTotal = g_rewardRows[row].reward; r.paidTotal = g_rewardRows[row].paid; }
    plan.done = true;
    plan.detached = false;
    r.step = 0;
    StartStep(r, GetTickCount());
    SendComms(r.contract, r.mission, kCommsAccept);
    double you[3] = {};
    if (player) Vec3Out(player, 0x318, you);
    Log("[contracts] '%s': took over from the engine's log (%d box(es), engine objective '%s', CMissionEntity %p)",
        r.contract, r.orderPickupCount, pickupId, reinterpret_cast<void*>(me));
    Log("[contracts] '%s': pickup %.1f km away, dropoff %.1f km away (marker entities %llu/%llu)",
        r.contract, Distance(pw, you) / 1000.0, Distance(dw, you) / 1000.0,
        static_cast<unsigned long long>(pickupEntity), static_cast<unsigned long long>(dropoffEntity));
}

static void StartHaulTakeoverFromLog() {
    static DWORD waitSaid[kMaxOurs] = {};
    for (int i = 0; i < kMaxOurs; ++i) {
        Plan& p = g_plans[i];
        // A plan marked done by the detach timer is still ours to take over once the engine has
        // printed its markers (they appear tens of seconds after accept, well past the timer).
        if ((p.done && !p.detached) || !p.contract) continue;
        const int boxes = OrderCountFor(p.mission, kOrderTypePickup);
        if (boxes <= 0) continue;
        double pickup[3] = {}, dropoff[3] = {};
        char pickupId[96] = {}, dropoffId[96] = {};
        uint64_t pickupEntity = 0, dropoffEntity = 0, pickupZoneHost = 0, dropoffZoneHost = 0;
        if (!ObjectiveSpotsFor(p.mission, pickup, dropoff, pickupId, dropoffId, &pickupEntity, &dropoffEntity,
                               &pickupZoneHost, &dropoffZoneHost)) {
            const DWORD now = GetTickCount();
            if (!waitSaid[i] || now - waitSaid[i] >= 15000) {
                waitSaid[i] = now;
                Log("[contracts] '%s': %d pickup box(es) logged; waiting for the engine's objective markers",
                    p.contract, boxes);
            }
            continue;
        }
        waitSaid[i] = 0;
        StartHaulFromLog(p, pickup, dropoff, pickupId, dropoffId, CachedMissionEntity(p.mission),
                         pickupEntity, dropoffEntity, pickupZoneHost, dropoffZoneHost);
    }
}

using HelperSpawnedFn = int64_t(__fastcall*)(const uint8_t* capture, uintptr_t a2, const int* result);
static HelperSpawnedFn g_helperSpawnedOrig = nullptr;
struct Helper { uint8_t mission[16]; uint64_t entity; };
static Helper  g_helpers[32];
static int     g_helperNext = 0;
static SRWLOCK g_helperLock = SRWLOCK_INIT;

static int64_t __fastcall HelperSpawnedHook(const uint8_t* capture, uintptr_t a2, const int* result) {
    const int64_t r = g_helperSpawnedOrig(capture, a2, result);
    __try {
        Helper h;
        h.entity = *reinterpret_cast<const uint64_t*>(capture);
        memcpy(h.mission, capture + 8, 16);
        if (result && !*result && h.entity && IsOurMission(h.mission)) {
            AcquireSRWLockExclusive(&g_helperLock);
            g_helpers[g_helperNext] = h;
            g_helperNext = (g_helperNext + 1) % 32;
            ReleaseSRWLockExclusive(&g_helperLock);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}

static void StartPending(Running& r, DWORD now) {
    uintptr_t entity = 0;
    const uintptr_t me = MissionEntityById(r.meId, entity);
    if (!me) {
        if (now - r.since < kOwnEntityWaitMs) return;
        Log("[contracts] '%s': our mission entity %llu has no CMissionEntity; no objectives", r.contract, static_cast<unsigned long long>(r.meId));
        r.step = kDone;
        return;
    }
    if (g_addActivePlayer) g_addActivePlayer(me, LocalPlayerEntityId(), true);
    // From here on the warehouse callback knows this mission is ours: its order answer is turned into
    // "registered" so the engine never deletes the objectives we just built.
    WarehouseOfflineNoteMission(r.meId, me);
    r.step = 0;
    StartStep(r, now);
}

static void StartDetachedContracts(DWORD now) {
    for (Plan& plan : g_plans) {
        if (plan.done || !plan.builtAt || now - plan.builtAt < kDetachedAfterMs) continue;
        plan.done = true;
        plan.detached = true;
        Log("[contracts] '%s': no mission module; left to CIG's own objectives (still watching the log for its markers)",
            plan.contract ? plan.contract : "?");
    }
}

static int TestCommand() {
    char path[MAX_PATH];
    if (!ModLogSibling(path, MAX_PATH, "contract_test.txt")) return 0;
    FILE* f = _fsopen(path, "r", _SH_DENYNO);
    if (!f) return 0;
    char word[32] = {};
    const bool read = fscanf_s(f, "%31s", word, static_cast<unsigned>(sizeof(word))) == 1;
    fclose(f);
    DeleteFileA(path);
    if (!read) return 0;
    return !_stricmp(word, "next") || !_stricmp(word, "arrive") ? 1 : !_stricmp(word, "complete") ? 2 : !_stricmp(word, "ground") ? 3
         : !_stricmp(word, "drop") ? 4 : !_stricmp(word, "clear") ? 5 : 0;
}

// ---- wallet: the ledger lives in contracts.db, not wallet.txt -----------------------------------
// Source of truth is now the "wallet" KV plus a wallet_ledger table, both in the contracts built-in's
// SQLite database. wallet.txt is read exactly once, as a migration seed, the first time this build
// sees a database with no ledger; after that the file is never read or written again.
//
// Money changes in two ways:
//   * engine-initiated (a shop purchase debits through Async_UpdateBalance, which can run off the
//     game thread): the hook only QUEUES the signed delta; the sqlite write is drained on the game
//     thread, so the storage service is never touched cross-thread.
//   * mod-initiated (contract rewards, local sells): WalletApply() changes the engine balance and
//     queues the same delta through the one entry point.
// WalletReconcile() (the existing 5 s poll) compares the engine balance with the saved one and
// appends a "reconcile" row if they drifted, so an unhooked engine path cannot silently lose money.
constexpr size_t kWalletUec = 0xC8;
static int64_t g_walletSaved = -1;

static bool WalletPath(char path[MAX_PATH]) { return ModLogSibling(path, MAX_PATH, "wallet.txt"); }

static uintptr_t PlayerWallet() {
    uintptr_t actor = 0, player = 0;
    return GetLocalPlayer(actor, player) ? EntityComponent(player, "IWallet") : 0;
}

static bool PlayerDataPath(const char* nickname, char path[MAX_PATH]);

static int64_t DataFileAmount(const char* nickname) {
    char path[MAX_PATH];
    if (!PlayerDataPath(nickname, path)) return 0;
    char text[8192] = "";
    size_t n = 0;
    if (FILE* f = _fsopen(path, "rb", _SH_DENYNO)) { n = fread(text, 1, sizeof(text) - 1, f); fclose(f); }
    text[n] = 0;
    static const char kKey[] = "<aUEC amount=\"";
    const char* at = strstr(text, kKey);
    const long long v = at ? _atoi64(at + sizeof(kKey) - 1) : 0;
    return v > 0 && v < 1000000000000LL ? v : 0;
}

constexpr const char* kWalletKey     = "wallet";
constexpr const char* kWalletSeedKey = "wallet.ledger.seeded";

static bool WalletInRange(int64_t v) { return v > 0 && v < 1000000000000LL; }

// Read wallet.txt once, as the migration seed. After the ledger has been seeded the file is never
// read or written again -- SQL is the only source of truth.
static int64_t ReadWalletFile(const char* path) {
    long long v = 0;
    if (FILE* f = _fsopen(path, "r", _SH_DENYNO)) {
        if (fscanf_s(f, "%lld", &v) != 1 || !WalletInRange(v)) v = 0;
        fclose(f);
    }
    return v;
}

// The wallet has its own SQLite file, opened directly the same way ghost_persist.cpp opens ghost.db:
// the built-in storage service needs a sco_plugin* owner and the host DLL has none, so BuiltinStore
// is never usable from here (that is why contracts.db never existed and the old txt path was the
// only thing keeping the wallet alive). WAL + FULL match ghost.db's durability.
// g_walletDb itself is declared above, next to the contract payout ledger that shares it.
static bool     g_walletDbTried = false;

static bool WalletDbExec(const char* sql) {
    if (!g_walletDb) return false;
    char* err = nullptr;
    const int rc = sqlite3_exec(g_walletDb, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        Log("[!] wallet: sql failed (%d): %s", rc, err ? err : "?");
        sqlite3_free(err);
        return false;
    }
    return true;
}

static bool WalletDbOpen() {
    if (g_walletDb) return true;
    if (g_walletDbTried) return false;
    g_walletDbTried = true;
    char path[MAX_PATH];
    if (!ModLogSibling(path, sizeof(path), "storage\\contracts.db")) {
        Log("[!] wallet: no data folder (SC_OFFLINE_MOD_LOG unset) - the ledger is disabled");
        return false;
    }
    char dir[MAX_PATH] = {};
    strncpy_s(dir, sizeof(dir), path, _TRUNCATE);
    if (char* slash = strrchr(dir, '\\')) { *slash = 0; CreateDirectoryA(dir, nullptr); }
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK || !db) {
        Log("[!] wallet: cannot open %s (%s) - the ledger is disabled", path,
            db ? sqlite3_errmsg(db) : "no handle");
        if (db) sqlite3_close(db);
        return false;
    }
    g_walletDb = db;
    sqlite3_busy_timeout(db, 1000);
    if (!WalletDbExec("PRAGMA journal_mode=WAL") || !WalletDbExec("PRAGMA synchronous=FULL") ||
        !WalletDbExec("CREATE TABLE IF NOT EXISTS wallet_kv (key TEXT PRIMARY KEY, value INTEGER NOT NULL)") ||
        !WalletDbExec("CREATE TABLE IF NOT EXISTS wallet_ledger ("
                      "seq INTEGER PRIMARY KEY AUTOINCREMENT, "
                      "ts INTEGER NOT NULL, "
                      "delta INTEGER NOT NULL, "
                      "reason TEXT NOT NULL, "
                      "balance_after INTEGER NOT NULL)") ||
        // Per-mission payout ledger for cargo contracts: rewardTotal (cached while the mission log is
        // alive) and paidTotal (what the proportional payments have released so far). Without this a
        // session restart either pays twice or forgets what was already paid.
        !WalletDbExec("CREATE TABLE IF NOT EXISTS contract_reward ("
                      "mission BLOB PRIMARY KEY, "
                      "reward INTEGER NOT NULL, "
                      "paid INTEGER NOT NULL)")) {
        Log("[!] wallet: schema setup failed - the ledger is disabled");
        sqlite3_close(g_walletDb);
        g_walletDb = nullptr;
        return false;
    }
    Log("[wallet] ledger opened: %s", path);
    return true;
}

// key -> value from wallet_kv. False on a real error; *found says whether the row exists.
static bool WalletDbGet(const char* key, int64_t& out, bool& found) {
    out = 0;
    found = false;
    if (!WalletDbOpen()) return false;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(g_walletDb, "SELECT value FROM wallet_kv WHERE key=?", -1, &q, nullptr) != SQLITE_OK) {
        Log("[!] wallet: prepare read '%s' failed: %s", key, sqlite3_errmsg(g_walletDb));
        return false;
    }
    sqlite3_bind_text(q, 1, key, -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(q);
    if (rc == SQLITE_ROW) { out = sqlite3_column_int64(q, 0); found = true; }
    sqlite3_finalize(q);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        Log("[!] wallet: read '%s' failed (%d): %s", key, rc, sqlite3_errmsg(g_walletDb));
        return false;
    }
    return true;
}

static bool WalletDbPut(const char* key, int64_t v) {
    if (!WalletDbOpen()) return false;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(g_walletDb, "INSERT OR REPLACE INTO wallet_kv(key,value) VALUES(?,?)",
                           -1, &q, nullptr) != SQLITE_OK) {
        Log("[!] wallet: prepare write '%s' failed: %s", key, sqlite3_errmsg(g_walletDb));
        return false;
    }
    sqlite3_bind_text(q, 1, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(q, 2, v);
    const int rc = sqlite3_step(q);
    sqlite3_finalize(q);
    if (rc != SQLITE_DONE) {
        Log("[!] wallet: write '%s' failed (%d): %s", key, rc, sqlite3_errmsg(g_walletDb));
        return false;
    }
    return true;
}

// One ledger row plus the KV balance in a single transaction. Caller is on the game thread or the
// AsyncUpdateBalance hook's thread; sqlite is in its default serialized mode, so one handle is safe.
static bool WalletAppend(int64_t delta, const char* reason, int64_t balanceAfter) {
    if (!WalletDbOpen()) return false;
    if (!WalletDbExec("BEGIN IMMEDIATE")) return false;
    bool ok = false;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(g_walletDb,
                           "INSERT INTO wallet_ledger(ts, delta, reason, balance_after) VALUES(?,?,?,?)",
                           -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, static_cast<int64_t>(time(nullptr)));
        sqlite3_bind_int64(q, 2, delta);
        sqlite3_bind_text(q, 3, reason ? reason : "?", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(q, 4, balanceAfter);
        ok = sqlite3_step(q) == SQLITE_DONE;
        sqlite3_finalize(q);
    }
    if (ok) ok = WalletDbPut(kWalletKey, balanceAfter);
    if (ok) ok = WalletDbExec("COMMIT");
    if (!ok) {
        WalletDbExec("ROLLBACK");
        Log("[!] wallet: ledger append %+lld aUEC (%s) failed", static_cast<long long>(delta),
            reason ? reason : "?");
    }
    return ok;
}

// Cross-thread delta queue: AsyncUpdateBalanceHook may run off the game thread, and sqlite writes
// there are drained on the game thread below so every INSERT is serialized with the balance read.
struct WalletDelta { int64_t amount; int currency; char reason[48]; };
static WalletDelta g_walletDeltas[256];
static volatile LONG g_walletDeltaCount = 0;
static bool g_walletApplied = false;   // set once the restored balance is in the engine this session

static void WalletQueueDelta(int64_t amount, int currency, const char* reason) {
    if (!amount) return;
    const LONG slot = InterlockedIncrement(&g_walletDeltaCount) - 1;
    if (slot < 0 || slot >= static_cast<LONG>(std::size(g_walletDeltas))) {
        InterlockedDecrement(&g_walletDeltaCount);
        Log("[!] wallet: delta queue full - %lld aUEC (%s) not recorded", static_cast<long long>(amount), reason);
        return;
    }
    WalletDelta& d = g_walletDeltas[slot];
    d.amount = amount;
    d.currency = currency;
    strncpy_s(d.reason, sizeof(d.reason), reason ? reason : "?", _TRUNCATE);
}

// Game thread: drain queued deltas into the ledger. The engine balance is what the hook already
// applied; here we only persist it. Reconcile against the engine if a delta arrived from a path
// that did not touch IWallet directly.
static void WalletDrain() {
    if (!g_walletApplied || !WalletDbOpen()) return;
    const LONG n = InterlockedExchange(&g_walletDeltaCount, 0);
    if (n <= 0) return;
    const uintptr_t wallet = PlayerWallet();
    const int64_t now = wallet ? Rd<int64_t>(wallet + kWalletUec) : g_walletSaved;
    int64_t running = g_walletSaved;
    for (LONG i = 0; i < n; ++i) {
        const WalletDelta& d = g_walletDeltas[i];
        if (d.currency != 1) continue;   // aUEC only; other currencies are not in this ledger
        running += d.amount;
        WalletAppend(d.amount, d.reason, running);
    }
    // If the engine balance drifted from what the deltas imply, record the difference once so the
    // ledger's last balance_after always equals the engine's actual balance.
    if (wallet && now != running && running >= 0) {
        WalletAppend(now - running, "reconcile", now);
        Log("[wallet] reconciled %lld aUEC (deltas implied %lld, engine had %lld)",
            static_cast<long long>(now - running), static_cast<long long>(running), static_cast<long long>(now));
    }
    g_walletSaved = now > 0 ? now : running;
}

// Apply a wallet change from a mod feature (shop buy/sell, contract reward) through the engine and
// into the ledger. Thread-safe: the engine mutation and the delta enqueue happen where the caller
// is; the sqlite write is deferred to the game-thread drain. Returns true when the engine accepted.
bool WalletApply(int64_t delta, int currency, const char* reason) {
    if (!delta) return true;
    const uintptr_t wallet = PlayerWallet();
    if (!wallet || !g_updateBalance) {
        Log("[!] wallet: %s of %lld not applied (no IWallet / no update function)", reason,
            static_cast<long long>(delta));
        return false;
    }
    // Read the balance the HUD shows, around the engine call. Without this the log could only say
    // "engine ok" -- it could not tell "the value really changed" from "the call returned success
    // and wrote nothing". +0xC8 is aUEC; +0xC0 / +0xD0 are logged as well so a wrong offset is
    // visible immediately instead of being guessed at.
    int64_t before = 0, after = 0;
    bool readBefore = false, readAfter = false;
    __try {
        before = *reinterpret_cast<const int64_t*>(wallet + kWalletUec);
        readBefore = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { readBefore = false; }
    char ok = 0;
    __try { ok = g_updateBalance(wallet, static_cast<uint8_t>(currency), delta); }
    __except (EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
    __try {
        after = *reinterpret_cast<const int64_t*>(wallet + kWalletUec);
        readAfter = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { readAfter = false; }
    WalletQueueDelta(delta, currency, reason);
    Log("[wallet] %s: %+lld aUEC (%s)  IWallet+0xC8 %lld -> %lld", reason,
        static_cast<long long>(delta), ok ? "engine ok" : "engine FAILED",
        static_cast<long long>(before), static_cast<long long>(after));
    if (readBefore && readAfter && after - before != delta) {
        __try {
            Log("[!] wallet: +0xC8 moved by %lld, expected %lld -- the HUD reads a different slot "
                "(+0xC0=%lld +0xC8=%lld +0xD0=%lld)", static_cast<long long>(after - before),
                static_cast<long long>(delta),
                static_cast<long long>(*reinterpret_cast<const int64_t*>(wallet + 0xC0)),
                static_cast<long long>(after),
                static_cast<long long>(*reinterpret_cast<const int64_t*>(wallet + 0xD0)));
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok != 0;
}

// Restore the SQL-backed balance into the engine once the player is live.
static void RestoreWallet() {
    if (g_walletApplied) return;
    if (!WalletDbOpen()) {
        Log("[!] wallet: the ledger is unavailable, so the balance is neither read nor saved this session");
        return;
    }

    const char* from = "contracts.db";
    g_walletSaved = 0;
    bool have = false;
    WalletDbGet(kWalletKey, g_walletSaved, have);
    if (have && g_walletSaved && !WalletInRange(g_walletSaved)) {
        Log("[!] wallet: saved balance %lld is out of range - using the starting balance",
            static_cast<long long>(g_walletSaved));
        g_walletSaved = 0;
        have = false;
    }

    // One-time seed from wallet.txt. The flag is written only after the balance row lands, so a
    // crash mid-seed just repeats the seed rather than losing the number.
    int64_t seeded = 0;
    bool haveSeed = false;
    WalletDbGet(kWalletSeedKey, seeded, haveSeed);
    if (!haveSeed) {
        char path[MAX_PATH];
        const int64_t fileValue = WalletPath(path) ? ReadWalletFile(path) : 0;
        const int64_t seed = fileValue > 0 ? fileValue : DataFileAmount("default_1");
        if (seed > 0) {
            WalletAppend(seed, "seed:wallet.txt", seed);
            g_walletSaved = seed;
            from = fileValue > 0 ? "wallet.txt (one-time seed)" : "the offline data file (one-time seed)";
            Log("[wallet] seeded the ledger with %lld aUEC from %s", static_cast<long long>(seed), from);
        }
        if (!WalletDbPut(kWalletSeedKey, 1))
            Log("[!] wallet: could not mark the seed - it will repeat next launch");
    }

    if (g_walletSaved <= 0) {
        const int64_t start = DataFileAmount("default_1");
        if (start > 0) {
            g_walletSaved = start;
            from = "the offline data file";
            Log("[contracts] wallet: no saved balance - %lld aUEC from the offline data file", static_cast<long long>(start));
        }
    }
    const uintptr_t wallet = PlayerWallet();
    if (!wallet || !g_updateBalance) return;   // nothing is written until a later restore succeeds
    const int64_t now = Rd<int64_t>(wallet + kWalletUec);
    if (g_walletSaved > 0 && g_walletSaved != now) g_updateBalance(wallet, 1, g_walletSaved - now);
    const int64_t after = Rd<int64_t>(wallet + kWalletUec);
    g_walletApplied = g_walletSaved <= 0 || after == g_walletSaved;
    Log("[contracts] wallet: %lld aUEC from %s (was %lld, now %lld)%s", static_cast<long long>(g_walletSaved), from,
        static_cast<long long>(now), static_cast<long long>(after),
        g_walletApplied ? "" : "; the engine did not take it, so the wallet is not saved this session");
}

// Drains queued deltas into the SQL ledger, then returns the engine's current balance. The 5 s poll
// and game.exit both call this; there is no txt file any more.
static int64_t SaveWallet(const char** why = nullptr) {
    if (!g_walletApplied) { if (why) *why = "the wallet was not restored this session"; return -1; }
    const uintptr_t wallet = PlayerWallet();
    if (!wallet) { if (why) *why = "the wallet is unreadable"; return -1; }
    WalletDrain();
    const int64_t uec = Rd<int64_t>(wallet + kWalletUec);
    if (uec < 0 || uec >= 1000000000000LL) { if (why) *why = "the balance is out of range"; return -1; }
    return uec;
}

// game.exit: flush any deltas still queued before the game closes.
void SaveContractsWalletAtExit() {
    static bool ran = false;
    if (ran) return;
    ran = true;
    const char* why = "unexpected fault";
    int64_t saved = -1;
    __try { saved = SaveWallet(&why); } __except (EXCEPTION_EXECUTE_HANDLER) { saved = -1; why = "fault while reading the wallet"; }
    if (saved >= 0) Log("[contracts] wallet flushed to ledger at exit: %lld aUEC", static_cast<long long>(saved));
    else Log("[contracts] wallet not flushed at exit: %s", why);
}

static bool PlayerDataPath(const char* nickname, char path[MAX_PATH]) {
    char dir[MAX_PATH], name[48];
    const DWORD d = GetEnvironmentVariableA("SC_USER", dir, sizeof(dir));
    if (!d || d >= sizeof(dir)) return false;
    sprintf_s(path, MAX_PATH, "%s\\%s.xml", dir, nickname);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return true;
    strncpy_s(name, nickname, _TRUNCATE);
    if (char* cut = strchr(name, '_')) *cut = 0;
    sprintf_s(path, MAX_PATH, "%s\\%s.xml", dir, name);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static EndMissionFn g_endMissionOrig = nullptr;
static uint8_t      g_paid[kMaxOurs][16];
static int          g_paidNext = 0;

static bool TakePayment(const uint8_t* mission) {
    for (const auto& p : g_paid) if (!memcmp(p, mission, 16)) return false;
    memcpy(g_paid[g_paidNext], mission, 16);
    g_paidNext = (g_paidNext + 1) % kMaxOurs;
    return true;
}

static void* __fastcall EndMissionHook(uintptr_t log, const uint8_t* mission, int state, int players, int reason,
                                       const char* text, uint32_t loc) {
    int reward = -1;
    __try {
        if (state == 4 && mission && IsOurMission(mission) && TakePayment(mission)) {
            const uintptr_t entry = g_findEntry ? g_findEntry(log, mission) : 0;
            reward = entry && g_totalReward ? g_totalReward(entry) : 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    void* result = g_endMissionOrig(log, mission, state, players, reason, text, loc);
    if (reward >= 0) {
        __try {
            const uintptr_t owner = reward > 0 ? EntityById(EntityIdOfComponent(log)) : 0;
            const uintptr_t wallet = owner ? EntityComponent(owner, "IWallet") : reward > 0 ? PlayerWallet() : 0;
            const bool paid = wallet && g_updateBalance && g_updateBalance(wallet, 1, reward);
            if (paid) WalletQueueDelta(reward, 1, "contract:script-reward");
            Log("[contracts] a contract's script completed it; reward %d aUEC %s (wallet %lld)", reward,
                paid ? "paid" : "NOT paid", static_cast<long long>(wallet ? Rd<int64_t>(wallet + kWalletUec) : -1));
            SaveWallet();
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return result;
}

using EndPhaseFn = void*(__fastcall*)(uintptr_t service, void* future, const uint8_t* mission, const uint8_t* phase, int a5, int state);
static EndPhaseFn g_endPhaseOrig = nullptr;
struct PhaseEnd { uint8_t mission[16], phase[16]; int state; };
static PhaseEnd g_phaseEnds[16];
static int      g_phaseEndCount = 0;
static SRWLOCK  g_phaseEndLock = SRWLOCK_INIT;

static void NotePhaseEnd(const uint8_t* mission, const uint8_t* phase, int state) {
    AcquireSRWLockExclusive(&g_phaseEndLock);
    if (g_phaseEndCount < 16) {
        PhaseEnd& e = g_phaseEnds[g_phaseEndCount++];
        memcpy(e.mission, mission, 16);
        if (phase) memcpy(e.phase, phase, 16); else memset(e.phase, 0, 16);
        e.state = state;
    }
    ReleaseSRWLockExclusive(&g_phaseEndLock);
}

static void* __fastcall EndPhaseHook(uintptr_t service, void* future, const uint8_t* mission, const uint8_t* phase, int a5, int state) {
    void* result = g_endPhaseOrig(service, future, mission, phase, a5, state);
    __try {
        if (mission && state >= 2 && state <= 5 && IsOurMission(mission)) NotePhaseEnd(mission, phase, state);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return result;
}

static uintptr_t MissionLogOf(const uint8_t* mission) {
    const uint64_t id = MissionPlayer(mission);
    const uintptr_t player = id ? EntityById(id) : 0;
    return player ? EntityComponent(player, "SCPlayerMissionLog") : 0;
}

using FlowContextFn  = void*(__fastcall*)(uintptr_t* ctx, const uint8_t* details);
using UpdateFlowFn   = void(__fastcall*)(uintptr_t* ctx, void* result, bool initial, uintptr_t, uintptr_t);
using TempAllocFn    = uintptr_t(__fastcall*)(void* owner, size_t size);
using FreeMapFn      = void(__fastcall*)(void* map);
using FindPhaseFn    = const uint8_t*(__fastcall*)(uintptr_t phases, const uint8_t* id);
using CreatePhaseFn  = bool(__fastcall*)(uintptr_t* phases, uintptr_t* objectives, const uint8_t* phase, const uint8_t* activeKey,
                                         const uintptr_t* shardId, const uint8_t* details, const uintptr_t* graph, uintptr_t* errors);
static uintptr_t NextNode(uintptr_t n);
static FlowContextFn g_flowContext = nullptr;
static UpdateFlowFn  g_updateFlow = nullptr;
static TempAllocFn   g_tempAlloc = nullptr;
static FreeMapFn     g_freeFlowMap = nullptr;
static FindPhaseFn   g_findPhase = nullptr;
static CreatePhaseFn g_createPhase = nullptr;
static CreatePhaseFn g_createPhaseOrig = nullptr;
constexpr size_t kTokens = 0xB8, kTokenSize = 0x110, kTokenState = 0x20;

static uint8_t* TokenOf(uint8_t* details, const uint8_t id[16]) {
    uint8_t* const b = Rd<uint8_t*>(reinterpret_cast<uintptr_t>(details + kTokens));
    uint8_t* const e = Rd<uint8_t*>(reinterpret_cast<uintptr_t>(details + kTokens + 8));
    for (uint8_t* t = b; t && t + kTokenSize <= e; t += kTokenSize)
        if (!memcmp(t, id, 16)) return t;
    return nullptr;
}

static const char* PhaseName(const uint8_t* record) {
    const char* name = nullptr;
    __try {
        name = reinterpret_cast<const char*>(Rd<uintptr_t>(reinterpret_cast<uintptr_t>(record) + 0x18) & 0xFFFFFFFFFFFFull);
        if (name && !*name) name = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { name = nullptr; }
    return name ? name : "?";
}

using ObjectiveInitFn      = void(__fastcall*)(void* objective);
using ObjectiveCopyFn      = void(__fastcall*)(void* objective, const void* from);
using EmptyLocFn           = const uint32_t*(__fastcall*)();
using TimerInitFn          = void(__fastcall*)(void* timer, uintptr_t);
using PendingToObjectiveFn = void(__fastcall*)(const uint8_t* pending, uint8_t* objective);
static ObjectiveInitFn      g_objectiveInit = nullptr;
static ObjectiveCopyFn      g_objectiveCopy = nullptr;
static EmptyLocFn           g_emptyLoc = nullptr;
static TimerInitFn          g_timerInit = nullptr;
static uintptr_t            g_activeObjectiveVtbl = 0;
static PendingToObjectiveFn g_pendingToObjectiveOrig = nullptr;
constexpr size_t kSmoSize = 0xA0, kPendingSize = 0x88;
static thread_local const uint8_t* t_pendings[64];
static thread_local int t_pendingCount = -1;

static void __fastcall PendingToObjectiveHook(const uint8_t* pending, uint8_t* objective) {
    g_pendingToObjectiveOrig(pending, objective);
    if (t_pendingCount >= 0 && t_pendingCount < 64) t_pendings[t_pendingCount++] = pending;
}

static const uint8_t* TokenOfObjective(uint8_t* details, const char* id) {
    const uintptr_t b = Rd<uintptr_t>(reinterpret_cast<uintptr_t>(details + kTokens)), e = Rd<uintptr_t>(reinterpret_cast<uintptr_t>(details + kTokens + 8));
    for (uintptr_t t = b; t && t + kTokenSize <= e; t += kTokenSize) {
        const char* own = Rd<const char*>(t + 0x28);
        if (own && !strcmp(own, id)) return reinterpret_cast<const uint8_t*>(t);
    }
    return nullptr;
}

static uintptr_t Generator();
static uintptr_t NextNode(uintptr_t n);

static bool UiNotifyOff() {
    static int off = -1;
    if (off < 0) {
        char path[MAX_PATH];
        off = ModLogSibling(path, MAX_PATH, "ui_notify_off.txt") && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES ? 1 : 0;
        if (off) Log("[contracts] ui_notify_off.txt: new objectives aren't announced to mobiGlas");
    }
    return off == 1;
}

static void NotifyObjectiveAdded(uintptr_t log, const uint8_t mission[16], const ObjectiveNote& n) {
    if (!g_notifyObjective || !g_emptyLoc || !n.id || !*n.id || UiNotifyOff()) return;
    static int quiet = 0;
    const char* why = nullptr;
    __try {
        if (!(n.flags & 8)) why = "not shown in the log (flags)";
        else if (n.longText == *g_emptyLoc()) why = "no text";
        else if (AlreadyNotified(mission, n.id)) why = "already announced";
        uintptr_t entry = 0;
        if (!why) {
            entry = LogEntry(log, mission);
            bool there = false;
            for (uintptr_t p = entry ? Rd<uintptr_t>(entry + 0x180) : 0; p && p + 0x110 <= Rd<uintptr_t>(entry + 0x188) && !there; p += 0x110) {
                const char* own = Rd<const char*>(p + 8);
                there = own && !strcmp(own, n.id);
            }
            if (!entry) why = "no mission entry";
            else if (!there) why = "not in the mission's entry";
        }
        if (!why && g_objectiveHidden && n.parent && g_objectiveHidden(log, mission, n.parent, false, false)) why = "hidden";
        if (why) {
            if (quiet < 30) { ++quiet; Log("[contracts] objective '%s' not announced: %s", n.id, why); }
            return;
        }
        const bool silent = (Rd<uint8_t>(entry + 0xC0) & 4) || (n.flags & 4);
        uint64_t id = 0;
        if (!MakeCryString(&id, n.id)) { Log("[contracts] objective '%s' not announced: no CryString", n.id); return; }
        Log("[contracts] objective '%s': announcing (flags %x, text %x, silent %d)", n.id, n.flags, n.shortText, silent);
        NotedObjective& slot = g_notedObjectives[g_notedObjectiveNext];
        g_notedObjectiveNext = (g_notedObjectiveNext + 1) % 32;
        memcpy(slot.mission, mission, 16);
        slot.idHash = HashText(n.id);
        slot.at = GetTickCount() | 1;
        t_ourNotify = true;
        g_notifyObjective(log, 0, mission, n.shortText, silent, &id, 0, n.timer > 0 || n.progress > 0.0f);
        t_ourNotify = false;
        static int logged = 0;
        if (logged < 40) { ++logged; Log("[contracts] objective '%s': mobiGlas and the HUD told%s", n.id, silent ? " (silently)" : ""); }
    } __except (EXCEPTION_EXECUTE_HANDLER) { t_ourNotify = false; Log("[contracts] fault announcing objective '%s'", n.id); }
}

static void InitActiveObjective(uint8_t* o, const uint8_t* pending) {
    memset(o, 0, 0x110);
    if (pending && g_objectiveCopy) g_objectiveCopy(o, pending);
    else g_objectiveInit(o);
    *reinterpret_cast<uintptr_t*>(o) = g_activeObjectiveVtbl;
    const uint32_t empty = *g_emptyLoc();
    *reinterpret_cast<uint32_t*>(o + 0xA8) = empty;
    g_timerInit(o + 0xD0, 0);
    *reinterpret_cast<int32_t*>(o + 0xF0) = -1;
    *reinterpret_cast<uint32_t*>(o + 0xF4) = empty;
    *reinterpret_cast<float*>(o + 0x104) = -1.0f;
    *reinterpret_cast<float*>(o + 0x108) = -1.0f;
}

static void DeliverObjective(const uint8_t* smo, const uint8_t* pending, const uint8_t token[16], const uint8_t mission[16]) {
    const uintptr_t ms = g_missionSystem ? *g_missionSystem : 0;
    const uintptr_t service = ms ? Rd<uintptr_t>(ms + 0x68) : 0;
    if (!service || Rd<uintptr_t>(service) != g_offlineServiceVtbl || !g_objectiveInit || !g_emptyLoc || !g_timerInit || !g_activeObjectiveVtbl)
        return;
    uint8_t* o = static_cast<uint8_t*>(_aligned_malloc(0x110, 16));
    if (!o) return;
    InitActiveObjective(o, pending);
    const char* id = Rd<const char*>(reinterpret_cast<uintptr_t>(smo));
    const char* parent = Rd<const char*>(reinterpret_cast<uintptr_t>(smo) + 8);
    MakeCryString(o + 8, id ? id : "");
    MakeCryString(o + 0x10, parent ? parent : "");
    memcpy(o + 0x18, mission, 16);
    memcpy(o + 0x28, smo + 0x34, 8);
    memcpy(o + 0x74, smo + 0x6C, 4);
    memcpy(o + 0xB0, smo + 0x58, 16);
    memcpy(o + 0xF0, smo + 0x70, 8);
    const uintptr_t mb = Rd<uintptr_t>(reinterpret_cast<uintptr_t>(smo) + 0x40), me = Rd<uintptr_t>(reinterpret_cast<uintptr_t>(smo) + 0x48);
    const size_t markers = mb && me > mb ? (me - mb) / 8 : 0;
    if (markers && markers < 64) {
        uint64_t* ids = static_cast<uint64_t*>(malloc(markers * 8));
        if (ids) {
            memcpy(ids, reinterpret_cast<const void*>(mb), markers * 8);
            *reinterpret_cast<uint64_t**>(o + 0x78) = ids;
            *reinterpret_cast<uint64_t**>(o + 0x80) = ids + markers;
            *reinterpret_cast<uint64_t**>(o + 0x88) = ids + markers;
        }
    }
    uintptr_t future[4] = {};
    VCall<void*>(service, 0xA0, static_cast<void*>(future), static_cast<void*>(o), mission, uintptr_t(0), -4098);
    Log("[contracts]   objective '%s' (%s text parameters, %zu marker%s) to the mission's players", id ? id : "?",
        pending ? "with its" : "without", markers, markers == 1 ? "" : "s");
}

using ActivateTokenFn = bool(__fastcall*)(uintptr_t* context, uintptr_t* objectives, uintptr_t* errors);
static ActivateTokenFn g_activateTokenOrig = nullptr;

static bool __fastcall ActivateTokenHook(uintptr_t* context, uintptr_t* objectives, uintptr_t* errors) {
    bool skip = false;
    __try { skip = context && !context[4]; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (skip) return false;
    return g_activateTokenOrig(context, objectives, errors);
}

static bool __fastcall CreatePhaseHook(uintptr_t* phases, uintptr_t* objectives, const uint8_t* phase, const uint8_t* activeKey,
                                       const uintptr_t* shardId, const uint8_t* details, const uintptr_t* graph, uintptr_t* errors) {
    static thread_local int depth = 0;
    size_t before = 0;
    __try { before = objectives && objectives[0] ? (objectives[1] - objectives[0]) / kSmoSize : 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (depth == 0) t_pendingCount = 0;
    ++depth;
    const bool ok = g_createPhaseOrig(phases, objectives, phase, activeKey, shardId, details, graph, errors);
    --depth;
    const int pendings = depth == 0 ? t_pendingCount : 0;
    if (depth == 0) t_pendingCount = -1;
    __try {
        uint8_t* ours = ok && details && phase ? MissionDetails(details + 0x80) : nullptr;
        uint8_t* token = ours ? TokenOf(ours, phase + 8) : nullptr;
        if (token) {
            *reinterpret_cast<int32_t*>(token + kTokenState) = 1;
            Log("[contracts] phase '%s' of our mission started", PhaseName(phase));
            const size_t after = depth == 0 && objectives && objectives[0] ? (objectives[1] - objectives[0]) / kSmoSize : 0;
            int next = 0;
            for (size_t i = before; i < after && i < before + 32; ++i) {
                const uint8_t* smo = reinterpret_cast<const uint8_t*>(objectives[0] + i * kSmoSize);
                const char* id = Rd<const char*>(reinterpret_cast<uintptr_t>(smo));
                if (!id || !strncmp(id, "phase_", 6)) {
                    const uint32_t flags = Rd<uint32_t>(reinterpret_cast<uintptr_t>(smo) + 0x6C);
                    const uint8_t* own = id ? TokenOfObjective(ours, id) : nullptr;
                    if (own && own[0x108] == 0 && (flags & 1)) DeliverObjective(smo, nullptr, own, ours + 0x80);
                    else Log("[contracts]   its objective '%s' (flags %x) stays with the phase", id ? id : "?", flags);
                    continue;
                }
                const uint8_t* pending = next < pendings ? t_pendings[next++] : nullptr;
                if (!strncmp(id, "pickup_", 7) || !strncmp(id, "dropoff_", 8)) DeliverObjective(smo, pending, token, ours + 0x80);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("[contracts] fault while handing a phase's objectives to its players"); }
    return ok;
}

static const uintptr_t* ShardGraph() {
    static uintptr_t graph[2] = {};
    const uintptr_t owner = g_shardStoreOwner ? *g_shardStoreOwner : 0;
    const uintptr_t store = owner ? Rd<uintptr_t>(owner + g_shardStoreOff) : 0;
    if (!graph[0] && store && g_getShardGraph) {
        g_getShardGraph(store, graph, "local_shard");
        if (!graph[0]) g_getShardGraph(store, graph, "");
    }
    return graph[0] ? graph : nullptr;
}

static bool StartPhase(const uint8_t* details, uintptr_t phases, const uint8_t id[16]) {
    const uint8_t* record = phases ? g_findPhase(phases, id) : nullptr;
    const uintptr_t* graph = ShardGraph();
    if (!record || !graph) { Log("[contracts] the next phase can't start (%s)", record ? "no world graph" : "not in the contract's phases"); return false; }
    uintptr_t* list = static_cast<uintptr_t*>(calloc(9, sizeof(uintptr_t)));
    if (!list) return false;
    alignas(16) static const uint8_t key[16] = {};
    uintptr_t shard = 0;
    g_stringInit(&shard);
    const bool ok = g_createPhase(list, list + 3, record, key, &shard, details, graph, list + 6);
    for (uintptr_t e = list[6]; e && e + 72 <= list[7]; e += 72) {
        const uintptr_t cap = Rd<uintptr_t>(e + 0x20);
        const char* what = cap > 15 ? Rd<const char*>(e + 8) : reinterpret_cast<const char*>(e + 8);
        Log("[contracts]   phase '%s': error %d: %s", PhaseName(record), Rd<int>(e), what ? what : "?");
    }
    if (!ok) Log("[contracts] phase '%s' didn't start", PhaseName(record));
    return ok;
}

static int AdvanceMission(const uint8_t mission[16], const uint8_t phase[16], int state) {
    uint8_t* const details = MissionDetails(mission);
    uint8_t* const token = details ? TokenOf(details, phase) : nullptr;
    if (!token || !g_flowContext || !g_updateFlow || !g_tempAlloc || !g_freeFlowMap || !g_findPhase || !g_createPhase || !g_stringInit) {
        Log("[contracts] the contract's flow can't be asked (%s)", !details ? "no details" : !token ? "phase not in them" : "functions missing");
        return -1;
    }
    *reinterpret_cast<int32_t*>(token + kTokenState) = state;
    struct { uintptr_t head, size; int32_t state, pad; } result{};
    const uintptr_t head = g_tempAlloc(&result, 0x38);
    if (!head) return -1;
    *reinterpret_cast<uintptr_t*>(head) = head;
    *reinterpret_cast<uintptr_t*>(head + 8) = head;
    *reinterpret_cast<uintptr_t*>(head + 0x10) = head;
    *reinterpret_cast<uint16_t*>(head + 0x18) = 0x101;
    result.head = head;
    uintptr_t ctx[8] = {};
    g_flowContext(ctx, details);
    g_updateFlow(ctx, &result, false, 0, 0);
    int started = 0;
    for (uintptr_t n = Rd<uintptr_t>(head); n && n != head && !Rd<uint8_t>(n + 0x19); n = NextNode(n)) {
        uint8_t* t = TokenOf(details, reinterpret_cast<const uint8_t*>(n + 0x20));
        const int to = Rd<int>(n + 0x30);
        if (!t) continue;
        if (to == 1) started += StartPhase(details, ctx[1], t);
        else *reinterpret_cast<int32_t*>(t + kTokenState) = to;
    }
    const int missionState = result.state;
    g_freeFlowMap(&result);
    int active = 0;
    for (uint8_t* t = Rd<uint8_t*>(reinterpret_cast<uintptr_t>(details + kTokens));
         t && t + kTokenSize <= Rd<uint8_t*>(reinterpret_cast<uintptr_t>(details + kTokens + 8)); t += kTokenSize)
        active += Rd<int>(reinterpret_cast<uintptr_t>(t + kTokenState)) == 1;
    Log("[contracts] the contract's flow: %d phase%s started, %d running, mission state %d", started, started == 1 ? "" : "s", active, missionState);
    if (missionState == 6 && !active) return -1;
    return missionState;
}

static int AdvanceMissionSafe(const uint8_t mission[16], const uint8_t phase[16], int state) {
    __try { return AdvanceMission(mission, phase, state); } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[contracts] fault while asking the contract's flow");
        return -1;
    }
}

static void HookPhases() {
    const bool ready = ContractsCap("contracts.phases");
    uint8_t* create = ready ? sco::Sig("contracts.create_phase") : nullptr;
    if (create && HookFunction(create, 15, reinterpret_cast<void*>(&CreatePhaseHook), reinterpret_cast<void**>(&g_createPhaseOrig))) {
        g_createPhase = reinterpret_cast<CreatePhaseFn>(create);
        g_findPhase = SigAs<FindPhaseFn>("contracts.find_phase");
    }
    if (ready) {
        g_tempAlloc = SigAs<TempAllocFn>("contracts.temp_alloc");
        g_flowContext = SigAs<FlowContextFn>("contracts.flow_context");
        g_updateFlow = SigAs<UpdateFlowFn>("contracts.update_flow");
        g_freeFlowMap = SigAs<FreeMapFn>("contracts.free_flow_map");
        g_objectiveInit = SigAs<ObjectiveInitFn>("contracts.objective_init");
        g_emptyLoc = SigAs<EmptyLocFn>("contracts.empty_loc");
        g_timerInit = SigAs<TimerInitFn>("contracts.timer_init");
        g_objectiveCopy = SigAs<ObjectiveCopyFn>("contracts.objective_copy");
        g_activeObjectiveVtbl = reinterpret_cast<uintptr_t>(sco::Sig("contracts.active_objective_vtbl"));
    }
    uint8_t* fn = ready ? sco::Sig("contracts.pending_to_objective") : nullptr;
    const bool pendings = fn && HookFunction(fn, 10, reinterpret_cast<void*>(&PendingToObjectiveHook), reinterpret_cast<void**>(&g_pendingToObjectiveOrig));
    fn = ready ? sco::Sig("contracts.activate_token") : nullptr;
    if (!fn || !HookFunction(fn, 10, reinterpret_cast<void*>(&ActivateTokenHook), reinterpret_cast<void**>(&g_activateTokenOrig)))
        g_activateTokenOrig = nullptr;
    Log("[contracts] phases: start %s, flow %s, hauling objectives %s, their texts %s", g_createPhase ? "ok" : "MISSING",
        g_updateFlow ? "ok" : "MISSING", g_activeObjectiveVtbl ? "ok" : "MISSING", pendings ? "ok" : "MISSING");
}

static const uint8_t* g_entityRemovePlayer = nullptr;   // CMissionEntity's vtable slot 0x720

static int StopMissionModules(const uint8_t mission[16], int reason) {
    uintptr_t modules[16];
    int m = 0, stopped = 0;
    AcquireSRWLockShared(&g_moduleLock);
    for (const Module& mod : g_modules) {
        uint8_t id[16];
        if (mod.module && m < 16 && ModuleMission(mod.module, id) && !memcmp(id, mission, 16)) modules[m++] = mod.module;
    }
    ReleaseSRWLockShared(&g_moduleLock);
    for (int k = 0; k < m; ++k)
        if (g_stopMission && ModuleState(modules[k]) == 3) { g_stopMission(modules[k], reason); ++stopped; }
    return stopped;
}

static void PhaseTest() {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 1000) return;
    last = now;
    char path[MAX_PATH];
    if (!ModLogSibling(path, MAX_PATH, "phase_test.txt")) return;
    FILE* f = _fsopen(path, "r", _SH_DENYNO);
    if (!f) return;
    char word[32] = {};
    const bool read = fscanf_s(f, "%31s", word, static_cast<unsigned>(sizeof(word))) == 1;
    fclose(f);
    DeleteFileA(path);
    const int only = read ? atoi(word + strcspn(word, "0123456789")) : 0;
    word[strcspn(word, "0123456789")] = 0;
    const int state = !read ? 0 : !_stricmp(word, "complete") ? 2 : !_stricmp(word, "fail") ? 3 : 0;
    int ended = 0;
    for (int k = 1; state && k <= kMaxOurs && !ended; ++k) {
        uint8_t mission[16];
        AcquireSRWLockShared(&g_joinLock);
        const int i = (g_oursNext - k + kMaxOurs) % kMaxOurs;
        memcpy(mission, g_ours[i], 16);
        const uintptr_t details = reinterpret_cast<uintptr_t>(g_oursDetails[i]);
        ReleaseSRWLockShared(&g_joinLock);
        if (!details) continue;
        __try {
            int running = 0;
            for (uintptr_t t = Rd<uintptr_t>(details + kTokens); t && t + kTokenSize <= Rd<uintptr_t>(details + kTokens + 8); t += kTokenSize)
                if (Rd<int>(t + kTokenState) == 1 && (!only || ++running == only)) {
                    NotePhaseEnd(mission, reinterpret_cast<const uint8_t*>(t), state);
                    ++ended;
                }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    Log("[contracts] test '%s': %d running phase%s ended", word, ended, ended == 1 ? "" : "s");
}

static void EndScriptedContracts() {
    PhaseTest();
    PhaseEnd ends[16];
    AcquireSRWLockExclusive(&g_phaseEndLock);
    const int n = g_phaseEndCount;
    memcpy(ends, g_phaseEnds, sizeof(ends));
    g_phaseEndCount = 0;
    ReleaseSRWLockExclusive(&g_phaseEndLock);
    for (int i = 0; i < n; ++i) {
        static const char* const kPhase[] = { "?", "?", "Completed", "Failed", "Abandoned", "Deactivated" };
        const int state = ends[i].state;
        Log("[contracts] a contract's phase ended %s", kPhase[state]);
        const int flow = AdvanceMissionSafe(ends[i].mission, ends[i].phase, state);
        if (flow == 6) continue;
        const int action = flow == 2 ? 4 : flow == 3 ? 2 : flow == 4 ? 3 : state == 2 ? 4 : state == 3 ? 2 : 3;
        __try {
            const uintptr_t log = g_endMission ? MissionLogOf(ends[i].mission) : 0;
            Log("[contracts] the contract %s", !log ? "can't end (no mission log)" : action == 4 ? "completes" : action == 2 ? "fails" : "is abandoned");
            if (log) g_endMission(log, ends[i].mission, action, 1, 0, "None", 0);
            if (const int stopped = StopMissionModules(ends[i].mission, 2)) Log("[contracts] %d more of its modules stopped", stopped);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[contracts] fault while ending a contract its script finished");
        }
    }
}

using LeaveMissionFn = void*(__fastcall*)(uintptr_t service, void* future, const uint8_t* mission, uint64_t player);
static LeaveMissionFn g_leaveMissionOrig = nullptr;
static uint8_t        g_abandoned[8][16];
static int            g_abandonedCount = 0;

static void* __fastcall LeaveMissionHook(uintptr_t service, void* future, const uint8_t* mission, uint64_t player) {
    void* result = g_leaveMissionOrig(service, future, mission, player);
    __try {
        if (mission && IsOurMission(mission)) {
            AcquireSRWLockExclusive(&g_phaseEndLock);
            if (g_abandonedCount < 8) memcpy(g_abandoned[g_abandonedCount++], mission, 16);
            ReleaseSRWLockExclusive(&g_phaseEndLock);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return result;
}

// Abandoning costs nothing. The boxes we spawned are taken back where we can reach them (the
// ghost); whatever already moved into a ship or a backpack stays with the player. Money already
// released for delivered boxes is not clawed back either - the station has the cargo and the player
// earned it. What keeps this from being a farm is that a box only ever pays once (paidTotal in
// contracts.db), a box can only be delivered to a station, and the reward is read per mission.
static void AbandonContracts() {
    uint8_t missions[8][16];
    AcquireSRWLockExclusive(&g_phaseEndLock);
    const int n = g_abandonedCount;
    memcpy(missions, g_abandoned, sizeof(missions));
    g_abandonedCount = 0;
    ReleaseSRWLockExclusive(&g_phaseEndLock);
    for (int i = 0; i < n; ++i) {
        __try {
            const uintptr_t log = MissionLogOf(missions[i]);
            if (!log || !g_findEntry || !g_findEntry(log, missions[i])) continue;
            int stopped = 0;
            uintptr_t modules[16];
            int m = 0;
            AcquireSRWLockShared(&g_moduleLock);
            for (const Module& mod : g_modules) {
                uint8_t id[16];
                if (mod.module && m < 16 && ModuleMission(mod.module, id) && !memcmp(id, missions[i], 16)) modules[m++] = mod.module;
            }
            ReleaseSRWLockShared(&g_moduleLock);
            for (int r = 0; r < g_runningCount; ++r)
                if (!memcmp(g_running[r].mission, missions[i], 16)) {
                    g_running[r].step = kDone;
                    // Take back whatever is still in the ghost so a later contract never sees it. What
                    // is not in the ghost is with the player and stays there: no penalty, no chase.
                    int issued = 0;
                    __try { RemoveContractCargo(g_running[r], false, &issued); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                    if (g_running[r].paidTotal > 0)
                        Log("[contracts] '%s': abandoned after %d aUEC was paid for delivered boxes - kept",
                            g_running[r].contract, g_running[r].paidTotal);
                }
            bool entity = false;
            uint64_t meId = 0;
            const uintptr_t me = m ? MissionEntityOf(modules[0], meId) : 0;
            if (me && g_entityRemovePlayer
                && Rd<uintptr_t>(Rd<uintptr_t>(me) + cg::kEntityCreateObjectiveSlot) == reinterpret_cast<uintptr_t>(g_createObjective)
                && Rd<uintptr_t>(Rd<uintptr_t>(me) + cg::kEntityRemovePlayerSlot) == reinterpret_cast<uintptr_t>(g_entityRemovePlayer)) {
                const uint64_t you = MissionPlayer(missions[i]);
                VCall<char>(me, cg::kEntityRemovePlayerSlot, &you, false);
                entity = true;
            }
            const bool still = g_findEntry(log, missions[i]) != 0;
            if (still) {
                for (int k = 0; k < m; ++k)
                    if (g_stopMission && ModuleState(modules[k]) == 3) { g_stopMission(modules[k], 4); ++stopped; }
                if (g_endMission) g_endMission(log, missions[i], 3, 1, 0, "Player Abandoned", 0);
            }
            Log("[contracts] you abandoned a contract: %s%s", entity ? "its mission entity let you go" : "no mission entity",
                still ? (stopped ? ", then ended directly (its script stopped)" : ", then ended directly") : "");
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[contracts] fault while abandoning a contract");
        }
    }
}

static void HookAbandon() {
    if (!ContractsCap("contracts.abandon")) {
        Log("[!] contracts: the offline mission service's abandon wasn't found; mobiGlas > Abandon won't end contracts");
        return;
    }
    g_entityRemovePlayer = sco::Sig("contracts.mission_entity_remove_player");
    uint8_t* slot = sco::Sig("contracts.offline_service_vtbl") + cg::kServiceLeaveMissionSlot;
    const uint8_t* fn = sco::Sig("contracts.offline_leave_mission");
    const uintptr_t hook = reinterpret_cast<uintptr_t>(&LeaveMissionHook);
    DWORD err = 0;
    g_leaveMissionOrig = reinterpret_cast<LeaveMissionFn>(const_cast<uint8_t*>(fn));
    if (!WriteCode(slot, reinterpret_cast<const uint8_t*>(&hook), sizeof(hook), err)) {
        g_leaveMissionOrig = nullptr;
        Log("[!] contracts: couldn't hook the mission service's abandon (%lu)", err);
    }
    Log("[contracts] abandon: service %s, module stop %s", g_leaveMissionOrig ? "ok" : "MISSING", g_stopMission ? "ok" : "MISSING");
}

using EndHaulingFn = void(__fastcall*)(uintptr_t service, const uint8_t* params);
static EndHaulingFn g_endHaulingOrig = nullptr;

static void __fastcall EndHaulingHook(uintptr_t service, const uint8_t* params) {
    __try {
        const uint8_t* mission = params + 8;
        const bool ours = IsOurMission(mission);
        const char* what = *reinterpret_cast<const char* const*>(params);
        Log("[contracts] hauling: end objective + phase asked for %s mission (objective '%s', states %d/%d)", ours ? "our" : "another",
            what ? what : "?", *reinterpret_cast<const int*>(params + 0x28), *reinterpret_cast<const int*>(params + 0x2C));
        if (ours) {
            NotePhaseEnd(mission, params + 0x18, 2);
            return;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_endHaulingOrig(service, params);
}

static void HookHaulingEnds() {
    if (!g_offlineServiceVtbl) return;
    uint8_t* slot = reinterpret_cast<uint8_t*>(g_offlineServiceVtbl + cg::kServiceEndHaulingSlot);
    const uintptr_t hook = reinterpret_cast<uintptr_t>(&EndHaulingHook);
    DWORD err = 0;
    g_endHaulingOrig = SigAs<EndHaulingFn>("contracts.offline_end_hauling");
    if (!WriteCode(slot, reinterpret_cast<const uint8_t*>(&hook), sizeof(hook), err)) {
        g_endHaulingOrig = nullptr;
        Log("[!] contracts: couldn't hook RequestEndHaulingObjectiveAndPhase (%lu); hauling contracts won't end", err);
    }
}

static void HookPhaseEnds() {
    if (!ContractsCap("contracts.phase_ends")) {
        Log("[!] contracts: the offline mission service's RequestEndMissionPhase wasn't found; contracts run by their scripts won't end");
        return;
    }
    uint8_t* slot = sco::Sig("contracts.offline_service_vtbl") + cg::kServiceEndPhaseSlot;
    const uint8_t* fn = sco::Sig("contracts.offline_end_phase");
    const uintptr_t hook = reinterpret_cast<uintptr_t>(&EndPhaseHook);
    DWORD err = 0;
    g_endPhaseOrig = reinterpret_cast<EndPhaseFn>(const_cast<uint8_t*>(fn));
    if (!WriteCode(slot, reinterpret_cast<const uint8_t*>(&hook), sizeof(hook), err)) {
        g_endPhaseOrig = nullptr;
        Log("[!] contracts: couldn't hook RequestEndMissionPhase (%lu)", err);
    }
}

static void Finish(Running& r) {
    r.step = kDone;
    // Read what is still owed before the engine ends the mission: once g_endMission runs the mission
    // log is gone and the reward reads 0. Every proportional payment already moved paidTotal, so this
    // is the remainder, not the whole reward.
    const int owed = r.rewardTotal > 0 ? (r.rewardTotal - r.paidTotal > 0 ? r.rewardTotal - r.paidTotal : 0) : 0;
    // Delivered boxes were already paid for; they stay with the station. Anything still in our ghost
    // is ours to take back, and that is never worth blocking the completion over.
    __try { RemoveContractCargo(r, true); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    uintptr_t actor = 0, player = 0;
    const uintptr_t log = g_endMission && GetLocalPlayer(actor, player) ? EntityComponent(player, "SCPlayerMissionLog") : 0;
    const uintptr_t entry = log && g_findEntry ? g_findEntry(log, r.mission) : 0;
    const int reward = r.rewardTotal > 0 ? r.rewardTotal : (entry && g_totalReward ? g_totalReward(entry) : 0);
    TakePayment(r.mission);
    // The engine's own drop-off objective is finished first, then the mission itself ends.
    if (r.spotsKnown) CompleteKeptObjective(r, false);
    g_endMission(log, r.mission, 4, 1, 0, "None", 0);
    g_objectiveStep = "paying";
    // Cargo contracts pay by delivered boxes: the proportional payments already covered everything
    // except the last one, and only the remainder is released here. Other contracts pay in one go.
    const int delta = r.rewardTotal > 0 ? owed : reward;
    const uintptr_t wallet = delta > 0 && g_updateBalance ? EntityComponent(player, "IWallet") : 0;
    const bool paid = wallet && g_updateBalance(wallet, 1, delta);
    if (paid) WalletQueueDelta(delta, 1, "contract:reward");
    if (r.rewardTotal > 0) NoteReward(r.mission, r.rewardTotal, r.rewardTotal, &r);
    Log("[contracts] '%s': contract complete%s; %s %d aUEC%s (wallet %lld)", r.contract, log ? "" : " (NO mission log - not ended)",
        r.rewardTotal > 0 ? "final payment" : "reward", delta,
        paid ? "" : wallet ? ", NOT paid (the wallet refused)" : ", NOT paid",
        static_cast<long long>(wallet ? Rd<int64_t>(wallet + kWalletUec) : -1));
    SaveWallet();
}

static void UpdateRunning(DWORD now) {
    static DWORD last = 0;
    if (now - last < 1000 || !g_runningCount) return;
    last = now;
    const int command = TestCommand();
    const LONG ended = InterlockedExchange(&g_emFinished, -1);
    uintptr_t actor = 0, player = 0;
    double you[3] = {};
    const bool live = GetLocalPlayer(actor, player);
    if (live) Vec3Out(player, 0x318, you);
    Running* newest = nullptr;
    Running* fighting = nullptr;
    for (int i = 0; i < g_runningCount; ++i) {
        Running& r = g_running[i];
        if (r.step == kDone) continue;
        g_objectiveStep = "updating a contract";
        if (r.step == kPending) { if (live) StartPending(r, now); continue; }
        newest = &r;
        const Act act = r.flow->steps[r.step].act;
        // Cargo first, distance second. A box dropped this second only shows in the mirror once the
        // projection tick has written it, and the drop-off can be a station whose entity the old
        // chain never resolved - then TargetOf fails while the juice is already in the container.
        // So the cargo checks run before the early return below, not after it.
        if (r.cargoDef) {
            __try {
                RefreshIssuedUnits(r, now);
                TickPickupGate(r, now);
    TickShelfCheck(r, now);
                TickDeliveries(r, now);
            } __except (EXCEPTION_EXECUTE_HANDLER) { Log("[contracts] '%s': fault while checking cargo", r.contract); }
            if (r.step == kDone) continue;
        }
        // Step 1 of a cargo contract is the run to the drop-off, and the delivered-box check above
        // owns it: distance never completes it, only boxes landing in the station do.
        const bool byCargo = act == Act::Deliver && r.cargoDef && r.deliverLegCount > 0;
        double at[3];
        uintptr_t zone = 0;
        if (!live || !TargetOf(r, at, zone)) continue;
        // A log takeover has no target entity: its zone is wherever the player is now, so the
        // ground probe measures the right planet instead of the one the contract was accepted at.
        if (r.spotsKnown) { const uintptr_t pz = VCall<uintptr_t>(player, 0x6B8); if (pz) zone = pz; }
        const double d = Distance(at, you);
        if (act == Act::Away) {
            if (d > kAwayM) { Log("[contracts] '%s': you're out (%.0f km)", r.contract, d / 1000.0); NextStep(r, now); }
        } else if (act == Act::Deliver && !r.dropoff) {
            if (byCargo) continue;
            if (d < kHomeM) {
                Log("[contracts] '%s': you're back (%.0f m)", r.contract, d);
                if (CanDeliver(r, now)) NextStep(r, now);
            }
        } else if (act == Act::Travel || act == Act::Deliver) {
            if (r.ground < 0 && d < kProbeM) {
                r.ground = ProbeGround(zone, at, d);
                if (r.ground >= 0) Log("[contracts] '%s': the location is %s", r.contract, r.ground ? "on the ground" : "in space");
            }
            if (r.ground >= 0 && d < (r.ground ? kNearGroundM : kNearSpaceM)) {
                Log("[contracts] '%s': you reached the location (%.0f m)", r.contract, d);
                // At the pickup point (Travel) cargo is issued inside NextStep. At the drop-off the
                // box count decides (TickDeliveries), so the distance alone never advances it.
                if (!byCargo && (act != Act::Deliver || CanDeliver(r, now))) NextStep(r, now);
            }
        } else if (act == Act::Fight) {
            if (!r.started) { if (d < (r.ground == 1 ? kNearGroundM : kNearSpaceM)) StartFight(r, zone, at); }
            else if (r.ground == 1) {
                const int before = r.npcCount;
                UpdateGroundHostiles(r);
                if (r.npcCount < before) Log("[contracts] '%s': %d hostile(s) left", r.contract, r.npcCount);
                if (!r.npcCount) NextStep(r, now);
            } else if (!fighting) fighting = &r;
        } else if (act == Act::Search) {
            if (d > (r.ground == 1 ? kSearchGroundM : kSearchSpaceM)) r.since = now;
            else if (now - r.since >= kSearchMs) NextStep(r, now);
        }
    }
    if (command == 1 && newest) { Log("[contracts] test: next step for '%s'", newest->contract); NextStep(*newest, now); }
    else if (command == 2 && newest) { Log("[contracts] test: completing '%s'", newest->contract); Finish(*newest); }
    else if (command == 3 && newest && live) {
        const int before = newest->npcCount;
        const int n = SpawnGroundHostiles(*newest, VCall<uintptr_t>(player, 0x6B8), you);
        Log("[contracts] test: %d ground hostile(s) around you for '%s'", n - before, newest->contract);
    } else if (command == 4 && live) {
        Running* c = nullptr;
        for (int i = 0; i < g_runningCount; ++i)
            if (g_running[i].step >= 0 && g_running[i].step != kDone && g_running[i].flow->steps[1].act == Act::Fight) c = &g_running[i];
        const uintptr_t zone = VCall<uintptr_t>(player, 0x6B8);
        const uintptr_t planet = PlanetZoneOf(zone);
        double up[3], high[3];
        if (c && planet && UpAt(planet, you, up)) {
            for (int k = 0; k < 3; ++k) high[k] = you[k] + up[k] * 80.0;
            if (c->step == 0) NextStep(*c, now);
            c->ground = 1;
            c->started = true;
            c->npcCount = 0;
            Log("[contracts] test: %d hostile(s) dropped for '%s'", SpawnGroundHostiles(*c, zone, high), c->contract);
        }
    } else if (command == 5) {
        for (int i = 0; i < g_runningCount; ++i)
            for (int k = 0; k < g_running[i].npcCount; ++k) RemoveEntityById(g_running[i].npcs[k]);
        Log("[contracts] test: ground hostiles removed");
    }
    if (ended < 0 || !fighting) return;
    if (ended == 10) { fighting->started = false; Log("[contracts] '%s': the hostiles left; they come back when you're there", fighting->contract); }
    else NextStep(*fighting, now);
}

static int LogFault(const EXCEPTION_POINTERS* ep, const char* what) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    const uintptr_t game = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    char trail[640] = {}, type[96] = {};
    size_t len = 0;
    __try {
        if (er->ExceptionCode == 0xE06D7363 && er->NumberParameters >= 4) {
            const uintptr_t image = er->ExceptionInformation[3];
            const int* info = reinterpret_cast<const int*>(er->ExceptionInformation[2]);
            const int* types = reinterpret_cast<const int*>(image + info[3]);
            const int* first = reinterpret_cast<const int*>(image + types[1]);
            sprintf_s(type, " (%s)", reinterpret_cast<const char*>(image + first[1] + 16));
        }
        CONTEXT ctx = *ep->ContextRecord;
        for (int i = 0; i < 16 && ctx.Rip && len + 48 < sizeof(trail); ++i) {
            HMODULE mod = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(ctx.Rip), &mod) && reinterpret_cast<uintptr_t>(mod) == game) {
                len += sprintf_s(trail + len, sizeof(trail) - len, " %llx", static_cast<unsigned long long>(ctx.Rip - game + 0x140000000ull));
            } else {
                char path[MAX_PATH] = "?";
                if (mod) GetModuleFileNameA(mod, path, MAX_PATH);
                const char* name = strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path;
                len += sprintf_s(trail + len, sizeof(trail) - len, " %s+%llx", name,
                                 static_cast<unsigned long long>(ctx.Rip - reinterpret_cast<uintptr_t>(mod)));
            }
            DWORD64 image = 0;
            if (PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr)) {
                PVOID data = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &data, &frame, nullptr);
            } else {
                ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                ctx.Rsp += 8;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    Log("[contracts] fault %08lx%s %s (address %llx); through%s", er->ExceptionCode, type, what,
        static_cast<unsigned long long>(er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0), trail);
    return EXCEPTION_EXECUTE_HANDLER;
}

static void UpdateRunningSafe(DWORD now) {
    __try { UpdateRunning(now); } __except (LogFault(GetExceptionInformation(), "while updating our contracts")) {}
}

// The reputation-service checks are features.h's contracts.reputation rows: each site loads the
// services global, then calls through it in one of two forms (told apart by the byte at
// +kReputationTail); the patch at +kReputationPatch skips the call when the service is missing.
static int PatchReputationServiceChecks() {
    namespace fx = sco::game::features;
    size_t n = 0;
    const fx::Capability* caps = fx::Capabilities(n);
    if (!CapReady(caps, n, "contracts.reputation")) return -1;
    static const struct { uint8_t tail; uint8_t patch[13]; size_t n; } kForms[] = {
        { 0x48, { 0x48, 0x8B, 0xC8, 0xE3, 0x07, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x58, 0x90 }, 12 },         // 48 8B 51 58 48 8B C8 FF D2
        { 0x4C, { 0x48, 0x8B, 0xC8, 0xE3, 0x08, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x58, 0x90, 0x90 }, 13 },   // 4C 8B 41 58 48 8B C8 41 FF D0
    };
    int patched = 0;
    for (size_t c = 0; c < n; ++c) {
        if (strcmp(caps[c].name, "contracts.reputation") != 0) continue;
        for (size_t r = 0; r < caps[c].count; ++r) {
            if (strncmp(caps[c].rows[r], "contracts.reputation_check.", 27) != 0) continue;
            uint8_t* site = sco::Sig(caps[c].rows[r]);
            for (const auto& form : kForms) {
                DWORD err = 0;
                if (site[fx::kReputationTail] == form.tail && WriteCode(site + fx::kReputationPatch, form.patch, form.n, err)) ++patched;
            }
        }
    }
    return patched;
}

static bool SkipGameRewards(bool ready) {
    uint8_t* site = ready ? sco::Sig("contracts.send_rewards_authority") : nullptr;
    if (!site) return false;
    static const uint8_t nops[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    DWORD err = 0;
    return WriteCode(site + cg::kSendRewardsJnz, nops, sizeof(nops), err);
}

static void FindPayout(bool ready) {
    if (!ready) return;
    g_findEntry     = SigAs<FindEntryFn>("contracts.find_entry");
    g_findEntryAny  = SigAs<FindEntryFn>("contracts.find_entry_any");
    g_totalReward   = SigAs<TotalRewardFn>("contracts.total_reward");
    g_updateBalance = SigAs<UpdateBalanceFn>("contracts.update_balance");
}

using AsyncUpdateBalanceFn = void*(__fastcall*)(uintptr_t wallet, void* out, uint8_t currency, int64_t amount, void* reason, void* a6);
static AsyncUpdateBalanceFn g_asyncUpdateBalanceOrig = nullptr;

static void* __fastcall AsyncUpdateBalanceHook(uintptr_t wallet, void* out, uint8_t currency, int64_t amount, void* reason, void* a6) {
    if (amount && g_updateBalance) {
        char ok = 0;
        __try { ok = g_updateBalance(wallet, currency, amount); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        Log("[shops] %s of %lld (currency %u) taken through the wallet here: %s", amount < 0 ? "payment" : "deposit",
            static_cast<long long>(amount < 0 ? -amount : amount), currency, ok ? "done" : "FAILED");
        if (ok) {
            WalletQueueDelta(amount, currency, amount < 0 ? "engine:shop-payment" : "engine:shop-deposit");
            return g_asyncUpdateBalanceOrig(wallet, out, currency, 0, reason, a6);
        }
    }
    return g_asyncUpdateBalanceOrig(wallet, out, currency, amount, reason, a6);
}

static void HookShopPayments() {
    const bool ready = ContractsCap("contracts.shop_payments");
    if (ready && !g_updateBalance) g_updateBalance = SigAs<UpdateBalanceFn>("contracts.update_balance");
    uint8_t* fn = ready ? sco::Sig("contracts.async_update_balance") : nullptr;
    const bool ok = fn && g_updateBalance && HookFunction(fn, 15, reinterpret_cast<void*>(&AsyncUpdateBalanceHook),
                                                          reinterpret_cast<void**>(&g_asyncUpdateBalanceOrig));
    Log("[shops] wallet payments %s", ok ? "taken here (no ledger service offline)" : "NOT hooked: shops can't take money");
}

static void HookContractSteps() {
    const int checks = PatchReputationServiceChecks();
    if (checks < 0) Log("[!] contracts: reputation service checks: the internal services weren't found; finishing a contract may freeze the game");
    else Log("[contracts] reputation service checks: %d site(s) patched (offline a contract's reputation reward fails instead of freezing)", checks);
    const bool rewards = ContractsCap("contracts.rewards");
    const bool skip = SkipGameRewards(rewards);
    if (!skip) Log("[!] contracts: the game's reward processing couldn't be switched off; finishing a contract may freeze the game");
    FindPayout(rewards);
    Log("[contracts] rewards: game's processing %s, mission log entry %s (client's %s), total reward %s, wallet update %s", skip ? "off" : "ON",
        g_findEntry ? "ok" : "MISSING", g_findEntryAny ? "ok" : "MISSING", g_totalReward ? "ok" : "MISSING", g_updateBalance ? "ok" : "MISSING");
    HookShopPayments();
    const bool steps = ContractsCap("contracts.steps");
    g_endMission = steps ? SigAs<EndMissionFn>("contracts.end_mission") : nullptr;
    const bool payHook = g_endMission && HookFunction(reinterpret_cast<uint8_t*>(g_endMission), 10,
        reinterpret_cast<void*>(&EndMissionHook), reinterpret_cast<void**>(&g_endMissionOrig));
    if (!payHook) Log("[!] contracts: EndMission not hooked; contracts finished by their own scripts won't pay");
    uint8_t* fn = steps ? sco::Sig("contracts.em_module_finished") : nullptr;
    const bool emHook = fn && HookFunction(fn, 15, reinterpret_cast<void*>(&EmFinishedHook), reinterpret_cast<void**>(&g_emFinishedOrig));
    g_sendComms = steps ? SigAs<SendCommsFn>("contracts.send_comms") : nullptr;
    if (!g_sendComms) Log("[!] contracts: mission comms (SendCommsNotification) not found; no mission-giver calls");
    fn = steps ? sco::Sig("contracts.helper_spawned") : nullptr;
    const bool helperHook = fn && HookFunction(fn, 10, reinterpret_cast<void*>(&HelperSpawnedHook), reinterpret_cast<void**>(&g_helperSpawnedOrig));
    Log("[contracts] contract steps: end mission %s, environmental mission end %s, delivery helpers %s",
        g_endMission ? "ok" : "MISSING", emHook ? "ok" : "MISSING", helperHook ? "ok" : "MISSING");
}

static void PrepareModule(uintptr_t module) {
    __try {
        bool created = Rd<uint8_t>(module + kModuleHasInstance) != 0, failed = Rd<uint8_t>(module + kModuleInstanceFailed) != 0;
        const bool create = !created && !failed;
        if (create) {
            VCall<void>(module, kCreateInstanceSlot, uintptr_t(0));
            created = Rd<uint8_t>(module + kModuleHasInstance) != 0;
            failed = Rd<uint8_t>(module + kModuleInstanceFailed) != 0;
        }
        Log("[contracts] our mission module %p: mission instance %s%s", reinterpret_cast<void*>(module),
            created ? "ready" : failed ? "FAILED (the game couldn't build the mission)" : "still missing", create ? " (created it now)" : "");
        if (!created || ModuleState(module) != 0) return;
        *reinterpret_cast<int*>(module + kModuleState) = 1;
        const uint8_t gained = 1;
        g_authorityOrig(module, &gained, 0, 0, 0);
        Log("[contracts] our mission module %p: asked the mission service again, state now %d", reinterpret_cast<void*>(module), ModuleState(module));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[contracts] fault while preparing our mission module %p", reinterpret_cast<void*>(module));
    }
}

static void StartWaitingModules() {
    if (!g_startMission) return;
    const DWORD now = GetTickCount();
    uintptr_t due[8], seen[8], prepare[8];
    int n = 0, s = 0, p = 0;
    AcquireSRWLockExclusive(&g_moduleLock);
    for (Module& m : g_modules) {
        if (!m.module || m.done || now - m.since < kStartAfterMs) continue;
        if (now - m.since > kWatchMs) { m.done = true; continue; }
        uint8_t id[16];
        if (!ModuleMission(m.module, id)) { m.done = true; continue; }
        if (!IsOurMission(id)) continue;
        if (!m.seen && s < 8) { m.seen = true; seen[s++] = m.module; }
        const int state = ModuleState(m.module);
        if (state == 0 && !m.prepared && g_authorityOrig && p < 8) {
            m.prepared = true; m.preparedAt = now;
            prepare[p++] = m.module;
            continue;
        }
        if (state != 1 || (m.prepared && now - m.preparedAt < kAnswerWaitMs)) continue;
        m.done = true;
        if (n < 8) due[n++] = m.module;
    }
    ReleaseSRWLockExclusive(&g_moduleLock);
    for (int i = 0; i < s; ++i) {
        Log("[contracts] our mission module %p is here (state %d)", reinterpret_cast<void*>(seen[i]), ModuleState(seen[i]));
        uint8_t id[16];
        if (ModuleMission(seen[i], id)) StartContractSafe(seen[i], id);
    }
    for (int i = 0; i < p; ++i) PrepareModule(prepare[i]);
    for (int i = 0; i < n; ++i) {
        __try {
            g_startMission(due[i], 2);
            Log("[contracts] started our mission module %p (state now %d)", reinterpret_cast<void*>(due[i]), ModuleState(due[i]));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[contracts] fault while starting our mission module %p", reinterpret_cast<void*>(due[i]));
        }
    }
}

static void JoinMissionEntities() {
    Joining joining[kMaxOurs];
    AcquireSRWLockExclusive(&g_joinLock);
    const int n = g_joiningCount;
    memcpy(joining, g_joining, sizeof(joining));
    g_joiningCount = 0;
    ReleaseSRWLockExclusive(&g_joinLock);
    if (!n) return;
    for (int i = 0; i < n; ++i) {
        const uint64_t player = MissionPlayer(joining[i].mission);
        if (!player || !g_addActivePlayer) { Log("[contracts] can't add you to the mission entity (player %d)", player != 0); continue; }
        __try {
            g_addActivePlayer(joining[i].entity, player, true);
            Log("[contracts] you joined mission entity %p", reinterpret_cast<void*>(joining[i].entity));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[contracts] fault while adding you to mission entity %p", reinterpret_cast<void*>(joining[i].entity));
        }
    }
}

static void ResolveMissionCreation() {
    HookMissionDiagnostics();
    InstallObjectiveMarkerGuard();
    HookMissionEntity();
    HookMissionModules();
    HookContractSteps();
    FindMissionStreamRadius();
    FindOfflineMissionService();
    HookPhaseEnds();
    HookPhases();
    HookHaulingEnds();
    HookAbandon();
    FindMissionLogCalls();
    if (ContractsCap("contracts.mission_creation")) {
        g_factoryCreate   = SigAs<FactoryCreateFn>("contracts.factory_create");
        g_copyPropertyMap = SigAs<CopyMapFn>("contracts.copy_property_map");
        g_getShardGraph   = SigAs<GetShardGraphFn>("contracts.get_shard_graph");
        g_shardStoreOwner = SigAs<uintptr_t*>("contracts.shard_store_owner");
        g_shardStoreOff   = Rel32(sco::Sig("contracts.shard_store_get") + cg::kShardStoreOffDisp);
        g_urnFromEntity   = SigAs<UrnFromEntityFn>("contracts.urn_from_entity");
        g_assignUrn       = SigAs<AssignUrnFn>("contracts.assign_urn");
        g_stringInit      = SigAs<StringInitFn>("contracts.string_init");
    }
    if (!g_copyPropertyMap) Log("[!] contracts: property map copy not found; missions get new locations instead of the offer's");
}

static void* __fastcall AcceptHook(uintptr_t broker, void* out, const uint8_t* request);

void ResolveContractsApi(const Section&, const Section&) {
    if (ContractsCap("contracts.list")) {
        g_queryReply = SigAs<QueryReplyFn>("contracts.query_reply");
        g_missionSystem = SigAs<uintptr_t*>("contracts.mission_system");
        g_generatorOff = sco::Sig("contracts.mission_generator_get")[cg::kGeneratorOffDisp];
    }
    ResolveMissionCreation();

    if (ContractsCap("contracts.auto_accept")) {
        const uintptr_t game = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        for (int i = 1; i <= cg::kAutoAcceptCallers && g_autoAcceptCount < 4; ++i) {
            char id[48];
            sprintf_s(id, "contracts.auto_accept_caller.%d", i);
            g_autoAccept[g_autoAcceptCount++] = static_cast<DWORD>(reinterpret_cast<uintptr_t>(sco::Sig(id)) - game);
        }
    }

    if (ContractsCap("contracts.accept")) {
        uint8_t* stub = sco::Sig("contracts.accept_stub");
        g_resolve = SigAs<ResolveFn>("contracts.accept_resolve");
        const uintptr_t hook = reinterpret_cast<uintptr_t>(&AcceptHook);
        DWORD err = 0;
        if (WriteCode(sco::Sig("contracts.accept_slot"), reinterpret_cast<const uint8_t*>(&hook), sizeof(hook), err))
            g_acceptStub = reinterpret_cast<AcceptFn>(stub);
        else
            Log("[contracts] couldn't hook AcceptContract (%lu)", err);
    }

    Log("[contracts] list filler %s, accept hook %s, mission system %s (generator +%Xh), %d auto-accept callers",
        g_queryReply ? "ok" : "MISSING", g_acceptStub ? "ok" : "MISSING",
        g_missionSystem ? "ok" : "MISSING", static_cast<unsigned>(g_generatorOff), g_autoAcceptCount);
    Log("[contracts] mission creation: factory %s, shard graph %s, shard store %s, owner %s/%s, string %s, accept answer %s, offline mission service %s",
        g_factoryCreate ? "ok" : "MISSING", g_getShardGraph ? "ok" : "MISSING", g_shardStoreOwner ? "ok" : "MISSING",
        g_urnFromEntity ? "ok" : "MISSING", g_assignUrn ? "ok" : "MISSING", g_stringInit ? "ok" : "MISSING",
        g_resolve ? "ok" : "MISSING", g_offlineServiceVtbl ? "ok" : "MISSING");
    Log("[contracts] mission log: AddMission %s, add player %s, details copy %s, phase handler %s, phase activation %s",
        g_addMission ? "ok" : "MISSING", g_addPlayer ? "ok" : "MISSING", g_copyDetails ? "ok" : "MISSING",
        g_makePhaseHandler ? "ok" : "MISSING", g_phaseActivate ? "ok" : "MISSING");
}

constexpr int kMaxDefs = 16384;
struct Def { uint8_t id[16]; uint8_t generator[16]; char name[88]; bool listed; };
static Def g_defs[kMaxDefs];
static int g_defCount = 0;

static uintptr_t Generator() {
    const uintptr_t ms = g_missionSystem ? *g_missionSystem : 0;
    return ms ? Rd<uintptr_t>(ms + g_generatorOff) : 0;
}

static uintptr_t NextNode(uintptr_t n) {
    uintptr_t r = Rd<uintptr_t>(n + 0x10);
    if (!Rd<uint8_t>(r + 0x19)) {
        while (!Rd<uint8_t>(Rd<uintptr_t>(r) + 0x19)) r = Rd<uintptr_t>(r);
        return r;
    }
    uintptr_t p = Rd<uintptr_t>(n + 8);
    while (!Rd<uint8_t>(p + 0x19) && n == Rd<uintptr_t>(p + 0x10)) { n = p; p = Rd<uintptr_t>(p + 8); }
    return p;
}

static int ReadDefinitions() {
    const uintptr_t gen = Generator();
    const uintptr_t head = gen ? Rd<uintptr_t>(gen + kContractMap) : 0;
    if (!head || Rd<uint8_t>(head + 0x19) != 1) { Log("[contracts] no contract generator"); return 0; }
    int n = 0;
    for (uintptr_t node = Rd<uintptr_t>(head); node != head && n < kMaxDefs; node = NextNode(node)) {
        Def& d = g_defs[n++];
        memcpy(d.id, reinterpret_cast<const void*>(node + 0x20), 16);
        memcpy(d.generator, reinterpret_cast<const void*>(node + 0x70), 16);
        const uintptr_t data = node + 0x30;
        const char* name = reinterpret_cast<const char*(__fastcall*)(uintptr_t)>(Rd<uintptr_t>(Rd<uintptr_t>(data)))(data);
        strncpy_s(d.name, name ? name : "?", _TRUNCATE);
        d.listed = false;
    }
    Log("[contracts] %d contract definitions", n);
    return n;
}

static bool ContainsNoCase(const char* s, const char* sub) {
    const size_t n = strlen(sub);
    for (; *s; ++s)
        if (_strnicmp(s, sub, n) == 0) return true;
    return false;
}

struct Scripted { uint8_t id[16]; bool runs; };
static Scripted* g_scripted = nullptr;
static int       g_scriptedCount = 0;
static bool      g_scriptedSwapped = false;

static int HexNibble(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void ReadContractScripts() {
    char path[MAX_PATH];
    if (g_scripted || !DataFilePath(path, sizeof(path), "contract_scripts.txt")) return;
    FILE* f = _fsopen(path, "r", _SH_DENYNO);
    if (!f) { Log("[contracts] %s is missing; no contracts listed", path); return; }
    g_scripted = static_cast<Scripted*>(calloc(kMaxDefs, sizeof(Scripted)));
    if (!g_scripted) { fclose(f); return; }
    static char line[8192];
    int runs = 0;
    while (g_scriptedCount < kMaxDefs && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* name = strchr(line, ' ');
        char* scripts = name ? strchr(name + 1, ' ') : nullptr;
        if (line[0] == '#' || !scripts || name - line != 32) continue;
        Scripted& s = g_scripted[g_scriptedCount];
        bool ok = true;
        for (int i = 0; i < 16 && ok; ++i) {
            const int hi = HexNibble(line[2 * i]), lo = HexNibble(line[2 * i + 1]);
            ok = hi >= 0 && lo >= 0;
            s.id[i] = static_cast<uint8_t>(hi << 4 | lo);
        }
        if (!ok) continue;
        s.runs = true;
        for (char* p = scripts + 1; p && *p; ) {
            char* bar = strchr(p, '|');
            if (bar) *bar = 0;
            char full[320];
            if (strcmp(p, "-") && (sprintf_s(full, "Libs/Subsumption/Missions/PU/%s", p) < 0 || !HaveScript(full))) s.runs = false;
            p = bar ? bar + 1 : nullptr;
        }
        runs += s.runs;
        ++g_scriptedCount;
    }
    fclose(f);
    Log("[contracts] %d contracts known; %d run CIG's way here (scripts we have, or hauling)", g_scriptedCount, runs);
}

static const Scripted* ScriptedOf(const uint8_t id[16]) {
    uint8_t swapped[16];
    memcpy(swapped, id + 8, 8);
    memcpy(swapped + 8, id, 8);
    for (int i = 0; i < g_scriptedCount; ++i) {
        if (!memcmp(g_scripted[i].id, id, 16)) return &g_scripted[i];
        if (!memcmp(g_scripted[i].id, swapped, 16)) { g_scriptedSwapped = true; return &g_scripted[i]; }
    }
    return nullptr;
}

static bool Listable(const Def& d) {
    if (ContainsNoCase(d.name, "Pyro") || ContainsNoCase(d.name, "Nyx") || ContainsNoCase(d.name, "NOTFORRELEASE")) return false;
    const Scripted* s = ScriptedOf(d.id);
    return s && s->runs;
}

static bool ListContractById(const uint8_t id[16], uint64_t handle, uint64_t player, int seed) {
    struct { uint8_t id[16]; uint64_t handle; int32_t seed, pad; uint64_t player; } capture{};
    memcpy(capture.id, id, 16);
    capture.handle = handle;
    capture.seed = seed;
    capture.player = player;
    alignas(16) uint8_t reply[64] = {};
    reply[0] = 1;
    __try { g_queryReply(&capture, reply); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool ListContract(const Def& d, uint64_t handle, uint64_t player, int seed) {
    return ListContractById(d.id, handle, player, seed);
}

static uint64_t PlayerHandle(uint64_t player) {
    uint64_t handle = 0;
    __try {
        const uint64_t* h = VCall<uint64_t*>(*g_tp.entitySystem, 0x128, &handle, player);
        return h ? *h : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static bool OfflineBrokerInUse() {
    const uintptr_t ms = g_missionSystem ? *g_missionSystem : 0;
    const uintptr_t broker = ms ? Rd<uintptr_t>(ms + 0x80) : 0;
    return broker && Rd<uintptr_t>(Rd<uintptr_t>(broker) + 0x28) == reinterpret_cast<uintptr_t>(&AcceptHook);
}

static void Fill(int count) {
    const uint64_t player = LocalPlayerEntityId();
    const uint64_t handle = player ? PlayerHandle(player) : 0;
    if (!handle) { Log("[contracts] no player handle; contracts not listed"); return; }
    static int order[kMaxDefs];
    int n = 0;
    for (int i = 0; i < g_defCount; ++i) {
        const Def& d = g_defs[i];
        if (!d.listed && Listable(d) && !ContainsNoCase(d.name, "test") && !ContainsNoCase(d.name, "debug")
            && !ContainsNoCase(d.name, "tutorial"))
            order[n++] = i;
    }
    int known = 0;
    for (int i = 0; i < g_defCount; ++i) known += ScriptedOf(g_defs[i].id) != nullptr;
    Log("[contracts] %d of the generator's %d contracts are in contract_scripts.txt%s", known, g_defCount, g_scriptedSwapped ? " (ids matched swapped)" : "");
    for (int i = n - 1; i > 0; --i) { const int j = rand() % (i + 1); const int t = order[i]; order[i] = order[j]; order[j] = t; }
    char path[MAX_PATH];
    if (ModLogSibling(path, MAX_PATH, "list_first.txt")) {
        if (FILE* f = _fsopen(path, "r", _SH_DENYNO)) {
            char want[128];
            int front = 0;
            while (fgets(want, sizeof(want), f)) {
                want[strcspn(want, "\r\n")] = 0;
                for (int k = front; *want && k < n; ++k)
                    if (ContainsNoCase(g_defs[order[k]].name, want)) { const int t = order[front]; order[front++] = order[k]; order[k] = t; }
            }
            fclose(f);
            Log("[contracts] test: %d contracts named in list_first.txt go first", front);
        }
    }
    int listed = 0, failed = 0;
    for (int k = 0; k < n && listed < count; ++k) {
        Def& d = g_defs[order[k]];
        int sameGiver = 0;
        for (int i = 0; i < g_defCount; ++i)
            if (g_defs[i].listed && memcmp(g_defs[i].generator, d.generator, 16) == 0) ++sameGiver;
        if (sameGiver >= 3) continue;
        if (ListContract(d, handle, player, static_cast<int>(GetTickCount() ^ (order[k] * 2654435761u)))) {
            d.listed = true;
            ++listed;
        } else {
            ++failed;
        }
    }
    Log("[contracts] sent %d contracts to mobiGlas (%d faulted, %d candidates); Game.log has \"Failed to generate contract\" for any the game rejected",
        listed, failed, n);
}

struct Accepted { uint8_t mission[16], contract[16], definition[16]; uint8_t* details; int step; DWORD due; uint64_t player; uint32_t seed; bool regenerated; };
constexpr int   kMaxPending = 8;
constexpr DWORD kBuildDelayMs = 600;
static Accepted g_incoming[kMaxPending];
static int      g_incomingCount = 0;
static SRWLOCK  g_incomingLock = SRWLOCK_INIT;
static Accepted g_working[kMaxPending];
static int      g_workingCount = 0;

static bool AutoAccept(const void* returnAddress) {
    DWORD64 base = 0;
    PRUNTIME_FUNCTION rf = FunctionOf(returnAddress, base);
    for (int i = 0; rf && i < g_autoAcceptCount; ++i)
        if (g_autoAccept[i] == rf->BeginAddress) return true;
    return false;
}

static const char* DefName(const uint8_t id[16]) {
    for (int i = 0; i < g_defCount; ++i)
        if (memcmp(g_defs[i].id, id, 16) == 0) return g_defs[i].name;
    return "?";
}

static void NewMissionId(uint8_t id[16]) {
    static volatile LONG counter = 0;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const uint64_t a = static_cast<uint64_t>(t.QuadPart) ^ (static_cast<uint64_t>(InterlockedIncrement(&counter)) * 0x9E3779B97F4A7C15ull);
    const uint64_t b = (a * 0xBF58476D1CE4E5B9ull) ^ __rdtsc() ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32);
    memcpy(id, &a, 8);
    memcpy(id + 8, &b, 8);
}

static void RegisterMission(Accepted& a, uint64_t player) {
    NoteOurMission(a.mission, player, a.details);
    uint8_t* const details = a.details;
    if (!details) { Log("[contracts] no contract details copied; the mission won't show in mobiGlas"); return; }
    memcpy(details + 0x80, a.mission, 16);
    NotePlan(a.mission, DefName(a.definition));
    __try {
        const uint64_t* b = *reinterpret_cast<uint64_t* const*>(details + 0xD0);
        const uint64_t* e = *reinterpret_cast<uint64_t* const*>(details + 0xD8);
        const uintptr_t ob = *reinterpret_cast<const uintptr_t*>(details + 0xB8), oe = *reinterpret_cast<const uintptr_t*>(details + 0xC0);
        Log("[contracts] details: %d objective(s), %d entr%s at +D0h", static_cast<int>((oe - ob) / 272), static_cast<int>((e - b) / 6),
            e - b == 6 ? "y" : "ies");
        for (int i = 0; b && b + 6 <= e && i < 6; b += 6, ++i)
            Log("[contracts]   +D0h[%d]: %llx %llx %llx %llx %llx %llx", i, b[0], b[1], b[2], b[3], b[4], b[5]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    const uintptr_t ms = g_missionSystem ? *g_missionSystem : 0;
    const uintptr_t service = ms ? Rd<uintptr_t>(ms + 0x68) : 0;
    if (service && g_offlineServiceVtbl && Rd<uintptr_t>(service) == g_offlineServiceVtbl) {
        uint8_t tokens[0x18];
        memcpy(tokens, details + 0xB8, 0x18);
        if (!g_activateTokenOrig) memset(details + 0xB8, 0, 0x18);
        uintptr_t future[4] = {};
        VCall<void*>(service, 0x28, static_cast<void*>(future), static_cast<void*>(details), static_cast<uintptr_t>(0), player);
        memcpy(details + 0xB8, tokens, 0x18);
        Log("[contracts] mission registered with the mission service, you as its player");
        return;
    }
    uintptr_t actor = 0, entity = 0;
    const uintptr_t log = g_addMission && GetLocalPlayer(actor, entity) ? EntityComponent(entity, "SCPlayerMissionLog") : 0;
    if (!log) { Log("[contracts] no mission service and no player mission log; the mission won't show in mobiGlas"); return; }
    g_addMission(log, details + 0x80, details, 1, false, false);
    if (g_addPlayer) g_addPlayer(log, details + 0x80, player);
    Log("[contracts] no mission service (+68h = %p): mission added to your mission log only", reinterpret_cast<void*>(service));
}

static void LogProperties(const uint8_t* map) {
    __try {
        uintptr_t node = Rd<uintptr_t>(reinterpret_cast<uintptr_t>(map) + 8);
        const uintptr_t anchor = reinterpret_cast<uintptr_t>(map);
        for (int i = 0; node && node != anchor && i < 64; ++i) {
            const char* key = reinterpret_cast<const char*>(Rd<uintptr_t>(node + 0x20));
            const uint8_t type = Rd<uint8_t>(node + 0x48);
            const uint64_t* v = reinterpret_cast<const uint64_t*>(node + 0x28);
            if (type == 3) Log("[contracts]   property '%s' = \"%s\"", key ? key : "?", reinterpret_cast<const char*>(v[0]) ? reinterpret_cast<const char*>(v[0]) : "");
            else Log("[contracts]   property '%s' (type %u) = %016llx %016llx %016llx %016llx", key ? key : "?", type, v[0], v[1], v[2], v[3]);
            uintptr_t next = Rd<uintptr_t>(node);
            if (next) { while (Rd<uintptr_t>(next + 8)) next = Rd<uintptr_t>(next + 8); node = next; continue; }
            uintptr_t parent = Rd<uintptr_t>(node + 0x10);
            while (parent && parent != anchor && Rd<uintptr_t>(parent) == node) { node = parent; parent = Rd<uintptr_t>(node + 0x10); }
            node = parent;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("[contracts]   (fault reading the properties)"); }
}

static bool CopyOfferProperties(const uint8_t key[16], uint8_t* map, bool byDefinition = false) {
    const uintptr_t ms = g_missionSystem ? *g_missionSystem : 0;
    const uintptr_t broker = ms ? Rd<uintptr_t>(ms + 0x80) : 0;
    if (!broker || !g_copyPropertyMap) return false;
    const uintptr_t b = Rd<uintptr_t>(broker + 0x30), e = Rd<uintptr_t>(broker + 0x38);
    uintptr_t found = 0;
    for (uintptr_t p = b; p && p + 0x188 <= e; p += 0x188)
        if (!memcmp(reinterpret_cast<const void*>(p + (byDefinition ? 0x10 : 0)), key, 16)) {
            found = p;
            if (!byDefinition) break;
        }
    if (!found) return false;
    g_copyPropertyMap(map, reinterpret_cast<const void*>(found + 0x20));
    Log("[contracts] the offer's %llu properties go to the mission build", Rd<unsigned long long>(found + 0x20 + 0x20));
    LogProperties(map);
    return true;
}

static bool BuildMission(const Accepted& a) {
    const uint64_t player = a.player;
    const uintptr_t ms = g_missionSystem ? *g_missionSystem : 0;
    const uintptr_t factory = ms ? Rd<uintptr_t>(ms + 0x78) : 0;
    const uintptr_t owner = g_shardStoreOwner ? *g_shardStoreOwner : 0;
    const uintptr_t store = owner ? Rd<uintptr_t>(owner + g_shardStoreOff) : 0;
    if (!player || !factory || !store || !g_getShardGraph || !g_urnFromEntity || !g_assignUrn || !g_stringInit) {
        Log("[contracts] can't create the mission (player %d, factory %d, shard store %d)", player != 0, factory != 0, store != 0);
        return false;
    }
    if (Rd<uintptr_t>(Rd<uintptr_t>(factory) + 0x10) != reinterpret_cast<uintptr_t>(g_factoryCreate)) {
        Log("[contracts] mission system +78h isn't the mission factory; mission not created");
        return false;
    }
    uintptr_t graph[2] = {};
    const char* shard = "local_shard";
    g_getShardGraph(store, graph, shard);
    if (!graph[0]) { shard = ""; g_getShardGraph(store, graph, shard); }
    if (!graph[0]) { Log("[contracts] no world (shard) graph; mission not created"); return false; }

    alignas(16) uint8_t request[0x100] = {};
    memcpy(request + 0x00, a.mission, 16);
    memcpy(request + 0x10, a.contract, 16);
    memcpy(request + 0x20, a.definition, 16);
    uint8_t* const map = request + 0x30;
    memcpy(map, &map, 8);
    memcpy(map + 8, &map, 8);
    const bool listedHere = CopyOfferProperties(a.contract, map);
    const bool offer = listedHere || (a.regenerated && CopyOfferProperties(a.definition, map, true));
    *reinterpret_cast<int32_t*>(request + 0x60) = static_cast<int32_t>(GetTickCount() ^ (a.mission[0] << 16) ^ a.mission[5]);
    g_stringInit(request + 0x88);
    *reinterpret_cast<uint16_t*>(request + 0x90) = 0x1E11;
    request[0x98] = 5;
    alignas(16) uint8_t urn[0x40] = {};
    g_assignUrn(request + 0x90, g_urnFromEntity(urn, player));

    uintptr_t future[4] = {};
    g_factoryCreate(factory, future, request, graph);
    NoteBuilt(a.mission);
    const uint32_t* m = reinterpret_cast<const uint32_t*>(a.mission);
    Log("[contracts] created mission %08x%08x%08x%08x for '%s' (shard '%s') %s; Game.log has CreateMission errors if the game refused it",
        m[0], m[1], m[2], m[3], DefName(a.definition), shard,
        offer ? "with the offer's locations" : "WITHOUT the offer's properties (the game picks new locations)");
    return true;
}

static void RegisterMissionSafe(Accepted& a) {
    __try { RegisterMission(a, a.player); } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[contracts] fault while registering the mission for '%s'", DefName(a.definition));
    }
}

static void BuildMissionSafe(const Accepted& a) {
    __try { BuildMission(a); } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[contracts] fault while creating the mission for '%s'", DefName(a.definition));
    }
}

static void* __fastcall AcceptHook(uintptr_t broker, void* out, const uint8_t* request) {
    if (AutoAccept(_ReturnAddress()) || !g_factoryCreate || !g_resolve || !g_copyDetails) return g_acceptStub(broker, out, request);
    Accepted a{};
    const uint8_t* listed = nullptr;
    __try {
        listed = *reinterpret_cast<const uint8_t* const*>(request + 0x30);
        if (!listed) return g_acceptStub(broker, out, request);
        memcpy(a.contract, request, 16);
        memcpy(a.definition, listed + 0xF0, 16);
        a.seed = *reinterpret_cast<const uint32_t*>(listed);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return g_acceptStub(broker, out, request); }
    a.player = EntityIdOfHandle(request + 0x10);
    if (!a.player) a.player = LocalPlayerEntityId();
    NewMissionId(a.mission);
    a.details = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 0x140));
    __try {
        if (a.details) g_copyDetails(a.details, listed);
    } __except (EXCEPTION_EXECUTE_HANDLER) { a.details = nullptr; }
    Log("[contracts] accept for '%s' by player %llu (seed %u) on thread %lu (mod thread %lu), details %s", DefName(a.definition),
        static_cast<unsigned long long>(a.player), a.seed, GetCurrentThreadId(), g_mainThread, a.details ? "copied" : "NOT copied");
    bool started = false;
    AcquireSRWLockExclusive(&g_incomingLock);
    if (g_incomingCount < kMaxPending) { g_incoming[g_incomingCount++] = a; started = true; }
    ReleaseSRWLockExclusive(&g_incomingLock);
    if (!started) return g_acceptStub(broker, out, request);
    alignas(16) uint8_t result[0x60] = {};
    result[0] = 1;
    memcpy(result + 8, a.mission, 16);
    return g_resolve(out, result);
}

constexpr int   kAutoContracts = 40;
constexpr DWORD kFillDelayMs   = 15000;

static void FillOnce() {
    int n = 0;
    __try { n = ReadDefinitions(); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("[contracts] fault reading contract definitions"); }
    g_defCount = n;
    if (!n) return;
    if (!OfflineBrokerInUse()) {
        Log("[contracts] the game is using the online contract broker (patch 10 missing?); contracts not listed");
        return;
    }
    ReadContractScripts();
    Fill(kAutoContracts);
}

static void ProcessAccepted() {
    AcquireSRWLockExclusive(&g_incomingLock);
    for (int i = 0; i < g_incomingCount && g_workingCount < kMaxPending; ++i) g_working[g_workingCount++] = g_incoming[i];
    g_incomingCount = 0;
    ReleaseSRWLockExclusive(&g_incomingLock);
    const DWORD now = GetTickCount();
    for (int i = 0; i < g_workingCount; ) {
        Accepted& a = g_working[i];
        if (a.step == 0) {
            RegisterMissionSafe(a);
            a.step = 1;
            a.due = now + kBuildDelayMs;
        } else if (static_cast<LONG>(now - a.due) >= 0) {
            BuildMissionSafe(a);
            g_working[i] = g_working[--g_workingCount];
            continue;
        }
        ++i;
    }
}

void ProcessContracts() {
    g_mainThread = GetCurrentThreadId();
    if (!g_queryReply || !g_missionSystem || !g_tp.ok) return;
    static bool  filled = false;
    static DWORD liveSince = 0;
    if (!filled) {
        uintptr_t actor, entity;
        bool live = false;
        __try { live = GetLocalPlayer(actor, entity); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        const DWORD now = GetTickCount();
        if (!live) liveSince = 0;
        else if (!liveSince) liveSince = now;
        else if (now - liveSince >= kFillDelayMs) {
            filled = true;
            FillOnce();
            {
                __try { RestoreWallet(); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("[contracts] fault while restoring the wallet"); }
                // The payout rows ride on the same handle; read them once the wallet has opened it.
                __try { LoadRewardRows(); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("[contracts] fault while reading the payout rows"); }
            }
        }
    } else {
        static DWORD saved = 0;
        if (GetTickCount() - saved > 5000) {
            saved = GetTickCount();
            __try { SaveWallet(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    WidenMissionStreamRadius();
    // v6: the engine prints each contract's warehouse orders in its own Game.log right after accept
    // ("MissionWarehouseOrder ... Count: 7"). Reading them here, every couple of seconds, keeps the
    // order table warm for a contract whose accept happened before the module was up.
    __try { OrderLogScan(); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("[contracts] fault while reading the engine's orders"); }
    JoinMissionEntities();
    EndScriptedContracts();
    AbandonContracts();
    StartWaitingModules();
    // v7: HaulCargo has no mission module offline. Take it over from the engine's own log before
    // the 8 s detach timer can close the plan; the engine's objectives were never ours to create.
    __try { StartHaulTakeoverFromLog(); } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] contracts: fault while taking a hauling contract over from the game log");
    }
    StartDetachedContracts(GetTickCount());
    UpdateRunningSafe(GetTickCount());
    // The trespass lease follows the number of contracts still in the mission log -- every kind,
    // including the ones that run entirely on CIG's side. Cheap (a mission-log lookup per row).
    __try { TrespassExemptTick(ContractsLiveCount()); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ProcessAccepted();
}

bool ContractsReady() { return g_queryReply && g_missionSystem; }

static long long WalletBalance() {
    __try {
        const uintptr_t wallet = PlayerWallet();
        return wallet ? static_cast<long long>(Rd<int64_t>(wallet + kWalletUec)) : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

ContractsStatus ReadContractsStatus() {
    ContractsStatus s;
    s.known = g_defCount;
    for (int i = 0; i < g_defCount; ++i) s.listed += g_defs[i].listed;
    s.running = g_runningCount;
    s.starting = g_workingCount;
    s.wallet = WalletBalance();
    return s;
}

// A contract we accepted is still alive when its row is still in the player's mission log. That is
// the only test that covers every kind of contract equally: Courier and scripted missions never get
// a Running (they run CIG's own way) yet they still keep the player standing in restricted areas.
int ContractsLiveCount() {
    if (!g_findEntry && !g_findEntryAny) return 0;
    uintptr_t actor = 0, player = 0;
    if (!GetLocalPlayer(actor, player)) return 0;
    const uintptr_t log = EntityComponent(player, "SCPlayerMissionLog");
    if (!log) return 0;
    static const uint8_t none[16] = {};
    int live = 0;
    AcquireSRWLockShared(&g_joinLock);
    for (int i = 0; i < kMaxOurs; ++i) {
        if (!memcmp(g_ours[i], none, 16)) continue;
        // LogEntry prefers find_entry_any (any player's row), so a contract accepted "for" another
        // player still counts.
        __try { if (LogEntry(log, g_ours[i])) ++live; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    ReleaseSRWLockShared(&g_joinLock);
    // Everything we hold (a courier, a scripted mission) is in g_ours, but the list is bounded; a
    // bigger figure only makes the lease safer, and this is what the log line reports.
    return live;
}
