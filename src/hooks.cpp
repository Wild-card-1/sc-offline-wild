#include "hooks.h"
#include "hangar_manager.h"
#include "inventory_filter_dispatch.h"
#ifndef SCO_ASOP_HOST_COMPOSITION
#include "fleet.h"
#endif
#include "patches.h"
#include "teleport.h"
#include "sco/hook.h"
#include "sco/signatures.h"
#include "sco/game/asop.h"
#include "sco/game/offline.h"
#include <initializer_list>
#include <nmmintrin.h>
#include <share.h>
#include <io.h>          // rt1 P1 (roundtest1): _get_osfhandle for the one-shot registry dump

bool            g_hooksInstalled = false;

// Every detour goes through sco-core's one patcher (sco/hook.h): caves near the target, the relay
// and trampoline, and a registry that refuses a second detour on one function.
static bool Detour(uint8_t* target, size_t stolen, void* detour, void** original, DWORD& err) {
    const sco::hook::Error e = sco::hook::InstallDetour(target, stolen, detour, original);
    if (e == sco::hook::Error::None) return true;
    err = e == sco::hook::Error::Protect ? sco::hook::LastOsError() : 0;
    Log("[!] detour at 0x%p: %s", static_cast<void*>(target), sco::hook::ErrorName(e));
    return false;
}

using ValidateFilterFn     = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using ValidateProjectionFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
static ValidateFilterFn     g_origValidateFilter     = nullptr;
static ValidateProjectionFn g_origValidateProjection = nullptr;

static const char* ArenaString(uintptr_t tagged) {
    const uintptr_t s = tagged & ~uintptr_t(3);
    if (!s) return "";
    return *reinterpret_cast<const size_t*>(s + 24) > 15 ? *reinterpret_cast<const char* const*>(s)
                                                          : reinterpret_cast<const char*>(s);
}

static void DescribeFilter(uintptr_t filter, char* out, size_t n) {
    __try {
        const int type = *reinterpret_cast<const int*>(filter + 28);
        const uintptr_t payload = *reinterpret_cast<const uintptr_t*>(filter + 16);
        if (type == 3 && payload) {
            const int count = Rd<int>(payload + 24);
            const uintptr_t rep = Rd<uintptr_t>(payload + 32);
            char kinds[64] = "";
            size_t k = 0;
            for (int i = 0; i < count && i < 8 && rep; ++i)
                k += snprintf(kinds + k, sizeof(kinds) - k, "%s%d", i ? "," : "", Rd<int>(Rd<uintptr_t>(rep + 8 + 8 * i) + 28));
            snprintf(out, n, "type=3 property='%.80s' op=%d values=%d kinds=[%s]",
                     ArenaString(Rd<uintptr_t>(payload + 40)), Rd<int>(payload + 48), count, kinds);
        }
        else if (type == 5 && payload)
            snprintf(out, n, "type=5 property='%.80s' bit=%d", ArenaString(*reinterpret_cast<const uintptr_t*>(payload + 16)),
                     *reinterpret_cast<const int*>(payload + 24));
        else if (type == 2 && payload)
            snprintf(out, n, "type=2 value='%.80s' kind=%d", ArenaString(*reinterpret_cast<const uintptr_t*>(payload + 16)),
                     *reinterpret_cast<const int*>(payload + 36));
        else
            snprintf(out, n, "type=%d payload=0x%llx", type, static_cast<unsigned long long>(payload));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        snprintf(out, n, "<unreadable filter 0x%llx>", static_cast<unsigned long long>(filter));
    }
}

static uint32_t Crc32c(const char* s) {
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; ++s) c = _mm_crc32_u8(c, static_cast<uint8_t>(*s));
    return ~c;
}

static bool PropertyRegistered(uintptr_t self, uint32_t key) {
    const uintptr_t head = Rd<uintptr_t>(self + 0x440);
    int guard = 0;
    for (uintptr_t node = Rd<uintptr_t>(head); node && node != head && guard < 4000; node = Rd<uintptr_t>(node), ++guard)
        if (Rd<uint32_t>(node + 16) == key) return true;
    return false;
}

