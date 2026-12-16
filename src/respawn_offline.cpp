// Offline respawn: hospital branch rewrite (B), persistent-respawn CVars + READY probes (A), and a
// single-row respawn record fed back into sc-offline.ini (SCO_RESPAWN_PERSIST).
//
// Static facts this file is built on (IDA, 2026-12-14):
//   * CSCPlayerPUSpawningComponent::GoToHospital (RVA 0x60356D0) calls
//     CLawComponent::PlayerHasArrestCrime (vtable +0x6F8); true -> HandleSpawnKilled(action=5),
//     false -> HandleSpawnKilled(action=2). Both actions land in SetRespawnAction's
//     "Prison respawn / CriminalRespawnWithoutArrest" cases, which write LoadoutId 90.
//   * CRespawnLoadoutImpl::GetDefaultLoadoutName (RVA 0x6000F00) maps
//       90 -> Prison_Default.xml, 91 -> ?, 92 -> Hospital_Default.xml,
//       93 -> Hospital_Inventory_Default.xml, 94 -> Medical_Ship_Default.xml, 10 -> PU_Default.xml.
//   * HandleSpawnKilled (RVA 0x60538C0) switch: case 1 = home fallback, 2/3/5/6 = prison/criminal,
//     4 = prison exit, 7 = Hospital (uses the medbed / home location and SetRespawnAction(7,...) ->
//     loadout 92 / hospital entitlement). Case 7 is the branch a clean death takes.
//   * The function's first instruction is `mov [rsp+0x10], dl` (a spill into the caller's shadow
//     space). A normal detour trampoline runs the stolen bytes with rsp 8 lower and would corrupt
//     that spill, so the rewrite is a hand-assembled naked stub instead: it maps dl in
//     {2,3,5,6} -> 7, executes the original spill and the overwritten `push rbp`, and jumps to
//     target+5. Nothing else is touched.
//   * RespawnReadyQueuedPlayers (RVA 0x446E9A00) calls the tiny thunk 0x44CA0A20
//     (this->vtbl[0x810](this, playerId, 0)) on the default path (global n2_11 == 0), and the
//     READY gate is IsReadyToSpawn (RVA 0x446D3000). Both are probed read-only.
//   * Engine CVars (registration verified, flags 0x80 local): pl_staging.usePersistentRespawning,
//     pl_staging.forceRespawnInSameSolarSystem, net_use_persistent_instanced_interior_spawning,
//     plus debug g_persistentSpawnLogsEnabled. There is NO net_use_persistent_spawning cvar.
#include "respawn_offline.h"
#include "common.h"
#include "hooks.h"
#include "cvars.h"

#include <sqlite3.h>
#include <string>
#include <vector>

