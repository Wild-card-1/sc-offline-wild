// Snapshot-container persistence: a SQLite mirror of an entity's 80B snapshot table plus a replay
// into every new host. See ghost_persist.h for why the mirror is a projection of the live table
// rather than a set of write hooks.
//
// The database is the vendored amalgamation the host already links through sco_app -> sco_storage
// -> sco_sqlite, opened directly here: the plugin storage service needs a sco_plugin* owner, and the
// host DLL has none. Same durability as that service: WAL journal, synchronous FULL, one
// transaction per rewrite.
//
// Several owners are mirrored at the same time (ghost, ship, backpack), each with its own build
// generation, row set and replay cursor. One tick walks every owner that exists right now and
// leaves the rest of the database untouched.
#include "ghost_persist.h"
#include "ghost_container.h"   // GhostContainerId, GhostContainerLocation
#include "hooks.h"             // HookFunction, FleetShipClass, FleetShipGuid
#include "shop_local.h"        // ShopLocalQueueFull, ShopLocalQueueRestore
#include "spawner.h"           // EntityComponent, EntityHandleById, EntityIdOfHandle
#include "teleport.h"          // GetLocalPlayer, ZoneId, ZoneFromId, ZoneName, ReadZoneChain
#include "sco/game/entities.h" // kEntityClass, kClassName
#include "sco/signatures.h"    // Sig("loadout.port_by_name") and the port-handle row

#include <sqlite3.h>
#include <map>
#include <ctime>
#include <string>
#include <utility>
#include <vector>

namespace {

// Owner kinds of a mirror row. Runtime entity ids are NOT keys: they change on every rebuild.
enum : int { kLocation = 0, kShip = 1, kBackpack = 2 };

// One 80B snapshot entry (offsets verified against sub_1443CC470, which writes them):
//   +0x00 EntityId | +0x10 EntityClassGUID (16B) | +0x20 CryString data ptr (len at -8)
//   +0x28 quantity | +0x38 unit mass
constexpr size_t kEntrySize     = 80;
constexpr size_t kEntryIdOff    = 0x00;
constexpr size_t kEntryClassOff = 0x10;
constexpr size_t kEntryNameOff  = 0x20;
constexpr size_t kEntryQtyOff   = 0x28;
constexpr size_t kEntryMassOff  = 0x38;

constexpr DWORD kTickMs          = 250;
constexpr DWORD kProbeMs         = 2000;     // zone probe cadence while the host stays the same
constexpr DWORD kRestoreGiveUpMs = 120000;   // the host's component never resolved: stop blocking sync
constexpr DWORD kHostSettleMs    = 400;      // a host seen this tick may still be mid-spawn: let it land
constexpr DWORD kHostWaitMs      = 20000;    // ...but a host whose component never appears is given up on

// The LOCATION key is the dword the engine keeps on CSCPlayerState (+0xC0). CE-verified 2026-12-12
// in Orison: 1105811199. Read by a read-only detour of CSCPlayerState::Update.
constexpr uintptr_t kPlayerStateUpdateRva = 0x2F8EBF0;
constexpr size_t    kPlayerStateLocOff    = 0xC0;
// 16 bytes = eight whole instructions (mov [rsp+8],rbx; push rbp/rsi/rdi/r12/r13/r14/r15), no
// RIP-relative operand and no branch: the stolen bytes relocate unchanged.
constexpr uint8_t   kPlayerStatePrologue[16] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x56, 0x57,
                                                 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 };

// Item-port reads, the same pair the loadout service uses (F-4.10.197.2878-053): the container's
// "find port by name" virtual (vtable +0x6F8) and a port's current entity handle (+0x68). Both
// call sites check the vtable slot against the signed function before calling it, so a different
// build refuses instead of jumping into arbitrary code.
constexpr size_t kPortByNameOff   = 0x6F8;
constexpr size_t kPortHandleOff   = 0x68;
using PortByNameFn = uintptr_t(__fastcall*)(uintptr_t, const char*);
using PortHandleFn = uint64_t*(__fastcall*)(uintptr_t, uint64_t*);

sqlite3* g_db = nullptr;

struct Row {
    int         kind     = kLocation;
    int64_t     key      = 0;
    int64_t     slot     = 0;
    uint8_t     guid[16] = {};
    std::string itemId;
    int64_t     qty  = 1;
    int64_t     mass = 0;
};

struct Inflight {
    int64_t token;
    int     kind;
    int64_t key;
    int64_t slot;
};

// One owner that exists right now: kind + logical key + the live entity holding its table.
struct Owner {
    int      kind   = kLocation;
    int64_t  key    = 0;
    uint64_t entity = 0;
};

// Per-owner mirror state. Everything the old single-host globals used to hold lives here, so two
// owners can be replaying and projecting at the same time without touching each other's rows.
struct Basin {
    int       kind  = kLocation;
    int64_t   key   = 0;
    uint64_t  entity = 0;
    std::vector<Row> rows;          // rows to replay into the current host
    size_t    cursor = 0;
    std::vector<int64_t> tokens;    // replays of this basin still waiting for their stow outcome
    size_t    kept   = 0;           // rows of this generation that did not make it back
    DWORD     restoreFrom = 0;
    DWORD     born = 0;             // tick the host was first seen: a settle window before replay
    bool      toldWait = false;     // the "replay waits for host" line was printed for this host
    bool      restoring = false;
    bool      holdProjection = false;   // mirror unreadable: never overwrite it
    uint64_t  lastSig = 0;
    int       lastCount = -1;
    uint32_t  loc = 0;              // LOCATION only: the key the current host was built for
    bool      toldLocChange = false;
};

using OwnerKey = std::pair<int, int64_t>;

std::map<OwnerKey, Basin> g_basins;
std::vector<Inflight>     g_inflight;   // token -> owner + slot, across every basin

