// D2 fix: force the entity-graph scope argument, leave the request untouched.
#include "hooks.h"
#include "common.h"

namespace {

constexpr uintptr_t kScopeCheckRva = 0x0ED9A80;   // sub_140ED9A80
constexpr uint8_t   kPrologue[]    = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10};
constexpr size_t    kStolen        = 7;           // mov rax,rsp | mov [rax+10h],rbx
constexpr int       kScopeGlobal   = 2;

using ScopeCheckFn = void(__fastcall*)(__int64, int, void*);

ScopeCheckFn  g_origScopeCheck = nullptr;
volatile LONG g_d2Patched      = 0;
bool          g_d2Installed    = false;

void __fastcall Hook_ScopeCheck(__int64 a1, int scope, void* request) {
    if (scope != kScopeGlobal) {
        if (InterlockedIncrement(&g_d2Patched) <= 8)
            Log("[Fix] D2 scope %d -> %d (request=0x%p)",
                scope, kScopeGlobal, request);
        scope = kScopeGlobal;
    }
    if (g_origScopeCheck) g_origScopeCheck(a1, scope, request);
}

}  // namespace

void InstallD2ScopeFix() {
    if (g_d2Installed) return;

    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] D2 scope fix: no game image base"); return; }

    uint8_t* target = base + kScopeCheckRva;
    if (memcmp(target, kPrologue, sizeof(kPrologue)) != 0) {
        Log("[!] D2 scope fix: prologue mismatch at 0x%p (RVA 0x%llX) - not installed",
            static_cast<void*>(target), static_cast<unsigned long long>(kScopeCheckRva));
        return;
    }

    if (!HookFunction(target, kStolen, reinterpret_cast<void*>(&Hook_ScopeCheck),
                      reinterpret_cast<void**>(&g_origScopeCheck))) {
        Log("[!] D2 scope fix: detour install failed at 0x%p", static_cast<void*>(target));
        return;
    }

    g_d2Installed = true;
    Log("[Fix] D2 scope fix installed at 0x%p (RVA 0x%llX, stolen %llu)",
        static_cast<void*>(target), static_cast<unsigned long long>(kScopeCheckRva),
        static_cast<unsigned long long>(kStolen));
}