namespace {

bool GateOn(const char* name) {
    char buf[16] = {};
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return true;
    return _stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0 && _stricmp(buf, "false") != 0;
}

bool BytesEqual(const uint8_t* at, const uint8_t* want, size_t n) {
    __try {
        for (size_t i = 0; i < n; ++i)
            if (at[i] != want[i]) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool g_hospital = true, g_cvars = true, g_probe = true, g_persist = true;

// ---------------------------------------------------------------------------------------------
// B: HandleSpawnKilled action rewrite stub
// ---------------------------------------------------------------------------------------------
constexpr uintptr_t kHandleSpawnKilledRva = 0x60538C0;
// mov [rsp+0x10],dl | push rbp | push rbx | push rsi | push rdi | push r12
constexpr uint8_t kHskPrologue[10] = { 0x88, 0x54, 0x24, 0x10, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54 };
uint8_t*          g_hskCave = nullptr;
volatile uint8_t* g_hskOrigAction = nullptr;   // cave+0x30: action byte seen before the rewrite
volatile LONG*    g_hskRewrites = nullptr;     // cave+0x38: rewritten call count
LONG              g_hskLogged = 0;

void InstallActionRewrite(uint8_t* base) {
    uint8_t* const target = base + kHandleSpawnKilledRva;
    if (!BytesEqual(target, kHskPrologue, sizeof(kHskPrologue))) {
        Log("[!] respawn: HandleSpawnKilled prologue mismatch at %p - action rewrite off", target);
        return;
    }
    uint8_t* const cave = NearData(64);
    if (!cave) { Log("[!] respawn: no near code cave for the action stub"); return; }

    // 0: 88 15 2A 00 00 00   mov [rip+0x2A], dl        -> cave+0x30 (original action)
    // 6: 80 FA 02            cmp dl, 2
    // 9: 72 12               jb  +0x12 -> cave+29 (0x0B + 0x12 = 0x1D)
    // 11:80 FA 06            cmp dl, 6
    // 14:77 0D               ja  +0x0D -> cave+29 (0x10 + 0x0D = 0x1D)
    // 16:80 FA 04            cmp dl, 4
    // 19:74 08               je  +0x08 -> cave+29 (0x15 + 0x08 = 0x1D)
    // 21:B2 07               mov dl, 7
    // 23:FF 05 0F 00 00 00   inc dword [rip+0x0F]      -> cave+0x38 (rewrites)
    // 29:88 54 24 10         mov [rsp+0x10], dl        (the original first instruction)
    // 33:55                  push rbp                  (offset 4 of target, overwritten by the E9)
    // 34:E9 rel32            jmp target+5
    uint8_t stub[39] = {
        0x88, 0x15, 0, 0, 0, 0,
        0x80, 0xFA, 0x02,
        0x72, 0x12,
        0x80, 0xFA, 0x06,
        0x77, 0x0D,
        0x80, 0xFA, 0x04,
        0x74, 0x08,
        0xB2, 0x07,
        0xFF, 0x05, 0, 0, 0, 0,
        0x88, 0x54, 0x24, 0x10,
        0x55,
        0xE9, 0, 0, 0, 0,
    };
    const int32_t d0 = 0x30 - 6;
    const int32_t d1 = 0x38 - 29;
    const int32_t d2 = static_cast<int32_t>(reinterpret_cast<intptr_t>(target + 5) -
                                            reinterpret_cast<intptr_t>(cave + 39));
    memcpy(stub + 2, &d0, 4);
    // FF 05 disp32: opcode at +23, ModRM 0x05 at +24, disp32 starts at +25 (NOT +24!)
    memcpy(stub + 25, &d1, 4);
    memcpy(stub + 35, &d2, 4);

    DWORD err = 0;
    if (!WriteCode(cave, stub, sizeof(stub), err)) {
        Log("[!] respawn: action stub write failed (err %lu)", err);
        return;
    }
    uint8_t patch[5] = { 0xE9, 0, 0, 0, 0 };
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) -
                                             reinterpret_cast<intptr_t>(target + 5));
    memcpy(patch + 1, &rel, 4);
    if (!WriteCode(target, patch, sizeof(patch), err)) {
        Log("[!] respawn: HandleSpawnKilled entry patch failed (err %lu)", err);
        return;
    }
    g_hskCave = cave;
    g_hskOrigAction = reinterpret_cast<volatile uint8_t*>(cave + 0x30);
    g_hskRewrites = reinterpret_cast<volatile LONG*>(cave + 0x38);
    Log("[+] respawn: HandleSpawnKilled (0x%llX) action 2/3/5/6 -> 7 (Hospital) via stub at %p",
        static_cast<unsigned long long>(kHandleSpawnKilledRva), static_cast<void*>(cave));
}

// ---------------------------------------------------------------------------------------------
// A: probes
// ---------------------------------------------------------------------------------------------
constexpr uintptr_t kIsReadyRva = 0x46D3000;
// push rbp | push rbx | push rsi | push rdi | push r12  (must be 7 bytes: 41 54 is one insn)
constexpr uint8_t   kIsReadyPrologue[7] = { 0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54 };
using IsReadyFn = char(__fastcall*)(uintptr_t queued);
IsReadyFn g_isReady = nullptr;
volatile LONG g_readySeen = 0;
uint64_t g_readyWords[4] = {};

char __fastcall Hook_IsReadyToSpawn(uintptr_t queued) {
    const char r = g_isReady ? g_isReady(queued) : 0;
    if (r) {
        uint64_t w[4] = {};
        __try {
            for (int i = 0; i < 4; ++i) w[i] = *reinterpret_cast<const uint64_t*>(queued + i * 8);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        for (int i = 0; i < 4; ++i) g_readyWords[i] = w[i];
        InterlockedIncrement(&g_readySeen);
        Log("[respawn] IsReadyToSpawn READY queued=0x%p q0=0x%llx q1=0x%llx q2=0x%llx q3=0x%llx",
            reinterpret_cast<void*>(queued),
            static_cast<unsigned long long>(w[0]), static_cast<unsigned long long>(w[1]),
            static_cast<unsigned long long>(w[2]), static_cast<unsigned long long>(w[3]));
    }
    return r;
}

// sub_144CA0A20: `sub rsp,28h; mov rax,[rcx]; xor r8d,r8d; call [rax+0x810]; mov al,1; ret`
constexpr uintptr_t kFinalizeThunkRva = 0x4CA0A20;
constexpr uint8_t   kFinalizePrologue[4] = { 0x48, 0x83, 0xEC, 0x28 };
using FinalizeFn = uint8_t(__fastcall*)(uintptr_t rules, uint64_t playerId);
FinalizeFn g_finalize = nullptr;
volatile LONG g_finalizeSeen = 0;

uint8_t __fastcall Hook_RespawnFinalize(uintptr_t rules, uint64_t playerId) {
    uintptr_t vtbl = 0, fn = 0;
    __try {
        vtbl = *reinterpret_cast<uintptr_t*>(rules);
        if (vtbl) fn = *reinterpret_cast<uintptr_t*>(vtbl + 0x810);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    const uint8_t r = g_finalize ? g_finalize(rules, playerId) : 1;
    const LONG n = InterlockedIncrement(&g_finalizeSeen);
    if (n <= 8)
        Log("[respawn] RespawnReadyQueuedPlayers finalize #%ld: rules=0x%p vtbl=0x%p vtbl[0x810]=0x%p "
            "player=%llu -> %u", n, reinterpret_cast<void*>(rules), reinterpret_cast<void*>(vtbl),
            reinterpret_cast<void*>(fn), static_cast<unsigned long long>(playerId), r);
    return r;
}

// ---------------------------------------------------------------------------------------------
// A: persistent-respawn CVars (local, flags 0x80). Set once the console object is up.
// ---------------------------------------------------------------------------------------------
struct CvarWant { const char* name; float want; int state; };   // state: 0 pending, 1 done, -1 failed
CvarWant g_cvarWant[] = {
    { "pl_staging.usePersistentRespawning", 1.0f, 0 },
    { "pl_staging.forceRespawnInSameSolarSystem", 1.0f, 0 },
    { "g_persistentSpawnLogsEnabled", 1.0f, 0 },
    { "net_use_persistent_instanced_interior_spawning", 1.0f, 0 },
};
int g_cvarTries = 0;

void CvarTick() {
    if (g_cvarTries > 40) return;
    bool anyPending = false;
    for (auto& c : g_cvarWant) {
        if (c.state != 0) continue;
        anyPending = true;
        if (SetCVarNow(c.name, c.want)) {
            float got = -1.0f;
            GetCVarNow(c.name, got);
            c.state = 1;
            Log("[respawn] cvar %s = %.1f (readback %.1f)", c.name, c.want, got);
        }
    }
    if (anyPending) ++g_cvarTries;
}

// ---------------------------------------------------------------------------------------------
// Persist: single-row SQLite record + sc-offline.ini spawn_location
// ---------------------------------------------------------------------------------------------
sqlite3* g_db = nullptr;
bool     g_dbTried = false;
bool     g_persistLoaded = false;
bool     g_persistReadySeen = false;
bool     g_dbExecOk = false;
std::string g_iniLoc;   // spawn_location read from sc-offline.ini at startup

bool DbExec(const char* sql) {
    if (!g_db) return false;
    char* err = nullptr;
    const int rc = sqlite3_exec(g_db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        Log("[!] respawn: sql failed (%d): %s", rc, err ? err : "?");
        if (err) sqlite3_free(err);
        return false;
    }
    return true;
}

bool DbOpen() {
    if (g_db) return true;
    if (g_dbTried) return false;
    g_dbTried = true;
    char path[MAX_PATH] = {};
    if (!ModLogSibling(path, sizeof(path), "storage\\respawn.db")) {
        Log("[!] respawn: no data folder - the respawn record is disabled");
        return false;
    }
    char dir[MAX_PATH] = {};
    strncpy_s(dir, sizeof(dir), path, _TRUNCATE);
    if (char* slash = strrchr(dir, '\\')) { *slash = 0; CreateDirectoryA(dir, nullptr); }
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK || !db) {
        Log("[!] respawn: cannot open %s", path);
        if (db) sqlite3_close(db);
        return false;
    }
    g_db = db;
    sqlite3_busy_timeout(db, 1000);
    if (!DbExec("PRAGMA journal_mode=WAL") || !DbExec("PRAGMA synchronous=FULL") ||
        !DbExec("CREATE TABLE IF NOT EXISTS respawn ("
                "id INTEGER PRIMARY KEY CHECK (id = 1), "
                "location TEXT NOT NULL, "
                "spawn_point INTEGER NOT NULL, "
                "updated_at INTEGER NOT NULL)")) {
        sqlite3_close(g_db);
        g_db = nullptr;
        return false;
    }
    g_dbExecOk = true;
    Log("[respawn] record opened: %s", path);
    return true;
}

bool DbLoad(std::string& location, int64_t& spawnPoint) {
    if (!DbOpen()) return false;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(g_db, "SELECT location, spawn_point FROM respawn WHERE id=1", -1, &q, nullptr) != SQLITE_OK)
        return false;
    bool found = false;
    if (sqlite3_step(q) == SQLITE_ROW) {
        const unsigned char* t = sqlite3_column_text(q, 0);
        if (t) location = reinterpret_cast<const char*>(t);
        spawnPoint = sqlite3_column_int64(q, 1);
        found = true;
    }
    sqlite3_finalize(q);
    return found;
}

bool DbSave(const std::string& location, int64_t spawnPoint) {
    if (!DbOpen()) return false;
    if (!DbExec("DELETE FROM respawn")) return false;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO respawn (id, location, spawn_point, updated_at) VALUES (1, ?, ?, ?)",
            -1, &q, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(q, 1, location.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(q, 2, spawnPoint);
    sqlite3_bind_int64(q, 3, static_cast<int64_t>(time(nullptr)));
    const int rc = sqlite3_step(q);
    sqlite3_finalize(q);
    if (rc != SQLITE_DONE) {
        Log("[!] respawn: record write failed (%d): %s", rc, sqlite3_errmsg(g_db));
        return false;
    }
    return true;
}

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

bool IniReadSpawnLocation(std::string& out) {
    char path[MAX_PATH] = {};
    if (!ModLogSibling(path, sizeof(path), "..\\sc-offline.ini")) return false;
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    fclose(f);
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
        text.erase(0, 3);
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t end = text.find('\n', pos);
        const std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = (end == std::string::npos) ? text.size() + 1 : end + 1;
        const std::string t = Trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        if (_stricmp(Trim(t.substr(0, eq)).c_str(), "spawn_location") == 0) {
            out = Trim(t.substr(eq + 1));
            if (out.size() >= 2 && (out.front() == '"' || out.front() == '\'') && out.back() == out.front())
                out = out.substr(1, out.size() - 2);
            return !out.empty();
        }
    }
    return false;
}

bool IniWriteSpawnLocation(const std::string& value) {
    char path[MAX_PATH] = {};
    if (!ModLogSibling(path, sizeof(path), "..\\sc-offline.ini")) return false;
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    fclose(f);
    std::string bom;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        bom = text.substr(0, 3);
        text.erase(0, 3);
    }
    std::string out;
    bool replaced = false;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t end = text.find('\n', pos);
        const std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        const bool last = (end == std::string::npos);
        pos = last ? text.size() + 1 : end + 1;
        const std::string t = Trim(line);
        bool isKey = false;
        if (!t.empty() && t[0] != '#' && t[0] != ';') {
            const size_t eq = t.find('=');
            if (eq != std::string::npos && _stricmp(Trim(t.substr(0, eq)).c_str(), "spawn_location") == 0)
                isKey = true;
        }
        if (isKey && !replaced) {
            out += "spawn_location = " + value + "\n";
            replaced = true;
        } else if (!last || !line.empty()) {
            out += line;
            if (!last) out += "\n";
        }
        if (last) break;
    }
    if (!replaced) {
        if (!out.empty() && out.back() != '\n') out += "\n";
        out += "spawn_location = " + value + "\n";
    }
    char tmp[MAX_PATH + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (fopen_s(&f, tmp, "wb") != 0 || !f) return false;
    fwrite(bom.data(), 1, bom.size(), f);
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(tmp); return false; }
    return true;
}