using PlayerStateUpdateFn = char(__fastcall*)(uintptr_t self);
PlayerStateUpdateFn g_origPlayerStateUpdate = nullptr;
volatile LONG       g_liveLoc     = 0;   // CSCPlayerState + 0xC0, stored exactly as read
volatile LONG       g_liveLocSeen = 0;   // 1 once the detour has read a real instance

bool      g_dualMode    = false; // SCO_CONTAINER_PERSIST=1 enables the SHIP + BACKPACK basins
uint32_t  g_generation  = 0;     // bumped per host rebuild: replay tokens never collide
uint32_t  g_seq         = 0;
DWORD     g_lastTick    = 0;
DWORD     g_lastProbe   = 0;
uint64_t  g_probeId     = 0;
uint32_t  g_probeLoc    = 0;
char      g_probeName[96] = {};
bool      g_legacy      = false;   // pre-owner mirror: rebuilt once a loc is known
bool      g_toldNoKey   = false;
bool      g_toldMode    = false;
char      g_toldBackpack[96] = {}; // backpack class the last log line named

bool Exec(const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(g_db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        Log("[!] persist: sql failed (%d): %s", rc, err ? err : "?");
        sqlite3_free(err);
        return false;
    }
    return true;
}

// Read-only: the detour copies the dword the engine maintains itself and forwards the single
// argument. The engine already updates the field every frame and raises its own change event.
char __fastcall Hook_PlayerStateUpdate(uintptr_t self) {
    if (self) {
        __try {
            InterlockedExchange(&g_liveLoc,
                                static_cast<LONG>(*reinterpret_cast<const uint32_t*>(self + kPlayerStateLocOff)));
            InterlockedExchange(&g_liveLocSeen, 1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // unreadable instance: keep the last value
        }
    }
    return g_origPlayerStateUpdate(self);
}

void InstallLocationKeyHook() {
    static bool installed = false;
    if (installed) return;
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] persist: no game image base - location key unavailable"); return; }
    uint8_t* const target = base + kPlayerStateUpdateRva;
    if (memcmp(target, kPlayerStatePrologue, sizeof(kPlayerStatePrologue)) != 0) {
        Log("[!] persist: CSCPlayerState::Update prologue mismatch at 0x%p - location key unavailable",
            static_cast<void*>(target));
        return;
    }
    if (!HookFunction(target, sizeof(kPlayerStatePrologue), reinterpret_cast<void*>(&Hook_PlayerStateUpdate),
                      reinterpret_cast<void**>(&g_origPlayerStateUpdate))) {
        Log("[!] persist: detour install failed at 0x%p - location key unavailable", static_cast<void*>(target));
        return;
    }
    installed = true;
    Log("[+] persist: CSCPlayerState::Update detour at 0x%p (RVA 0x2F8EBF0, reads +0xC0)",
        static_cast<void*>(target));
}

// False until the detour has read the player's component once. An unread key means no LOCATION
// row is written or replayed -- there is no guessed fallback.
bool LiveLocation(uint32_t& out) {
    if (!InterlockedCompareExchange(&g_liveLocSeen, 0, 0)) return false;
    out = static_cast<uint32_t>(InterlockedCompareExchange(&g_liveLoc, 0, 0));
    return true;
}