static const char* UnregisteredFilterProperty(uintptr_t self, uintptr_t filter) {
    __try {
        const int type = Rd<int>(filter + 28);
        const uintptr_t payload = Rd<uintptr_t>(filter + 16);
        if (!payload || (type != 3 && type != 5)) return nullptr;
        const char* name = ArenaString(Rd<uintptr_t>(payload + (type == 3 ? 40 : 16)));
        if (!name[0] || PropertyRegistered(self, Crc32c(name))) return nullptr;
        return name;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// ---- rt1 (roundtest1) P1: one-shot, read-only property registry dump -----------------------
// Test-only diagnostics beside mod.log (data/inv_registry.txt). Keys are CRC32C values, so
// names cannot be recovered from the table; names are captured from filters that reach us.
// No engine state is written; any fault is contained and never changes the filter result.
static void WriteRegistryNodes(FILE* f, uintptr_t self) {
    __try {
        const uintptr_t head = Rd<uintptr_t>(self + 0x440);
        int guard = 0;
        for (uintptr_t node = Rd<uintptr_t>(head); node && node != head && guard < 4000;
             node = Rd<uintptr_t>(node), ++guard) {
            const uintptr_t col = Rd<uintptr_t>(node + 24);
            const int kind = col ? Rd<int>(col + 20) : -1;
            fprintf(f, "0x%016llx  <crc32c-key>  0x%016llx  %d\n",
                    static_cast<unsigned long long>(Rd<uint32_t>(node + 16)),
                    static_cast<unsigned long long>(col), kind);
        }
        fprintf(f, "# nodes walked: %d\n", guard);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fprintf(f, "# registry walk faulted; partial dump only\n");
    }
}

static void DumpRegistryOnce(uintptr_t self, const char* prop, uint64_t engineResult) {
    static volatile LONG dumped = 0;
    static volatile LONG lines = 0;
    if (dumped && !prop) return;
    char path[MAX_PATH];
    if (!ModLogSibling(path, sizeof(path), "inv_registry.txt")) return;
    FILE* f = _fsopen(path, "a", _SH_DENYNO);
    if (!f) { Log("[inv][rt1] registry dump open failed for '%s'", path); return; }
    if (InterlockedCompareExchange(&dumped, 1, 0) == 0) {
        SYSTEMTIME t; GetLocalTime(&t);
        fprintf(f, "# rt1 (roundtest1) P1 property registry dump %02u:%02u:%02u.%03u\n",
                t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        fprintf(f, "# key(hex = ~crc32c(name))  name  column_ptr  kind  (name not recoverable from key)\n");
        WriteRegistryNodes(f, self);
    }
    if (prop && InterlockedIncrement(&lines) <= 80)
        fprintf(f, "filter name='%.80s' registered=0 engine_result=%llu hook_result=4 (rt1 P0 reverted)\n",
                prop, static_cast<unsigned long long>(engineResult));
    const HANDLE os = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f)));
    if (os != INVALID_HANDLE_VALUE) FlushFileBuffers(os);
    fclose(f);
}

static uint64_t __fastcall Hook_ValidateFilter(uintptr_t self, uintptr_t parent, uintptr_t state, uintptr_t filter,
                                               uintptr_t a5, uintptr_t a6, uintptr_t a7, uintptr_t a8) {
    return sc_offline::inventory_filter::Dispatch(g_origValidateFilter,
        [](uint64_t r, uintptr_t self, uintptr_t parent, uintptr_t filter) -> uint64_t {
        const char* prop = (r == 1 && parent != 0) ? UnregisteredFilterProperty(self, filter) : nullptr;
        DumpRegistryOnce(self, prop, r);   // rt1 P1: test-only, read-only, capped
        if (prop) {
            // rt1 (roundtest1) P0 REVERTED after live test: returning the engine's 1 for an
            // unregistered property made the top-level validator return 1, and the query was
            // rejected with "Query is not valid". Restore the original 4 sentinel, which the
            // inventory query path accepts as a dropped filter branch (empty result, not an error).
            static volatile LONG reported = 0;
            if (InterlockedIncrement(&reported) <= 20)
                Log("[inv] dropping filter on property '%.80s' (not indexed offline)", prop);
            return 4;
        }
        char desc[256];
        DescribeFilter(filter, desc, sizeof(desc));
        Log("[inv] filter post (result %llu, parent 0x%llx): %s", static_cast<unsigned long long>(r),
            static_cast<unsigned long long>(parent), desc);
        return r;
    }, self, parent, state, filter, a5, a6, a7, a8);
}

static uint64_t __fastcall Hook_ValidateProjection(uintptr_t self, uintptr_t state, uintptr_t projection, uintptr_t a4) {
    const uint64_t r = g_origValidateProjection(self, state, projection, a4);
    if (r != 0) Log("[inv] projection REJECTED (result %llu, projection 0x%llx)", static_cast<unsigned long long>(r),
                    static_cast<unsigned long long>(projection));
    return r;
}

// ---- P3-2b (rt1): read-only probes on the OFFLINE AddCreateInventories chain ---------------
// IDA 4.10.201.48085 static facts (this replaces the P3-1 probe at 0xDEA560, which was never
// called offline):
//   sub_140EB8960 / RVA 0xEB8960: byte-identical twin of sub_140DEA560 (AddCreateInventories),
//       char __fastcall(this, configRange{begin,end}, char a3, __int64 a4, char a5).
//       Its ONLY code caller is sub_140F124E0 with a3=1.
//   sub_140F124E0 / RVA 0xF124E0: _BOOL8 __fastcall(a1,a2,a3,_QWORD** a4,__int64*** a5,_QWORD* a6),
//       builds configRange from **a4's vtable slot +264, then calls the twin (a3=1).
//   sub_140F3BDA0 / RVA 0xF3BDA0: __int64 __fastcall(this, int** batch, uchar a3), named
//       "COfflineEntityGraphDatabase::SubmitEntityCreationBatch" in the binary; its tail calls
//       sub_140F30230(this, &requestRange, a3).
// Every probe only reads state and forwards the original call unchanged. A prologue mismatch
// disables that single probe (never a partial install).
using AddCreateInventoriesFn = char(__fastcall*)(uintptr_t, uintptr_t*, char, uint64_t, char);
static AddCreateInventoriesFn g_origAddCreateInventoriesTwin = nullptr;