void PersistStartup() {
    std::string loc;
    int64_t sp = 0;
    const bool have = DbLoad(loc, sp);
    if (!have || loc.empty()) {
        Log("[respawn] persist: no hospital/respawn record -> default spawn point (sc-offline.ini left as-is)");
        IniReadSpawnLocation(g_iniLoc);
        return;
    }
    std::string cur;
    if (!IniReadSpawnLocation(cur)) cur.clear();
    if (!cur.empty() && _stricmp(cur.c_str(), loc.c_str()) == 0) {
        Log("[respawn] persist: record '%s' (spawn point %lld) already matches sc-offline.ini",
            loc.c_str(), static_cast<long long>(sp));
    } else if (IniWriteSpawnLocation(loc)) {
        Log("[respawn] persist: record '%s' (spawn point %lld) written to sc-offline.ini (was '%s')",
            loc.c_str(), static_cast<long long>(sp), cur.empty() ? "<unset>" : cur.c_str());
    } else {
        Log("[!] respawn: persist: could not write spawn_location='%s' to sc-offline.ini", loc.c_str());
    }
    g_iniLoc = loc;
}

void PersistOnReady() {
    if (!g_persist || g_persistReadySeen) return;
    g_persistReadySeen = true;
    std::string loc;
    if (!IniReadSpawnLocation(loc)) loc = g_iniLoc;
    if (loc.empty()) {
        Log("[respawn] persist: respawn READY but no spawn_location known - record not written");
        return;
    }
    const int64_t sp = static_cast<int64_t>(g_readyWords[0]);
    if (DbSave(loc, sp))
        Log("[respawn] persist: recorded respawn location '%s' (spawn point 0x%llx) as the single row",
            loc.c_str(), static_cast<unsigned long long>(g_readyWords[0]));
}

}  // namespace

