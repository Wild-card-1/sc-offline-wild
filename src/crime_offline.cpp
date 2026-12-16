// Offline crime gate (plan C).
//
// Why: with no authority service the client still builds a criminal record locally, and the
// respawn path reads it. CSCPlayerPUSpawningComponent::GoToHospital (0x1460356D0) calls
// CLawComponent::PlayerHasArrestCrime (vtable slot 1784 = 0x6F8, RVA 0x1AA8A80) and on true takes
// the prison branch: respawn action 5 -> SetRespawnAction -> LoadoutId 90 -> Prison_Default.xml
// (Game.log 2026-12-14 14:16:53: "Applying loadout [ID:90, .../Prison_Default.xml]", inventory
// 'Prison:0'). That is what turned a trespass fine into a prison respawn.
//
// Two hooks, both independent of the respawn module:
//   1. CLawComponent::PlayerHasArrestCrime (RVA 0x1AA8A80) -> always false.
//      Prologue stolen: 40 55 | 57 | 48 83 EC 68  (7 bytes, no RIP-relative operand).
//   2. SCEvt_Law_AddCrimes (RVA 0x1AC8750) -> dropped, so no crime record is ever created.
//      Prologue stolen: 40 53 | 48 83 EC 20  (6 bytes, no RIP-relative operand).
//
// The fines terminal (CEntityComponentCriminalRecordUIProvider::RmAuthorityPayFine) is left alone:
// it is an authority RMI and deferred.
#include "crime_offline.h"
#include "common.h"
#include "hooks.h"

namespace {

bool GateOn(const char* name) {
    char buf[16] = {};
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return true;
    return _stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0 && _stricmp(buf, "false") != 0;
}

// bool __fastcall CLawComponent::PlayerHasArrestCrime(const CLawComponent* this)
using HasArrestCrimeFn = bool(__fastcall*)(uintptr_t self);
constexpr uintptr_t kHasArrestCrimeRva = 0x1AA8A80;
constexpr uint8_t   kHasArrestCrimePrologue[7] = { 0x40, 0x55, 0x57, 0x48, 0x83, 0xEC, 0x68 };
HasArrestCrimeFn g_hasArrestCrime = nullptr;
volatile LONG    g_arrestCalls = 0;

bool __fastcall Hook_PlayerHasArrestCrime(uintptr_t self) {
    const LONG n = InterlockedIncrement(&g_arrestCalls);
    if (n <= 3 || (n % 200) == 0)
        Log("[crime] PlayerHasArrestCrime(self=0x%p) -> false (offline, call #%ld)",
            reinterpret_cast<void*>(self), n);
    return false;
}

// void __fastcall SCEvt_Law_AddCrimes(CLawComponent* this, SCEvt* evt)
using AddCrimesFn = void(__fastcall*)(uintptr_t self, void* evt);
constexpr uintptr_t kAddCrimesRva = 0x1AC8750;
constexpr uint8_t   kAddCrimesPrologue[6] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20 };
AddCrimesFn      g_addCrimes = nullptr;
volatile LONG    g_addCrimesDropped = 0;

void __fastcall Hook_LawAddCrimes(uintptr_t self, void* evt) {
    const LONG n = InterlockedIncrement(&g_addCrimesDropped);
    if (n <= 5 || (n % 50) == 0)
        Log("[crime] SCEvt_Law_AddCrimes(self=0x%p evt=0x%p) dropped (offline, #%ld)",
            reinterpret_cast<void*>(self), evt, n);
    // Deliberately no call through: the crime is never recorded.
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

}  // namespace

void InstallCrimeOffline() {
    if (!GateOn("SCO_CRIME_OFFLINE")) {
        Log("[crime] disabled (SCO_CRIME_OFFLINE=0)");
        return;
    }
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] crime: no game image base"); return; }

    const uint8_t* const arrest = base + kHasArrestCrimeRva;
    if (!BytesEqual(arrest, kHasArrestCrimePrologue, sizeof(kHasArrestCrimePrologue))) {
        Log("[!] crime: PlayerHasArrestCrime prologue mismatch at %p - not hooked", arrest);
    } else if (HookFunction(const_cast<uint8_t*>(arrest), sizeof(kHasArrestCrimePrologue),
                            reinterpret_cast<void*>(&Hook_PlayerHasArrestCrime),
                            reinterpret_cast<void**>(&g_hasArrestCrime))) {
        Log("[+] crime: CLawComponent::PlayerHasArrestCrime (0x%llX) -> always false",
            static_cast<unsigned long long>(kHasArrestCrimeRva));
    } else {
        Log("[!] crime: PlayerHasArrestCrime detour failed");
    }

    const uint8_t* const addCrimes = base + kAddCrimesRva;
    if (!BytesEqual(addCrimes, kAddCrimesPrologue, sizeof(kAddCrimesPrologue))) {
        Log("[!] crime: SCEvt_Law_AddCrimes prologue mismatch at %p - not hooked", addCrimes);
    } else if (HookFunction(const_cast<uint8_t*>(addCrimes), sizeof(kAddCrimesPrologue),
                            reinterpret_cast<void*>(&Hook_LawAddCrimes),
                            reinterpret_cast<void**>(&g_addCrimes))) {
        Log("[+] crime: SCEvt_Law_AddCrimes (0x%llX) -> dropped",
            static_cast<unsigned long long>(kAddCrimesRva));
    } else {
        Log("[!] crime: SCEvt_Law_AddCrimes detour failed");
    }
}