using SubmitBatchCallerFn = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static SubmitBatchCallerFn g_origSubmitBatchCaller = nullptr;

using SubmitEntityBatchFn = uint64_t(__fastcall*)(uint64_t, uint64_t*, uint8_t);
static SubmitEntityBatchFn g_origSubmitEntityBatch = nullptr;

static const char* InventoryTypeName(int type) {
    static const char* const kNames[] = { "Container", "Debug", "Entitlement", "Location",
        "PlayerInventory", "PlayerEscrowInventory", "Prison", "PersonalEntityInventory",
        "Hangar", "Mission", "ClientOnly", "Undefined" };
    return (type >= 0 && type < 12) ? kNames[type] : "UNDEFINED";
}

// Read the whole config range at the AddCreateInventories entry (same read-only style as P3-1).
static void ProbeTwinConfigs(uintptr_t* range, int a3) {
    __try {
        const uintptr_t begin = range[0];
        const uintptr_t end = range[1];
        if (!begin || end < begin || end - begin > 48 * 64) return;
        const int count = static_cast<int>((end - begin) / 48);
        static volatile LONG calls = 0;
        static volatile LONG lines = 0;
        const LONG callNo = InterlockedIncrement(&calls);
        if (callNo <= 8)
            Log("[inv][P3-2b] AddCreateInventories call=%ld a3=%d configs=%d begin=0x%llx end=0x%llx",
                static_cast<long>(callNo), a3, count, static_cast<unsigned long long>(begin),
                static_cast<unsigned long long>(end));
        for (int i = 0; i < count; ++i) {
            const uintptr_t cfg = begin + 48 * i;
            const int type = Rd<int>(cfg + 8);
            // P3-2b round 2: print EVERY config (not just 3/4/7) while the run is small,
            // so cfg[1]'s raw type is visible in the same round as the XML item probe.
            if (count > 8 && type != 3 && type != 4 && type != 7) continue;
            if (InterlockedIncrement(&lines) > 24) continue;
            const uint64_t q0  = Rd<uint64_t>(cfg + 0);
            const uint64_t q16 = Rd<uint64_t>(cfg + 16);
            const uint64_t q24 = Rd<uint64_t>(cfg + 24);
            // IsValidOwner (sub_1406792A0): type 3/4 use +0, type 7 uses +16; both need +24 != 0.
            const int ownerEq = (q24 != 0 && (type == 7 ? q16 == q24 : q0 == q24)) ? 1 : 0;
            Log("[inv][P3-2b]   cfg[%d] type=%d(%s) +0=0x%llx +16=0x%llx +24=0x%llx ownerEq=%d",
                i, type, InventoryTypeName(type), static_cast<unsigned long long>(q0),
                static_cast<unsigned long long>(q16), static_cast<unsigned long long>(q24), ownerEq);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static volatile LONG faults = 0;
        if (InterlockedIncrement(&faults) <= 4)
            Log("[inv][P3-2b] config read faulted; probe skipped");
    }
}

static char __fastcall Hook_AddCreateInventoriesTwin(uintptr_t self, uintptr_t* range, char a3, uint64_t a4, char a5) {
    ProbeTwinConfigs(range, static_cast<int>(static_cast<signed char>(a3)));
    return g_origAddCreateInventoriesTwin(self, range, a3, a4, a5);
}

// sub_140F124E0: log entry + its a3 (the caller passes a3=1 into the twin's a3).
static uint64_t __fastcall Hook_SubmitBatchCaller(uint64_t a1, uint64_t a2, uint64_t a3,
                                                   uint64_t a4, uint64_t a5, uint64_t a6) {
    static volatile LONG calls = 0;
    const LONG callNo = InterlockedIncrement(&calls);
    if (callNo <= 8)
        Log("[inv][P3-2b] caller F124E0 call=%ld a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx",
            static_cast<long>(callNo), static_cast<unsigned long long>(a1),
            static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
            static_cast<unsigned long long>(a4));
    return g_origSubmitBatchCaller(a1, a2, a3, a4, a5, a6);
}

// sub_140F3BDA0: the offline batch-submit entry itself. a2 is int** (batch request + refcount).
static uint64_t __fastcall Hook_SubmitEntityBatch(uint64_t a1, uint64_t* a2, uint8_t a3) {
    static volatile LONG calls = 0;
    const LONG callNo = InterlockedIncrement(&calls);
    if (callNo <= 8) {
        __try {
            const uint64_t req = a2 ? a2[0] : 0;
            const uint64_t refs = a2 ? a2[1] : 0;
            Log("[inv][P3-2b] SubmitEntityCreationBatch call=%ld a1=0x%llx a2=0x%llx req=0x%llx refs=0x%llx a3=%d",
                static_cast<long>(callNo), static_cast<unsigned long long>(a1),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(a2)),
                static_cast<unsigned long long>(req), static_cast<unsigned long long>(refs),
                static_cast<int>(a3));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[inv][P3-2b] SubmitEntityCreationBatch batch read faulted");
        }
    }
    return g_origSubmitEntityBatch(a1, a2, a3);
}