void InstallRespawnOffline() {
    if (!GateOn("SCO_RESPAWN_OFFLINE")) {
        Log("[respawn] disabled (SCO_RESPAWN_OFFLINE=0)");
        return;
    }
    g_hospital = GateOn("SCO_RESPAWN_HOSPITAL");
    g_cvars = GateOn("SCO_RESPAWN_CVARS");
    g_probe = GateOn("SCO_RESPAWN_PROBE");
    g_persist = GateOn("SCO_RESPAWN_PERSIST");
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] respawn: no game image base"); return; }

    if (g_hospital) {
        InstallActionRewrite(base);
    } else {
        Log("[respawn] hospital action rewrite off (SCO_RESPAWN_HOSPITAL=0)");
    }

    if (g_probe) {
        uint8_t* const isReady = base + kIsReadyRva;
        if (BytesEqual(isReady, kIsReadyPrologue, sizeof(kIsReadyPrologue)) &&
            HookFunction(isReady, sizeof(kIsReadyPrologue), reinterpret_cast<void*>(&Hook_IsReadyToSpawn),
                         reinterpret_cast<void**>(&g_isReady)))
            Log("[+] respawn: probe IsReadyToSpawn (0x%llX)",
                static_cast<unsigned long long>(kIsReadyRva));
        else
            Log("[!] respawn: IsReadyToSpawn probe not installed");

        uint8_t* const fin = base + kFinalizeThunkRva;
        if (BytesEqual(fin, kFinalizePrologue, sizeof(kFinalizePrologue)) &&
            HookFunction(fin, sizeof(kFinalizePrologue), reinterpret_cast<void*>(&Hook_RespawnFinalize),
                         reinterpret_cast<void**>(&g_finalize)))
            Log("[+] respawn: probe finalize thunk (0x%llX)",
                static_cast<unsigned long long>(kFinalizeThunkRva));
        else
            Log("[!] respawn: finalize thunk probe not installed");
    }

    if (g_persist) PersistStartup();
    Log("[respawn] installed: hospital=%d cvars=%d probe=%d persist=%d",
        g_hospital ? 1 : 0, g_cvars ? 1 : 0, g_probe ? 1 : 0, g_persist ? 1 : 0);
}

void RespawnOfflineTick() {
    if (g_hospital && g_hskRewrites) {
        const LONG now = *g_hskRewrites;
        if (now != g_hskLogged) {
            g_hskLogged = now;
            Log("[respawn] HandleSpawnKilled action %u -> 7 (Hospital) (rewrites so far: %ld)",
                g_hskOrigAction ? static_cast<unsigned>(*g_hskOrigAction) : 0u, now);
        }
    }
    if (g_cvars) CvarTick();
    if (g_persist && g_readySeen > 0) PersistOnReady();
}