// Same test spawner's PlayerAboard uses: while seated the local player's zone id is the ship entity
// id and its name starts with the ship class. The stable key is the ship's fleet slot + class guid,
// never the runtime entity id, which changes on every respawn.
bool AboardShip(uint64_t& shipId, uint64_t& shipKey) {
    __try {
        uintptr_t actor = 0, entity = 0;
        if (!GetLocalPlayer(actor, entity)) return false;
        const uintptr_t zone = VCall<uintptr_t>(entity, 0x6B8);
        if (!zone) return false;
        const uint64_t id = ZoneId(zone);
        const char* const name = ZoneName(zone);
        if (!id || !name) return false;
        for (int i = 0; i < 2048; ++i) {
            const char* const cls = FleetShipClass(i);
            if (!cls) break;
            if (_strnicmp(name, cls, strlen(cls)) != 0) continue;
            uint64_t guid[2] = {};
            if (!FleetShipGuid(i, guid)) break;
            uint64_t h = 14695981039346656037ull;
            h = (h ^ static_cast<uint64_t>(static_cast<uint32_t>(i))) * 1099511628211ull;
            h = (h ^ guid[0]) * 1099511628211ull;
            h = (h ^ guid[1]) * 1099511628211ull;
            shipId  = id;
            shipKey = h ? h : 1;
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

bool VtableSlot(uintptr_t object, size_t off, const void* expected) {
    if (!object || !expected) return false;
    __try {
        return Rd<uintptr_t>(Rd<uintptr_t>(object) + off) == reinterpret_cast<uintptr_t>(expected);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The backpack the local player wears right now: player -> IItemPortContainer -> the "backpack"
// port -> its entity. `key` is the class hash, because the loadout replay spawns a fresh entity
// for that same backpack after every respawn: the id identifies today's instance, not the basin.
// Read-only; returns false when the player wears no backpack or the build has other port rows.
bool EquippedBackpack(uint64_t& entityId, uint64_t& key) {
    static PortByNameFn findPort = nullptr;
    static PortHandleFn portHandle = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        findPort   = reinterpret_cast<PortByNameFn>(sco::Sig("loadout.port_by_name"));
        portHandle = reinterpret_cast<PortHandleFn>(sco::Sig("loadout.port_handle"));
        if (!findPort || !portHandle)
            Log("[persist] backpack basin unavailable: port signature rows are missing");
    }
    if (!findPort || !portHandle) return false;

    __try {
        uintptr_t actor = 0, player = 0;
        if (!GetLocalPlayer(actor, player)) return false;
        const uintptr_t ports = EntityComponent(player, "IItemPortContainer");
        if (!VtableSlot(ports, kPortByNameOff, reinterpret_cast<const void*>(findPort))) return false;
        const uintptr_t port = findPort(ports, "backpack");
        if (!port) return false;
        if (!VtableSlot(port, kPortHandleOff, reinterpret_cast<const void*>(portHandle))) return false;

        uint64_t handle = 0;
        portHandle(port, &handle);
        const uintptr_t entity = handle & kPtrMask;
        if (!entity) return false;

        uint64_t id = EntityIdOfHandle(&handle);
        if (!id) {
            uint64_t temp[2] = {};
            const uint64_t* read = VCall<const uint64_t*>(entity, sco::game::entities::kEntityId, temp);
            id = read ? *read : 0;
        }
        if (!id) return false;

        const uintptr_t cls = VCall<uintptr_t>(entity, sco::game::entities::kEntityClass);
        const char* const name = cls ? VCall<const char*>(cls, sco::game::entities::kClassName) : nullptr;
        if (!name || !*name) return false;

        uint64_t h = 14695981039346656037ull;
        for (const char* c = name; *c; ++c) {
            h ^= static_cast<uint64_t>(static_cast<unsigned char>(*c));
            h *= 1099511628211ull;
        }
        if (!h) h = 1;
        if (strncmp(name, g_toldBackpack, sizeof(g_toldBackpack)) != 0) {
            strncpy_s(g_toldBackpack, sizeof(g_toldBackpack), name, _TRUNCATE);
            Log("[persist] backpack: class=%s entity=0x%llx basin key=%lld", name,
                static_cast<unsigned long long>(id), static_cast<long long>(h));
        }
        entityId = id;
        key = h;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Every owner whose table is live in this tick. A seated player keeps both the ship and the
// backpack basin; the armory ghost is independent of both.
void CollectOwners(uint32_t loc, bool haveLoc, std::vector<Owner>& out) {
    out.clear();
    if (g_dualMode) {
        uint64_t shipId = 0, shipKey = 0;
        if (AboardShip(shipId, shipKey))
            out.push_back({ kShip, static_cast<int64_t>(shipKey & 0x7FFFFFFFFFFFFFFFull), shipId });
        uint64_t bpEntity = 0, bpKey = 0;
        if (EquippedBackpack(bpEntity, bpKey))
            out.push_back({ kBackpack, static_cast<int64_t>(bpKey & 0x7FFFFFFFFFFFFFFFull), bpEntity });
    }
    const uint64_t ghost = GhostContainerId();
    if (ghost && haveLoc && loc) out.push_back({ kLocation, static_cast<int64_t>(loc), ghost });
}

// Read-only copy of any entity's live 80B snapshot table: entity id -> handle -> InventoryContainer
// Component -> the contiguous [begin, end) block behind component+0xE8. The native lazy holder
// getter is sub_14040E4E0; no engine call of ours writes anything.
bool ContainerSnapshotRead(uint64_t entityId, std::vector<uint8_t>& out) {
    out.clear();
    if (!entityId) return false;
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    using SnapMapGetFn = uintptr_t(__fastcall*)(uintptr_t);
    const SnapMapGetFn get = reinterpret_cast<SnapMapGetFn>(base + 0x40E4E0);
    const uint64_t handle = EntityHandleById(entityId);
    const uintptr_t entity = static_cast<uintptr_t>(handle & kPtrMask);
    if (!entity) return false;
    uintptr_t comp = 0;
    __try { comp = EntityComponent(entity, "InventoryContainerComponent"); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!comp) return false;

    uintptr_t begin = 0, end = 0;
    __try {
        const uintptr_t ctl = get(comp + 232);
        if (!ctl) return false;
        begin = *reinterpret_cast<const uintptr_t*>(ctl);
        end   = *reinterpret_cast<const uintptr_t*>(ctl + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (end < begin) return false;
    const size_t bytes = end - begin;
    if (bytes == 0) return true;   // a real, empty table
    if (bytes % kEntrySize || bytes / kEntrySize > 4096) return false;
    out.resize(bytes);
    __try {
        memcpy(out.data(), reinterpret_cast<const void*>(begin), bytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out.clear();
        return false;
    }
    return true;
}

// The host's InventoryContainerComponent, or 0 while the engine has not built it yet. Resolved
// through the entity system's own handle-by-id slot, which answers for a freshly spawned entity that
// the id registry (slot 296) has not learned yet -- a host detected this very tick is exactly that.
// A replay must not be queued before this returns non-zero: the stow drain resolves the same
// component and would have nothing to stow into.
uintptr_t HostContainer(uint64_t entityId) {
    if (!entityId) return 0;
    const uint64_t handle = EntityHandleById(entityId);
    const uintptr_t entity = static_cast<uintptr_t>(handle & kPtrMask);
    if (!entity) return 0;
    uintptr_t comp = 0;
    __try { comp = EntityComponent(entity, "InventoryContainerComponent"); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return comp;
}

struct NameRef {
    const char* data;
    uint32_t    len;
};

// Probe the CryString before the copy that follows, so a stale pointer cannot fault the tick.
NameRef EntryName(const uint8_t* entry) {
    NameRef r = { nullptr, 0 };
    __try {
        const char* const data = *reinterpret_cast<const char* const*>(entry + kEntryNameOff);
        if (data) {
            const uint32_t n = *reinterpret_cast<const uint32_t*>(data - 8);
            if (n && n <= 120) {
                volatile uint8_t probe = 0;
                for (uint32_t i = 0; i < n; i += 8) probe ^= static_cast<uint8_t>(data[i]);
                probe ^= static_cast<uint8_t>(data[n - 1]);
                (void)probe;
                r.data = data;
                r.len  = n;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        r.data = nullptr;
        r.len  = 0;
    }
    return r;
}

uint64_t Signature(const std::vector<uint8_t>& table) {
    uint64_t h = 14695981039346656037ull;
    const size_t n = table.size() / kEntrySize;
    h ^= n;
    h *= 1099511628211ull;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* e = table.data() + i * kEntrySize;
        uint64_t id = 0;
        uint32_t qty = 0;
        memcpy(&id, e, sizeof(id));
        memcpy(&qty, e + kEntryQtyOff, sizeof(qty));
        h ^= id;
        h *= 1099511628211ull;
        h ^= qty;
        h *= 1099511628211ull;
    }
    return h;
}

bool LoadRows(int kind, int64_t key, std::vector<Row>& out) {
    out.clear();
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db,
                           "SELECT slot, class_guid, item_id, qty, mass FROM container_items"
                           " WHERE owner_kind = ?1 AND owner_key = ?2 AND state != 2 ORDER BY slot",
                           -1, &st, nullptr) != SQLITE_OK) {
        Log("[!] persist: load prepare failed: %s", sqlite3_errmsg(g_db));
        return false;
    }
    sqlite3_bind_int(st, 1, kind);
    sqlite3_bind_int64(st, 2, key);
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        Row r;
        r.kind = kind;
        r.key  = key;
        r.slot = sqlite3_column_int64(st, 0);
        const void* const blob = sqlite3_column_blob(st, 1);
        if (!blob || sqlite3_column_bytes(st, 1) != 16) {
            Log("[!] persist: row %lld carries no 16-byte class guid - skipped",
                static_cast<long long>(r.slot));
            continue;
        }
        memcpy(r.guid, blob, sizeof(r.guid));
        const unsigned char* const name = sqlite3_column_text(st, 2);
        if (name) r.itemId = reinterpret_cast<const char*>(name);
        r.qty  = sqlite3_column_int64(st, 3);
        r.mass = sqlite3_column_int64(st, 4);
        out.push_back(std::move(r));
    }
    const bool ok = rc == SQLITE_DONE;
    if (!ok) Log("[!] persist: load failed: %s", sqlite3_errmsg(g_db));
    sqlite3_finalize(st);
    return ok;
}

// Replace the projected rows of ONE owner with what the live table holds right now. Only state=1
// rows are touched: an orphan whose replay never succeeded is never deleted, so cargo cannot be
// lost to a failed replay, and no other owner's rows are read or written at all.
bool RewriteLive(int kind, int64_t key, const std::vector<uint8_t>& table) {
    const size_t n = table.size() / kEntrySize;
    if (!Exec("BEGIN IMMEDIATE")) return false;

    sqlite3_stmt* del = nullptr;
    if (sqlite3_prepare_v2(g_db, "DELETE FROM container_items"
                                 " WHERE owner_kind = ?1 AND owner_key = ?2 AND state = 1",
                           -1, &del, nullptr) != SQLITE_OK) {
        Log("[!] persist: delete prepare failed: %s", sqlite3_errmsg(g_db));
        Exec("ROLLBACK");
        return false;
    }
    sqlite3_bind_int(del, 1, kind);
    sqlite3_bind_int64(del, 2, key);
    const int drc = sqlite3_step(del);
    sqlite3_finalize(del);
    if (drc != SQLITE_DONE) {
        Log("[!] persist: delete failed: %s", sqlite3_errmsg(g_db));
        Exec("ROLLBACK");
        return false;
    }

    // New slots start above every orphan this owner still holds, so a fresh row can never collide
    // with one that is waiting for its next replay.
    int64_t slot = 0;
    {
        sqlite3_stmt* mx = nullptr;
        if (sqlite3_prepare_v2(g_db, "SELECT COALESCE(MAX(slot), -1) + 1 FROM container_items"
                                     " WHERE owner_kind = ?1 AND owner_key = ?2",
                               -1, &mx, nullptr) != SQLITE_OK) {
            Log("[!] persist: slot prepare failed: %s", sqlite3_errmsg(g_db));
            Exec("ROLLBACK");
            return false;
        }
        sqlite3_bind_int(mx, 1, kind);
        sqlite3_bind_int64(mx, 2, key);
        if (sqlite3_step(mx) == SQLITE_ROW) slot = sqlite3_column_int64(mx, 0);
        sqlite3_finalize(mx);
    }

    sqlite3_stmt* ins = nullptr;
    if (sqlite3_prepare_v2(g_db,
                           "INSERT INTO container_items (owner_kind, owner_key, slot, class_guid,"
                           " item_id, qty, mass, state, added_at, entity_id)"
                           " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, 1, ?8, ?9)",
                           -1, &ins, nullptr) != SQLITE_OK) {
        Log("[!] persist: insert prepare failed: %s", sqlite3_errmsg(g_db));
        Exec("ROLLBACK");
        return false;
    }

    const int64_t now = static_cast<int64_t>(time(nullptr));
    bool ok = true;
    for (size_t i = 0; i < n && ok; ++i) {
        const uint8_t* const e = table.data() + i * kEntrySize;
        const NameRef name = EntryName(e);
        uint64_t entityId = 0;
        uint32_t qty = 0;
        uint64_t mass = 0;
        memcpy(&entityId, e + kEntryIdOff, sizeof(entityId));
        memcpy(&qty, e + kEntryQtyOff, sizeof(qty));
        memcpy(&mass, e + kEntryMassOff, sizeof(mass));

        sqlite3_reset(ins);
        sqlite3_clear_bindings(ins);
        sqlite3_bind_int(ins, 1, kind);
        sqlite3_bind_int64(ins, 2, key);
        sqlite3_bind_int64(ins, 3, slot + static_cast<int64_t>(i));
        sqlite3_bind_blob(ins, 4, e + kEntryClassOff, 16, SQLITE_TRANSIENT);
        if (name.data) sqlite3_bind_text(ins, 5, name.data, static_cast<int>(name.len), SQLITE_TRANSIENT);
        else sqlite3_bind_null(ins, 5);
        sqlite3_bind_int64(ins, 6, static_cast<int64_t>(qty));
        sqlite3_bind_int64(ins, 7, static_cast<int64_t>(mass));
        sqlite3_bind_int64(ins, 8, now);
        sqlite3_bind_int64(ins, 9, static_cast<int64_t>(entityId));
        if (sqlite3_step(ins) != SQLITE_DONE) {
            Log("[!] persist: insert failed at entry %zu: %s", i, sqlite3_errmsg(g_db));
            ok = false;
        }
    }
    sqlite3_finalize(ins);

    if (!ok || !Exec("COMMIT")) {
        Exec("ROLLBACK");
        return false;
    }
    return true;
}

// state 1 = the row is (or was, at the last projection) a real entry of the live table; state 0 =
// an orphan the replay could not put back. Demoting on failure keeps the projection from deleting
// cargo that is simply missing from a freshly rebuilt host.
void MarkState(int kind, int64_t key, int64_t slot, int state) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db, "UPDATE container_items SET state = ?4"
                                 " WHERE owner_kind = ?1 AND owner_key = ?2 AND slot = ?3",
                           -1, &st, nullptr) != SQLITE_OK) {
        Log("[!] persist: mark-state prepare failed: %s", sqlite3_errmsg(g_db));
        return;
    }
    sqlite3_bind_int(st, 1, kind);
    sqlite3_bind_int64(st, 2, key);
    sqlite3_bind_int64(st, 3, slot);
    sqlite3_bind_int(st, 4, state);
    if (sqlite3_step(st) != SQLITE_DONE)
        Log("[!] persist: mark-state %d failed for row %lld of owner %d/%lld: %s", state,
            static_cast<long long>(slot), kind, static_cast<long long>(key), sqlite3_errmsg(g_db));
    sqlite3_finalize(st);
}

int64_t NextToken() {
    if (++g_seq == 0) g_seq = 1;
    return (static_cast<int64_t>(g_generation) << 32) | static_cast<int64_t>(g_seq);
}

// A full stow queue is not an error: the pump stops and continues on the next tick. A row the
// spawner refuses is logged and left as an orphan for the next rebuild.
void PumpRestore(Basin& b) {
    while (b.cursor < b.rows.size()) {
        if (ShopLocalQueueFull()) return;
        const Row& r = b.rows[b.cursor];
        const int64_t token = NextToken();
        if (!ShopLocalQueueRestore(b.entity, r.guid, r.itemId.c_str(), token)) {
            Log("[!] persist: row %lld of owner %d/%lld could not be replayed (class or spawn) - kept",
                static_cast<long long>(r.slot), r.kind, static_cast<long long>(r.key));
            MarkState(r.kind, r.key, r.slot, 0);
            ++b.kept;
            ++b.cursor;
            continue;
        }
        b.tokens.push_back(token);
        g_inflight.push_back({ token, r.kind, r.key, r.slot });
        ++b.cursor;
    }
}

// One line per new host plus one whenever the zone answer changes, so two launches at the same spot
// give two samples before a zone key is chosen for the mirror.
void ProbeZone(const char* why) {
    if (!g_tp.ok) return;
    __try {
        uintptr_t actor = 0, entity = 0;
        if (!GetLocalPlayer(actor, entity)) return;
        const uintptr_t zone = VCall<uintptr_t>(entity, 0x6B8);
        if (!zone) return;
        const uint64_t id = ZoneId(zone);
        const char* const name = ZoneName(zone);
        const uint32_t loc = GhostContainerLocation();
        if (id == g_probeId && loc == g_probeLoc && name && strcmp(name, g_probeName) == 0) return;
        g_probeId  = id;
        g_probeLoc = loc;
        strncpy_s(g_probeName, name ? name : "", _TRUNCATE);
        Log("[zone] %s: loc=%u id=%llu queryable=%d name=%s", why, loc,
            static_cast<unsigned long long>(id), id && ZoneFromId(id) == zone, name ? name : "?");
        ZoneFrame chain[8];
        const int n = ReadZoneChain(zone, chain, 8);
        for (int i = 0; i < n; ++i)
            Log("[zone]   chain[%d]: id=%llu name=%s", i,
                static_cast<unsigned long long>(chain[i].id), chain[i].name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] zone probe faulted (ignored)");
    }
}

bool TableExists(const char* table) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1",
                           -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, table, -1, SQLITE_TRANSIENT);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

bool TableHasColumn(const char* table, const char* column) {
    char sql[160] = {};
    _snprintf_s(sql, sizeof(sql), _TRUNCATE, "PRAGMA table_info(%s)", table);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    bool found = false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char* const name = sqlite3_column_text(st, 1);
        if (name && strcmp(reinterpret_cast<const char*>(name), column) == 0) { found = true; break; }
    }
    sqlite3_finalize(st);
    return found;
}

// A mirror written before owner keys existed carries only a loc column. Its rows are rebuilt under
// (LOCATION, loc) in one transaction, so the schema change drops no cargo.
bool MigrateLegacy(uint32_t loc) {
    if (!Exec("BEGIN IMMEDIATE")) return false;
    if (!Exec("CREATE TABLE IF NOT EXISTS container_items ("
              "owner_kind INTEGER NOT NULL, owner_key INTEGER NOT NULL, slot INTEGER NOT NULL, "
              "class_guid BLOB NOT NULL, item_id TEXT, qty INTEGER NOT NULL DEFAULT 1, "
              "mass INTEGER, state INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, "
              "entity_id INTEGER NOT NULL DEFAULT 0, "
              "PRIMARY KEY (owner_kind, owner_key, slot))")) {
        Exec("ROLLBACK");
        return false;
    }
    const bool hasLoc = TableHasColumn("ghost_items", "loc");
    char sql[320] = {};
    if (hasLoc)
        _snprintf_s(sql, sizeof(sql), _TRUNCATE,
                    "INSERT OR IGNORE INTO container_items SELECT 0, loc, slot, class_guid, item_id,"
                    " qty, mass, state, added_at FROM ghost_items");
    else
        _snprintf_s(sql, sizeof(sql), _TRUNCATE,
                    "INSERT OR IGNORE INTO container_items SELECT 0, ?1, slot, class_guid, item_id,"
                    " qty, mass, state, added_at FROM ghost_items");
    sqlite3_stmt* ins = nullptr;
    if (sqlite3_prepare_v2(g_db, sql, -1, &ins, nullptr) != SQLITE_OK) {
        Log("[!] persist: migration prepare failed: %s", sqlite3_errmsg(g_db));
        Exec("ROLLBACK");
        return false;
    }
    if (!hasLoc) sqlite3_bind_int64(ins, 1, static_cast<int64_t>(loc));
    const bool copied = sqlite3_step(ins) == SQLITE_DONE;
    sqlite3_finalize(ins);
    if (!copied) {
        Log("[!] persist: migration copy failed: %s", sqlite3_errmsg(g_db));
        Exec("ROLLBACK");
        return false;
    }
    const int moved = sqlite3_changes(g_db);
    if (!Exec("DROP TABLE ghost_items") || !Exec("COMMIT")) {
        Exec("ROLLBACK");
        return false;
    }
    Log("[persist] legacy mirror rebuilt under LOCATION %u: %d row(s) carried over", loc, moved);
    return true;
}

// Drop one basin and forget the replays that were still waiting for it: their host is gone, so the
// tokens can never resolve and the rows stay on disk for the next rebuild.
void DropBasin(const OwnerKey& key) {
    for (size_t i = 0; i < g_inflight.size();) {
        if (g_inflight[i].kind == key.first && g_inflight[i].key == key.second)
            g_inflight.erase(g_inflight.begin() + static_cast<std::ptrdiff_t>(i));
        else ++i;
    }
    g_basins.erase(key);
}

// Replay into a new host, then project its live table -- for ONE owner. `loc`/`haveLoc` only mean
// something to LOCATION; the other kinds ignore them.
void UpdateBasin(Basin& b, const Owner& owner, uint32_t loc, bool haveLoc, DWORD now) {
    if (b.entity != owner.entity) {
        b.entity      = owner.entity;
        b.kind        = owner.kind;
        b.key         = owner.key;
        b.loc         = b.kind == kLocation ? loc : 0;
        b.cursor      = 0;
        b.kept        = 0;
        b.rows.clear();
        b.tokens.clear();
        b.lastSig     = 0;
        b.lastCount   = -1;
        b.restoreFrom = now;
        b.born        = now;
        b.toldWait    = false;
        b.holdProjection = false;
        b.toldLocChange  = false;
        ++g_generation;
        g_seq = 0;
        if (!LoadRows(b.kind, b.key, b.rows)) {
            // Without knowing what the mirror holds, projecting the (empty) new table over it would
            // delete cargo that is only on disk. Stay read-only for the rest of this host.
            b.holdProjection = true;
            Log("[!] persist: mirror unreadable - projection held for owner %d/%lld", b.kind,
                static_cast<long long>(b.key));
        }
        // A host that comes back with its table still populated is the SAME container being
        // streamed in again -- the player took the backpack off and put it back on. Replaying there
        // would duplicate every item, so the live table wins and only the mirror is corrected.
        std::vector<uint8_t> live;
        const bool readable = ContainerSnapshotRead(b.entity, live);
        if (readable && !live.empty()) {
            b.restoring  = false;
            b.lastSig    = 0;      // force one projection of the live rows below
            b.lastCount  = -1;
            Log("[persist] host 0x%llx for owner %d/%lld came back with %zu live entr%s: no replay",
                static_cast<unsigned long long>(b.entity), b.kind, static_cast<long long>(b.key),
                live.size() / kEntrySize, live.size() / kEntrySize == 1 ? "y" : "ies");
        } else {
            b.restoring = !b.rows.empty();
        }
        Log("[persist] host 0x%llx is new for owner %d/%lld: %zu mirror row(s) to replay",
            static_cast<unsigned long long>(b.entity), b.kind, static_cast<long long>(b.key), b.rows.size());
        ProbeZone("new host");
    }

    if (b.kind == kLocation && haveLoc && loc != b.loc) {
        // The host was built for another location. Its table must never be written under the new
        // key, and the new location's rows must never be merged into it: stay idle until rebuild.
        if (!b.toldLocChange) {
            b.toldLocChange = true;
            Log("[persist] loc %u -> %u while ghost 0x%llx is alive: mirror idle until the host is rebuilt",
                b.loc, loc, static_cast<unsigned long long>(b.entity));
        }
        return;
    }
    b.toldLocChange = false;

    if (b.restoring) {
        // The stow drain resolves the host's container before it stows anything, so the replay waits
        // until the engine has finished building the host. Two things gate it: a short settle window
        // (a host is usually detected on the tick it was spawned) and the container component itself.
        // Queueing earlier is what lost the first replay of a session: the drain saw an unresolvable
        // container and dropped every row. Rows are never deleted here -- giving up only leaves them
        // as orphans for the next rebuild.
        const bool settled = now - b.born >= kHostSettleMs;
        if (!settled || !HostContainer(b.entity)) {
            if (!b.toldWait) {
                b.toldWait = true;
                Log("[persist] replay waits for host 0x%llx of owner %d/%lld (settle %u ms, component %s)",
                    static_cast<unsigned long long>(b.entity), b.kind, static_cast<long long>(b.key),
                    static_cast<unsigned>(now - b.born), settled ? "missing" : "not checked yet");
            }
            if (now - b.born > kHostWaitMs) {
                for (size_t i = b.cursor; i < b.rows.size(); ++i)
                    MarkState(b.rows[i].kind, b.rows[i].key, b.rows[i].slot, 0);
                b.kept += b.rows.size() - b.cursor;
                b.restoring = false;
                Log("[!] persist: host 0x%llx for owner %d/%lld never came up after %u ms (%zu row(s) not replayed)",
                    static_cast<unsigned long long>(b.entity), b.kind, static_cast<long long>(b.key),
                    static_cast<unsigned>(now - b.born), b.rows.size() - b.cursor);
            }
            return;
        }
        PumpRestore(b);
        if (b.cursor >= b.rows.size() && b.tokens.empty()) {
            b.restoring = false;
            Log("[persist] replay finished for owner %d/%lld on host 0x%llx (%zu of %zu row(s) kept as orphans)",
                b.kind, static_cast<long long>(b.key), static_cast<unsigned long long>(b.entity),
                b.kept, b.rows.size());
            // The rows went in through the component's own StowItem when the engine listener could not
            // be used, which writes the 80B table but raises no inventory notification. Ask the local
            // terminal's Location cache to re-read on its next open, or it keeps showing the empty
            // table it cached before the replay.
            if (b.kind == kLocation) GhostContainerInvalidateUiCache();
        } else if (b.tokens.empty() && now - b.restoreFrom > kRestoreGiveUpMs) {
            // Whatever was never attempted must not stay "live": the projection would delete it
            // because the new host does not hold it.
            for (size_t i = b.cursor; i < b.rows.size(); ++i)
                MarkState(b.rows[i].kind, b.rows[i].key, b.rows[i].slot, 0);
            b.kept += b.rows.size() - b.cursor;
            b.restoring = false;
            Log("[!] persist: replay gave up after %u ms on owner %d/%lld (%zu row(s) not replayed)",
                static_cast<unsigned>(now - b.restoreFrom), b.kind, static_cast<long long>(b.key),
                b.rows.size() - b.cursor);
        }
        return;   // never project while a replay is still outstanding
    }

    if (b.holdProjection) return;

    std::vector<uint8_t> table;
    if (!ContainerSnapshotRead(b.entity, table)) return;   // unreadable: leave the mirror as it is
    const int n = static_cast<int>(table.size() / kEntrySize);
    const uint64_t sig = Signature(table);
    if (n == b.lastCount && sig == b.lastSig) return;
    if (!RewriteLive(b.kind, b.key, table)) return;
    b.lastCount = n;
    b.lastSig   = sig;
    Log("[persist] mirror synced for owner %d/%lld: %d live entr%s", b.kind,
        static_cast<long long>(b.key), n, n == 1 ? "y" : "ies");
}

}  // namespace

void GhostPersistInit() {
    if (g_db) return;
    InstallLocationKeyHook();
    char buf[32] = {};
    if (GetEnvironmentVariableA("SCO_CONTAINER_PERSIST", buf, sizeof(buf)) > 0)
        g_dualMode = strcmp(buf, "0") != 0;
    if (g_dualMode && !g_toldMode) {
        g_toldMode = true;
        Log("[persist] dual mode ON: SHIP rows key by stable ship identity, BACKPACK rows by backpack class");
    }

    char path[MAX_PATH] = {};
    if (!ModLogSibling(path, sizeof(path), "storage\\ghost.db")) {
        Log("[!] persist: no data folder (SC_OFFLINE_MOD_LOG unset) - mirror disabled");
        return;
    }
    char dir[MAX_PATH] = {};
    strncpy_s(dir, sizeof(dir), path, _TRUNCATE);
    if (char* slash = strrchr(dir, '\\')) {
        *slash = 0;
        CreateDirectoryA(dir, nullptr);
    }

    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK || !db) {
        Log("[!] persist: cannot open %s (%s) - mirror disabled", path, db ? sqlite3_errmsg(db) : "no handle");
        if (db) sqlite3_close(db);
        return;
    }
    g_db = db;
    sqlite3_busy_timeout(g_db, 1000);

    if (!Exec("PRAGMA journal_mode=WAL") || !Exec("PRAGMA synchronous=FULL") ||
        !Exec("CREATE TABLE IF NOT EXISTS container_items ("
              "owner_kind INTEGER NOT NULL, "
              "owner_key INTEGER NOT NULL, "
              "slot INTEGER NOT NULL, "
              "class_guid BLOB NOT NULL, "
              "item_id TEXT, "
              "qty INTEGER NOT NULL DEFAULT 1, "
              "mass INTEGER, "
              "state INTEGER NOT NULL DEFAULT 0, "
              "added_at INTEGER NOT NULL, "
              "entity_id INTEGER NOT NULL DEFAULT 0, "
              "PRIMARY KEY (owner_kind, owner_key, slot))")) {
        Log("[!] persist: schema setup failed - mirror disabled");
        sqlite3_close(g_db);
        g_db = nullptr;
        return;
    }
    if (!TableHasColumn("container_items", "entity_id")) {
        if (!Exec("ALTER TABLE container_items ADD COLUMN entity_id INTEGER NOT NULL DEFAULT 0"))
            Log("[!] persist: failed to add entity_id column to container_items");
    }
    if (TableExists("ghost_items")) {
        g_legacy = true;
        Log("[persist] mirror predates owner keys - rows rebuilt under LOCATION on the first tick");
    }
    Log("[persist] store ready: %s", path);
}

bool GhostPersistReady() { return g_db != nullptr; }

// Public face of LiveLocation for the ghost container, which needs a location key before any
// inventory has been opened (callers there prefer the player's own loc over the built-in default).
bool GhostPersistLiveLocation(uint32_t& out) { return LiveLocation(out); }

// Public face of the read-only 80B snapshot reader for the shop sell list.
bool GhostPersistReadContainer(uint64_t entityId, std::vector<uint8_t>& out) {
    return ContainerSnapshotRead(entityId, out);
}

uint64_t GhostPersistActiveContainerId() {
    uint32_t loc = 0;
    const bool haveLoc = LiveLocation(loc);
    uint64_t entity = 0, key = 0;
    if (g_dualMode && AboardShip(entity, key)) return entity;
    const uint64_t ghost = GhostContainerId();
    if (ghost && haveLoc && loc) return ghost;
    return ghost;   // no usable host yet: keep the old call-site behaviour
}

void GhostPersistOnRestoreResult(int64_t token, bool ok) {
    if (!g_db || token <= 0) return;
    for (size_t i = 0; i < g_inflight.size(); ++i) {
        if (g_inflight[i].token != token) continue;
        const int kind     = g_inflight[i].kind;
        const int64_t key  = g_inflight[i].key;
        const int64_t slot = g_inflight[i].slot;
        g_inflight.erase(g_inflight.begin() + static_cast<std::ptrdiff_t>(i));
        if (ok) {
            MarkState(kind, key, slot, 1);
        } else {
            MarkState(kind, key, slot, 0);
            Log("[!] persist: replay of row %lld of owner %d/%lld failed - kept for the next rebuild",
                static_cast<long long>(slot), kind, static_cast<long long>(key));
        }
        // Whatever the basin still holds as outstanding, this token is no longer one of them.
        const auto it = g_basins.find(OwnerKey{ kind, key });
        if (it != g_basins.end()) {
            auto& tokens = it->second.tokens;
            for (size_t j = 0; j < tokens.size(); ++j)
                if (tokens[j] == token) { tokens.erase(tokens.begin() + static_cast<std::ptrdiff_t>(j)); break; }
            if (!ok) ++it->second.kept;
        }
        return;
    }
    // A token from an earlier host generation: that host is gone and its rows are replayed again
    // under new tokens.
}

void GhostPersistTick() {
    if (!g_db) return;
    const DWORD now = GetTickCount();
    if (now - g_lastTick < kTickMs) return;
    g_lastTick = now;
    if (now - g_lastProbe >= kProbeMs) {
        g_lastProbe = now;
        ProbeZone("tick");
    }

    uint32_t loc = 0;
    const bool haveLoc = LiveLocation(loc);

    if (g_legacy) {
        if (!haveLoc) return;
        if (!MigrateLegacy(loc)) {
            if (!g_toldNoKey) {
                g_toldNoKey = true;
                Log("[!] persist: legacy mirror could not be rebuilt - mirror idle");
            }
            return;
        }
        g_legacy = false;
    }

    std::vector<Owner> owners;
    CollectOwners(loc, haveLoc, owners);
    if (owners.empty()) {
        if (!g_toldNoKey && !g_dualMode) {
            g_toldNoKey = true;
            Log("[!] persist: no location id yet (CSCPlayerState+0xC0 unread) - mirror idle");
        }
    }

    // A basin whose owner is gone is dropped: the next rebuild replays from disk and the rows are
    // untouched by the drop itself.
    for (auto it = g_basins.begin(); it != g_basins.end();) {
        bool alive = false;
        for (const auto& o : owners)
            if (o.kind == it->first.first && o.key == it->first.second) { alive = true; break; }
        if (alive) ++it;
        else { const OwnerKey k = it->first; ++it; DropBasin(k); }
    }

    for (const auto& o : owners) {
        const OwnerKey key{ o.kind, o.key };
        auto it = g_basins.find(key);
        if (it == g_basins.end()) {
            Basin fresh;
            fresh.kind = o.kind;
            fresh.key  = o.key;
            it = g_basins.emplace(key, std::move(fresh)).first;
        }
        UpdateBasin(it->second, o, loc, haveLoc, now);
    }
}

// Which mirrored owner holds this snapshot item right now, and what does its row carry. The drop
// hook knows the item id from the UI row but not the container behind it, and a drop can come from
// any of the three basins -- so the answer is read off the live tables, never guessed from whichever
// container happens to be "active".
bool GhostPersistLocateItem(uint64_t itemId, uint64_t& hostId, uint8_t guid[16], int64_t& qty,
                            int& kind) {
    hostId = 0;
    qty    = 1;
    kind   = -1;
    if (!itemId || !guid) return false;
    for (const auto& kv : g_basins) {
        const Basin& b = kv.second;
        if (!b.entity) continue;
        // Mid-replay the table is still being filled: what it holds now is not what the owner has.
        if (b.restoring) continue;
        std::vector<uint8_t> live;
        if (!ContainerSnapshotRead(b.entity, live)) continue;
        for (size_t at = 0; at + kEntrySize <= live.size(); at += kEntrySize) {
            const uint8_t* const e = live.data() + at;
            uint64_t id = 0;
            memcpy(&id, e + kEntryIdOff, sizeof(id));
            if (id != itemId) continue;
            memcpy(guid, e + kEntryClassOff, 16);
            uint32_t q = 0;
            memcpy(&q, e + kEntryQtyOff, sizeof(q));
            qty    = q ? static_cast<int64_t>(q) : 1;
            hostId = b.entity;
            kind   = b.kind;
            return true;
        }
    }
    return false;
}

bool GhostPersistHasItemAt(int64_t locKey, uint64_t entityId, const uint8_t* classGuid) {
    if (!g_db || !locKey || !entityId) return false;
    const char* sql = classGuid
        ? "SELECT 1 FROM container_items WHERE owner_kind = 0 AND owner_key = ?1"
          " AND entity_id = ?2 AND class_guid = ?3 AND state != 2 LIMIT 1"
        : "SELECT 1 FROM container_items WHERE owner_kind = 0 AND owner_key = ?1"
          " AND entity_id = ?2 AND state != 2 LIMIT 1";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, locKey);
    sqlite3_bind_int64(st, 2, static_cast<int64_t>(entityId));
    if (classGuid) sqlite3_bind_blob(st, 3, classGuid, 16, SQLITE_TRANSIENT);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

bool GhostPersistMarkTaken(int64_t locKey, uint64_t entityId) {
    if (!g_db || !locKey || !entityId) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db,
                           "UPDATE container_items SET state = 2"
                           " WHERE owner_kind = 0 AND owner_key = ?1 AND entity_id = ?2",
                           -1, &st, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, locKey);
    sqlite3_bind_int64(st, 2, static_cast<int64_t>(entityId));
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}