void InstallOfflineInventoryProbe() {
    static bool installed = false;
    if (installed) return;
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] P3-2b probe: no game image base"); return; }

    struct Site {
        const char* name;
        size_t rva;
        const uint8_t* prologue;
        size_t prologueLen;
        void* detour;
        void** original;
    };
    static const uint8_t kTwin[] = { 0x44, 0x88, 0x44, 0x24, 0x18, 0x48, 0x89, 0x4C, 0x24, 0x08 };
    static const uint8_t kCaller[] = { 0x4C, 0x89, 0x4C, 0x24, 0x20, 0x4C, 0x89, 0x44, 0x24, 0x18,
                                       0x48, 0x89, 0x54, 0x24, 0x10 };
    static const uint8_t kSubmit[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10,
                                       0x48, 0x89, 0x7C, 0x24, 0x18 };
    const Site sites[] = {
        { "AddCreateInventories(0xEB8960)", 0xEB8960, kTwin,   sizeof(kTwin),
          reinterpret_cast<void*>(&Hook_AddCreateInventoriesTwin), reinterpret_cast<void**>(&g_origAddCreateInventoriesTwin) },
        { "caller(0xF124E0)",                0xF124E0, kCaller, sizeof(kCaller),
          reinterpret_cast<void*>(&Hook_SubmitBatchCaller),     reinterpret_cast<void**>(&g_origSubmitBatchCaller) },
        { "SubmitEntityCreationBatch(0xF3BDA0)", 0xF3BDA0, kSubmit, sizeof(kSubmit),
          reinterpret_cast<void*>(&Hook_SubmitEntityBatch),     reinterpret_cast<void**>(&g_origSubmitEntityBatch) },
    };
    for (const Site& s : sites) {
        uint8_t* target = base + s.rva;
        if (memcmp(target, s.prologue, s.prologueLen) != 0) {
            Log("[!] P3-2b %s: prologue mismatch at 0x%p - not installed", s.name, static_cast<void*>(target));
            continue;
        }
        if (!HookFunction(target, s.prologueLen, s.detour, s.original)) {
            Log("[!] P3-2b %s: detour install failed at 0x%p", s.name, static_cast<void*>(target));
            continue;
        }
        Log("[+] P3-2b %s probe installed at 0x%p (RVA 0x%X)", s.name, static_cast<void*>(target),
            static_cast<unsigned int>(s.rva));
    }
    installed = true;
}

#ifndef SCO_ASOP_HOST_COMPOSITION
using InstanceGroupQueryFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t*);
static InstanceGroupQueryFn g_origInstanceGroupQuery = nullptr;
static uintptr_t*           g_servicesManager = nullptr;

// elevator.instance_group_query checks the services manager load (+0x5B) and its hub call (+0x99).
static bool PrepareInstanceGroupQuery(uint8_t*) {
    g_servicesManager = reinterpret_cast<uintptr_t*>(sco::Sig("elevator.services_manager"));
    return true;
}

static void __fastcall Hook_InstanceGroupQuery(uintptr_t self, uintptr_t key, uintptr_t* out) {
    uintptr_t hub = 0;
    __try {
        const uintptr_t mgr = *g_servicesManager;
        if (mgr) hub = reinterpret_cast<uintptr_t(__fastcall*)(uintptr_t)>(Rd<uintptr_t>(Rd<uintptr_t>(mgr) + sco::game::offline::kServicesHubSlot))(mgr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        hub = 0;
    }
    if (hub) { g_origInstanceGroupQuery(self, key, out); return; }
    out[1] = out[0];
    static volatile LONG reported = 0;
    if (InterlockedIncrement(&reported) <= 5)
        Log("[fix] hangar instance-group lookup skipped: server services hub unavailable offline (prevented crash)");
}

using EntitlementsResultFn = void(__fastcall*)(uintptr_t, uintptr_t);
using RetrieveVehicleFn    = void(__fastcall*)(uintptr_t, uintptr_t);
static EntitlementsResultFn g_origEntitlementsResult = nullptr;
static RetrieveVehicleFn    g_origRetrieveVehicle = nullptr;
static void __fastcall Hook_EntitlementsResult(uintptr_t self, uintptr_t result);
static void __fastcall Hook_RetrieveVehicle(uintptr_t asop, uintptr_t slot);
static bool PrepareRetrieveVehicle(uint8_t* target);

#else
using StrCtorFn = void*(__fastcall*)(void*, const char*);
using StrDtorFn = void(__fastcall*)(void*);
static StrCtorFn g_strCtor = nullptr;
static StrDtorFn g_strDtor = nullptr;
bool MakeCryString(void* out, const char* text) {
    if (!g_strCtor) return false;
    g_strCtor(out, text); return true;
}
void FreeCryString(void* value) { if (g_strDtor) g_strDtor(value); }
#endif

// Each target is a sco-core signature row (sco/game/offline.h; the retrieve hook's is the ASOP row
// asop.fleet_retrieve); a hook is installed only when its capability is ready.
struct HookSpec {
    const char*   name;
    const char*   row;
    const char*   cap;
    size_t      stolen;
    void*       detour;
    void**      original;
    bool      (*prepare)(uint8_t* target);
};

static const HookSpec kHooks[] = {
    { "inventory filter validator", "inventory.validate_filter", "inventory.filter_validator",
      5, reinterpret_cast<void*>(&Hook_ValidateFilter), reinterpret_cast<void**>(&g_origValidateFilter), nullptr },
    { "inventory projection validator", "inventory.validate_projection", "inventory.projection_validator",
      5, reinterpret_cast<void*>(&Hook_ValidateProjection), reinterpret_cast<void**>(&g_origValidateProjection), nullptr },
#ifndef SCO_ASOP_HOST_COMPOSITION
    { "hangar elevator crash guard", "elevator.instance_group_query", "elevator.crash_guard",
      5, reinterpret_cast<void*>(&Hook_InstanceGroupQuery), reinterpret_cast<void**>(&g_origInstanceGroupQuery),
      &PrepareInstanceGroupQuery },
    { "fleet manager ship list (offline)", "fleet.entitlements_result", "fleet.ship_list",
      5, reinterpret_cast<void*>(&Hook_EntitlementsResult), reinterpret_cast<void**>(&g_origEntitlementsResult),
      nullptr },
    { "fleet manager retrieve -> spaceport ATC", "asop.fleet_retrieve", "fleet.retrieve_atc",
      5, reinterpret_cast<void*>(&Hook_RetrieveVehicle), reinterpret_cast<void**>(&g_origRetrieveVehicle),
      &PrepareRetrieveVehicle },
#endif
};
static PatchStatus g_hookStatus[sizeof(kHooks) / sizeof(kHooks[0])];

void InstallHooks() {
#ifdef SCO_ASOP_HOST_COMPOSITION
    // Retained legacy contracts/missions use string constructors, NOT fleet hooks.
    g_strCtor = reinterpret_cast<StrCtorFn>(sco::Sig("fleet.string_ctor"));
    g_strDtor = reinterpret_cast<StrDtorFn>(sco::Sig("fleet.string_dtor"));
#endif
    for (size_t i = 0; i < sizeof(kHooks) / sizeof(kHooks[0]); ++i) {
        const HookSpec& h = kHooks[i];
        PatchStatus& st = g_hookStatus[i];
        st.expected = 1;
        if (!OfflineCapReady(h.cap)) { st.result = PatchResult::NotFound; continue; }
        uint8_t* target = sco::Sig(h.row);
        st.sites = 1;
        if (h.prepare && !h.prepare(target)) { st.result = PatchResult::NotFound; continue; }
        if (!Detour(target, h.stolen, h.detour, h.original, st.err)) { st.result = PatchResult::ProtectFailed; continue; }
        st.result = PatchResult::Applied;
        st.at = target;
        g_hooksInstalled = true;
    }
}

void LogHooks() {
    for (size_t i = 0; i < sizeof(kHooks) / sizeof(kHooks[0]); ++i)
        LogOfflinePatch(kHooks[i].name, g_hookStatus[i], kHooks[i].cap);
}

bool HookFunction(uint8_t* target, size_t stolen, void* detour, void** original) {
    DWORD err = 0;
    if (!target || !Detour(target, stolen, detour, original, err)) return false;
    g_hooksInstalled = true;
    return true;
}

// Memory near .text (within rel32 reach of the code that points at it), from sco-core's caves.
uint8_t* NearData(size_t n) {
    return g_text.base ? sco::hook::AllocateNear(g_text.base, n) : nullptr;
}

#ifndef SCO_ASOP_HOST_COMPOSITION
constexpr size_t   kEntitlementSize = 0x150;
// The fleet ships' entitlement URN: urn:sc:platform:entitlement:uuid:<id>. CSCURN bytes +0x00
// namespace (6 platform; 0x11 = none), +0x01 type (0x16 entitlement; 0x1E = none), +0x08 kind
// (3 uuid; 5 = none), +0x20 the id's variant (2 = a 16-byte id at +0x10). The game reads a URN with
// any "none" byte as unset (0x441F50 on 4.10.196), and the terminal then offers no Deliver, Retrieve
// or Claim on the row; 0x1E11 / kind 5, used before, is exactly the list builder's unset URN.
constexpr uint16_t kUrnType = 0x1606;
constexpr uint8_t  kUrnKindUuid = 3;
constexpr uint8_t  kUrnIdGuid = 2;
constexpr uint64_t kShipUrnMarker = 0x53434F4600000000ull;
constexpr size_t   kSlotUrn = 0x1698;
constexpr size_t   kAsopAtcId = sco::game::asop::kKioskAtc;   // 0x9F8, pinned by asop.fleet_retrieve +0xC7

struct FleetShip { char name[64]; uint64_t guid[2]; };
// Same bound as the spawn menu (spawner.cpp kMaxMenuShips): ships.txt holds 1102 entries, and the
// old 1024 here dropped the last 78 from the fleet manager without saying so.
constexpr int kMaxFleetShips = 2048;

static FleetShip* g_ships = nullptr;
static int        g_shipCount = 0;
static uint8_t*   g_fakeEntitlements = nullptr;
static SRWLOCK    g_shipsLock = SRWLOCK_INIT;
static bool       g_shipsBuilt = false;

// History slots never move or get reused. Fleet records retain these IDs, not row positions.
constexpr int kMaxFleetHistory = 8192;
static FleetShip g_shipHistory[kMaxFleetHistory];
static int g_shipHistoryCount = 0;
static bool g_shipIssued[kMaxFleetHistory] = {};

static int RememberFleetShip(const FleetShip& ship) {
    for (int id = 0; id < g_shipHistoryCount; ++id)
        if (_stricmp(g_shipHistory[id].name, ship.name) == 0) return id;
    if (g_shipHistoryCount == kMaxFleetHistory) return -1;
    const int id = g_shipHistoryCount++;
    g_shipHistory[id] = ship;
    return id;
}

// Called with g_shipsLock held. Historical names remain valid even when not issued.
static int IssuedFleetShip(uint64_t q) {
    if ((q & 0xFFFFFFFF00000000ull) != kShipUrnMarker) return -1;
    const uint32_t id = static_cast<uint32_t>(q);
    return id < static_cast<uint32_t>(g_shipHistoryCount) && g_shipIssued[id]
        ? static_cast<int>(id) : -1;
}

using StrCtorFn          = void*(__fastcall*)(void* out, const char* s);
using StrDtorFn          = void(__fastcall*)(void* s);
using GetATCCompFn       = uint64_t*(__fastcall*)(uint64_t* out, uint64_t entityId);
using RequestTakingOffFn = void(__fastcall*)(uintptr_t atc, uint64_t player, void* location, uint64_t vehicle,
                                             bool spawnVehicle, void* archetype, void* padFilter);
static StrCtorFn          g_strCtor = nullptr;

bool MakeCryString(void* out, const char* s) {
    if (!g_strCtor) return false;
    g_strCtor(out, s);
    return true;
}
static StrDtorFn          g_strDtor = nullptr;

void FreeCryString(void* s) {
    if (g_strDtor) g_strDtor(s);
}
static GetATCCompFn       g_getATCComp = nullptr;
static RequestTakingOffFn g_requestTakingOff = nullptr;

// fleet.retrieve_atc: asop.fleet_retrieve checks the kiosk ATC id load (+0xC7) and the
// GetATCComponent call (+0xDD, atc.get_component); fleet.takeoff_command the g_ATC_requestTakeOff
// command whose calls give the CryString ctor / dtor and RequestTakingOff.
static bool PrepareRetrieveVehicle(uint8_t*) {
    g_getATCComp       = reinterpret_cast<GetATCCompFn>(sco::Sig("atc.get_component"));
    g_strCtor          = reinterpret_cast<StrCtorFn>(sco::Sig("fleet.string_ctor"));
    g_strDtor          = reinterpret_cast<StrDtorFn>(sco::Sig("fleet.string_dtor"));
    g_requestTakingOff = reinterpret_cast<RequestTakingOffFn>(sco::Sig("fleet.request_taking_off"));
    return true;
}

static uint64_t LocalPlayerId() {
    const uintptr_t mgr = *g_tp.clientMgr;
    const uintptr_t sub = mgr ? Rd<uintptr_t>(mgr + 0xE0) : 0;
    const uintptr_t info = sub ? VCall<uintptr_t>(sub, 0x2E0) : 0;
    return info ? Rd<uint64_t>(info + 8) : 0;
}

static void FindClassGuids(uintptr_t registry, const uintptr_t* classes) {
    const uintptr_t head = Rd<uintptr_t>(registry + 0x48);
    uintptr_t stack[256];
    int sp = 0;
    const uintptr_t root = Rd<uintptr_t>(head + 0x08);
    if (root && !Rd<uint8_t>(root + 0x19)) stack[sp++] = root;
    while (sp) {
        const uintptr_t n = stack[--sp];
        const uintptr_t cls = Rd<uintptr_t>(n + 0x30);
        for (int i = 0; i < g_shipCount; ++i)
            if (classes[i] == cls) { g_ships[i].guid[0] = Rd<uint64_t>(n + 0x20); g_ships[i].guid[1] = Rd<uint64_t>(n + 0x28); }
        for (size_t off : { size_t(0x00), size_t(0x10) }) {
            const uintptr_t c = Rd<uintptr_t>(n + off);
            if (c && !Rd<uint8_t>(c + 0x19) && sp < 256) stack[sp++] = c;
        }
    }
}

// A ship spawned from an AI variant class brings its pilot along in the same creation batch (the
// pilot's entity id is the ship's id + 2), and that NPC holds the seat and keeps the ship locked to
// the player, so the ship can never be entered. Those classes exist for the AI only and are no use
// at a terminal: they stay out of the fleet manager. _AI_ already covers _PU_AI_, but the marker is
// spelled out on its own because that is the one the terminals used to show (RSI_Salvation_PU_AI_CRIM).
static bool NonPlayerShipClass(const char* name) {
    static const char* const kMarkers[] = { "_PU_AI_", "_AI_", "_Unmanned", "_Template" };
    for (const char* marker : kMarkers)
        if (strstr(name, marker)) return true;
    // VNCL_Mauler_AI ends without the trailing underscore. A bare "AI" search would be wrong: it
    // would also catch the Mirai manufacturer code (MRAI_Guardian, MRAI_Pulse), which are player
    // ships, so only the suffix counts.
    const size_t n = strlen(name);
    return n > 3 && strcmp(name + n - 3, "_AI") == 0;
}

static int BuildFleetShips() {
    char path[MAX_PATH];
    if (!ShipsFilePath(path, sizeof(path)) || !g_tp.entitySystem || !*g_tp.entitySystem) return 0;
    FILE* f = _fsopen(path, "r", _SH_DENYNO);
    if (!f) { Log("[fleet] can't open %s", path); return 0; }
    static FleetShip ships[kMaxFleetShips];
    static uintptr_t classes[kMaxFleetShips];
    g_ships = ships;
    int missing = 0;
    int nonPlayer = 0;
    char line[128];
    const uintptr_t registry = VCall<uintptr_t>(*g_tp.entitySystem, 0xC0);
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n#")] = 0;
        char* name = line + strspn(line, " \t");
        if (!*name) continue;
        if (NonPlayerShipClass(name)) { ++nonPlayer; continue; }
        if (g_shipCount >= kMaxFleetShips) { Log("[fleet] more than %d ships in %s; the rest are left out", kMaxFleetShips, path); break; }
        const uintptr_t cls = VCall<uintptr_t>(registry, 0x20, static_cast<const char*>(name));
        if (!cls) { if (++missing <= 5) Log("[fleet] unknown ship class '%s' (skipped)", name); continue; }
        strncpy_s(ships[g_shipCount].name, name, _TRUNCATE);
        classes[g_shipCount++] = cls;
    }
    fclose(f);
    FindClassGuids(registry, classes);

    int kept = 0;
    int ids[kMaxFleetShips];
    memset(g_shipIssued, 0, sizeof(g_shipIssued));
    for (int i = 0; i < g_shipCount; ++i) {
        uint64_t guid[2] = { ships[i].guid[0], ships[i].guid[1] };
        if (!(guid[0] | guid[1]) || VCall<uintptr_t>(registry, 0x18, guid) != classes[i]) {
            Log("[fleet] no class GUID for '%s' (skipped)", ships[i].name);
            continue;
        }
        const int id = RememberFleetShip(ships[i]);
        if (id < 0) { Log("[fleet] session ship history full; '%s' skipped", ships[i].name); continue; }
        ids[kept] = id;
        ships[kept++] = ships[i];
    }
    g_shipCount = kept;

    g_fakeEntitlements = static_cast<uint8_t*>(calloc(kept ? kept : 1, kEntitlementSize));
    for (int i = 0; g_fakeEntitlements && i < kept; ++i) {
        uint8_t* e = g_fakeEntitlements + i * kEntitlementSize;
        *reinterpret_cast<uint16_t*>(e + 0x00) = kUrnType;
        e[0x08] = kUrnKindUuid;
        *reinterpret_cast<uint64_t*>(e + 0x10) = kShipUrnMarker | static_cast<uint32_t>(ids[i]);
        g_shipIssued[ids[i]] = true;
        e[0x20] = kUrnIdGuid;
        e[0x50] = 3;
        *reinterpret_cast<uint32_t*>(e + 0x54) = 1;
        memcpy(e + 0x58, ships[i].guid, 16);
    }
    if (!g_fakeEntitlements) g_shipCount = 0;
    Log("[fleet] %d ships available in the fleet manager (%d unknown names, %d AI variants left out)", g_shipCount, missing, nonPlayer);
    return g_shipCount;
}

static int EnsureFleetShips() {
    AcquireSRWLockExclusive(&g_shipsLock);
    if (!g_shipsBuilt) {
        g_shipsBuilt = true;
        __try { BuildFleetShips(); } __except (EXCEPTION_EXECUTE_HANDLER) { g_shipCount = 0; Log("[fleet] fault while building the ship list"); }
    }
    const int n = g_shipCount;
    ReleaseSRWLockExclusive(&g_shipsLock);
    return n;
}

static void __fastcall Hook_EntitlementsResult(uintptr_t self, uintptr_t result) {
    bool failed = false;
    __try { failed = Rd<uint8_t>(result) != 1; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (failed && Fleet_UseGameList()) {
        static volatile LONG told = 0;
        if (!InterlockedExchange(&told, 1))
            Log("[fleet] asop_fleet_list = game: the game's own ship list, not ships.txt (its entitlement query failed, so it lists nothing; asop_fleet_list = ships lists ships.txt)");
        g_origEntitlementsResult(self, result);
        return;
    }
    const int n = failed ? EnsureFleetShips() : 0;
    if (!n) { g_origEntitlementsResult(self, result); return; }
    struct { uint8_t ok; uint8_t pad[7]; uint8_t* begin; uint8_t* end; uint8_t* cap; uint8_t spare[64]; } fake = {};
    fake.ok = 1;
    fake.begin = g_fakeEntitlements;
    fake.end = fake.cap = g_fakeEntitlements + n * kEntitlementSize;
    static volatile LONG reported = 0;
    if (InterlockedIncrement(&reported) <= 3) Log("[fleet] online ship list unavailable -> listing %d offline ships", n);
    g_origEntitlementsResult(self, reinterpret_cast<uintptr_t>(&fake));
}

static int SlotShipIndex(uintptr_t slot) {
    __try {
        const uintptr_t urn = slot + kSlotUrn;
        if (Rd<uint16_t>(urn) != kUrnType || Rd<uint8_t>(urn + 0x20) != kUrnIdGuid) return -1;
        const uint64_t id = Rd<uint64_t>(urn + 0x10);
        AcquireSRWLockShared(&g_shipsLock);
        const int ship = IssuedFleetShip(id);
        ReleaseSRWLockShared(&g_shipsLock);
        return ship;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

int FleetShipIndexOfUrnId(const uint64_t id[2]) {
    if (!id) return -1;
    uint64_t snapshot[2];
    // Engine memory may fault; finish all input reads before taking the ships lock.
    __try {
        snapshot[0] = Rd<uint64_t>(reinterpret_cast<uintptr_t>(id));
        snapshot[1] = Rd<uint64_t>(reinterpret_cast<uintptr_t>(id) + sizeof(uint64_t));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    int ship = -1;
    AcquireSRWLockShared(&g_shipsLock);
    for (int i = 0; ship < 0 && i < 2; ++i)
        for (const uint64_t q : { snapshot[i], _byteswap_uint64(snapshot[i]) })
            if ((ship = IssuedFleetShip(q)) >= 0) break;
    ReleaseSRWLockShared(&g_shipsLock);
    return ship;
}

const char* FleetShipClass(int shipId) {
    AcquireSRWLockShared(&g_shipsLock);
    const char* name = shipId >= 0 && shipId < g_shipHistoryCount ? g_shipHistory[shipId].name : nullptr;
    ReleaseSRWLockShared(&g_shipsLock);
    return name;
}

const char* RequestShipFromAtc(uint64_t atcEntity, uint64_t player, const char* shipClass) {
    if (!g_getATCComp || !g_requestTakingOff) return "the ATC functions weren't found";
    __try {
        uint64_t handle[2] = {};
        g_getATCComp(handle, atcEntity);
        const uintptr_t atc = handle[0] & kPtrMask;
        if (!atc) return "this terminal has no spaceport ATC";
        if (!player) return "player not spawned";
        alignas(16) uint8_t location[32] = {};
        void* archetype = nullptr;
        void* padFilter = nullptr;
        g_strCtor(location, "");
        g_strCtor(&archetype, shipClass);
        g_strCtor(&padFilter, "");
        g_requestTakingOff(atc, player, location, 0, true, &archetype, &padFilter);
        g_strDtor(&padFilter);
        g_strDtor(&archetype);
        g_strDtor(location);
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "fault while asking the ATC";
    }
}

static void __fastcall Hook_RetrieveVehicle(uintptr_t asop, uintptr_t slot) {
    const int i = SlotShipIndex(slot);
    const char* cls = i >= 0 ? FleetShipClass(i) : nullptr;
    // 换船 (rc27): with one of this module's ships sitting on the pad, the engine's own answer to a
    // second retrieve is ChangingShipOnPad (dead offline: ATC_CleanupFailed_ShardApiUnavailable).
    // The click only arms the occupant; the request below runs untouched and fleet.cpp's call-site
    // detour sends the engine down its overwrite branch instead (the occupant is stored later,
    // once the platform is shut).
    if (cls) Fleet_ArmPadSwap(i);
    // With the ASOP Retrieve (fleet.cpp) on, the game's own retrieve runs: it reaches the ATC with
    // the stored ship, where asking the ATC directly for a class would lock the station's terminals.
    if (!cls || Fleet_RetrieveActive()) { g_origRetrieveVehicle(asop, slot); return; }
    uint64_t atc = 0;
    __try { atc = Rd<uint64_t>(asop + kAsopAtcId); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    // Only the class name is known here. Pad choice runs the engine's native FindValidToken
    // first-fit (the best-fit gate that used to sit here was archived, see
    // docs/hangar-bestfit-archived.md): forward the request and let the ATC decide.
    if (const char* err = RequestShipFromAtc(atc, LocalPlayerId(), cls))
        Log("[fleet] retrieve %s failed: %s", cls, err);
    else Log("[fleet] retrieve %s: asked the spaceport ATC for a hangar/pad", cls);
}
#endif
