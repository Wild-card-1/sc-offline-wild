// ---------------------------------------------------------------------------------------------
// Read-only probe: does the stow target entity actually carry an InventoryContainerComponent?
//
// Why: sub_1443C6940 (the single stow worker, RVA 0x43C6940) routes to snapshot vs persistence with
// six exits, and the one we keep hitting is the FIRST, before any of the four `jcc 43C700F` policy
// exits in stow_gate_fix.cpp:
//
//   43C69D2  mov  rbx, [rbp+var_178]      ; entity id resolved from the inventory id string
//   43C69DB  and  rbx, 0FFFFF_FFFF_FFFFh  ; strip the generation bits
//   43C69DE  mov  rax, [rbx]              ; entity vtable (so the entity object exists)
//   43C69E1  mov  rsi, [rax+390h]         ; IEntity::GetComponent-by-typeIndex
//   43C69E8  movzx eax, cs:word_149C40488 ; cached typeIndex of "InventoryContainerComponent"
//   43C6A22  mov  rcx, rbx
//   43C6A25  call rsi
//   43C6A27  mov  rbx, [rax]              ; <-- probe lands here: [rax] is the component pointer
//   43C6A2A  test rbx, rbx
//   43C6A2D  jz   43C700F                ; component == 0 -> persistence (needs a real server)
//
// The entity object resolves and its vtable is readable, so this is not "no entity": the question is
// only whether the component slot is null. That is a runtime fact; static analysis cannot answer it
// (AddCreateInventories 0xDEA560 only writes entity-graph records - ownerId at +224, branch at +232,
// capacity at +236, locationId at +240, type string at +208 - and never creates a component, so
// "create the inventory record" is not the same thing as "give the entity a container").
//
// Mechanism: the two displaced instructions are `48 8B 18 48 85 DB` (mov rbx,[rax]; test rbx,rbx) -
// six bytes, no RIP-relative operand, no branch - so a mid-function detour here relocates cleanly.
// A plain C detour would NOT: at this point the worker has already run its prologue (rsp =
// entry-2D8h), so pushing a return address into the frame would corrupt the function's locals and
// the epilogue would unwind through our stack. Instead we emit a real stub in fresh executable
// memory that (a) saves the volatile registers, (b) calls the logger with (slot, entity), (c)
// restores everything, (d) re-executes the two displaced instructions, and (e) tail-jumps to
// 43C6A2D with the flags from `test` still live - which is exactly what the `jz` consumes.
//
// Nothing about the game's behaviour changes: the stub performs the same two instructions and
// continues at the same place with the same registers and flags. The only observable difference is
// the log line, which reports the entity pointer, its vtable, the component slot and the component
// pointer, plus the cached typeIndex (0xFFFF would mean "not resolved yet").
//
// Switch: SCO_STOW_PROBE=0 skips the patch entirely.
// ---------------------------------------------------------------------------------------------
#include "common.h"

namespace {

// 43C6A27  mov rbx,[rax]; test rbx,rbx   -> replaced by `E9 rel32` + nop
constexpr uintptr_t kSiteRva  = 0x43C6A27;
// 43C6A2D  jz 43C700F                   -> where the stub resumes (flags from `test` still needed)
constexpr uintptr_t kResumeRva = 0x43C6A2D;
// word_149C40488 - cached typeIndex of "InventoryContainerComponent" (0xFFFF = not resolved yet)
constexpr uintptr_t kTypeIndexRva = 0x9C40488;

constexpr uint8_t kExpect[6] = { 0x48, 0x8B, 0x18, 0x48, 0x85, 0xDB };

uintptr_t      g_base  = 0;
volatile LONG  g_hits  = 0;
bool           g_done  = false;

// Runs on whatever thread performs a stow, inside the worker's frame. Must not touch rbx (the stub
// re-executes `mov rbx,[rax]` afterwards) and must not let an exception escape into game code.
void __fastcall StowTargetProbe(void* slot, uint64_t entity) {
    const LONG n = InterlockedIncrement(&g_hits);
    if (n > 64 && (n % 64) != 0) return;   // first 64, then a heartbeat every 64
    void*    component = nullptr;
    uint64_t vtbl      = 0;
    __try {
        component = *reinterpret_cast<void**>(slot);   // == the value `mov rbx,[rax]` would load
        vtbl      = Rd<uint64_t>(static_cast<uintptr_t>(entity));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        component = reinterpret_cast<void*>(static_cast<uintptr_t>(-1));
    }
    unsigned typeIndex = 0;
    if (g_base) typeIndex = Rd<unsigned short>(g_base + kTypeIndexRva);
    Log("[probe] stow target #%ld entity=0x%llx vtbl=0x%llx slot=0x%p component=0x%p typeIndex=0x%04x",
        static_cast<long>(n), static_cast<unsigned long long>(entity),
        static_cast<unsigned long long>(vtbl), slot, component, typeIndex);
}

// Emits the stub described in the header comment.
uint8_t* BuildStub(void* mem, uint8_t* resume) {
    uint8_t* p = static_cast<uint8_t*>(mem);
    size_t   i = 0;
    const uint64_t logger = reinterpret_cast<uint64_t>(&StowTargetProbe);
    const uint64_t back   = reinterpret_cast<uint64_t>(resume);
    auto emit = [&](const uint8_t* b, size_t n) { memcpy(p + i, b, n); i += n; };

    // save volatiles; r12 is only used as the stack anchor and is restored by `pop r12`
    const uint8_t save[] = { 0x50, 0x51, 0x52,               // push rax / rcx / rdx
                             0x41, 0x50, 0x41, 0x51,         // push r8 / r9
                             0x41, 0x52, 0x41, 0x53,         // push r10 / r11
                             0x41, 0x54 };                   // push r12
    emit(save, sizeof(save));
    const uint8_t anchor[] = { 0x4C, 0x8B, 0xE4,             // mov r12, rsp
                               0x48, 0x83, 0xE4, 0xF0,       // and rsp, -16
                               0x48, 0x83, 0xEC, 0x20 };     // sub rsp, 32 (shadow space)
    emit(anchor, sizeof(anchor));
    const uint8_t args[] = { 0x48, 0x8B, 0xC8,               // mov rcx, rax  (slot)
                             0x48, 0x8B, 0xD3 };             // mov rdx, rbx  (entity)
    emit(args, sizeof(args));
    const uint8_t movCall[] = { 0x48, 0xB8 };                // mov rax, imm64
    emit(movCall, sizeof(movCall));
    emit(reinterpret_cast<const uint8_t*>(&logger), 8);
    const uint8_t callRax[] = { 0xFF, 0xD0 };                // call rax
    emit(callRax, sizeof(callRax));
    const uint8_t unwind[] = { 0x4C, 0x89, 0xE4,             // mov rsp, r12
                               0x41, 0x5C,                   // pop r12
                               0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58,  // pop r11..r8
                               0x5A, 0x59, 0x58 };           // pop rdx / rcx / rax
    emit(unwind, sizeof(unwind));
    // the displaced instructions, re-executed verbatim; `test` leaves ZF for the jz at the resume
    const uint8_t displaced[] = { 0x48, 0x8B, 0x18, 0x48, 0x85, 0xDB };
    emit(displaced, sizeof(displaced));
    emit(movCall, sizeof(movCall));                          // mov rax, imm64 (resume)
    emit(reinterpret_cast<const uint8_t*>(&back), 8);
    const uint8_t jmpRax[] = { 0xFF, 0xE0 };                 // jmp rax (flags untouched)
    emit(jmpRax, sizeof(jmpRax));
    return p;
}

void* AllocNear(uint8_t* base) {
    static const uintptr_t kHints[] = { 0x08000000ull, 0x0A000000ull, 0x04000000ull,
                                        0x10000000ull, 0x14000000ull };
    for (uintptr_t off : kHints) {
        void* p = VirtualAlloc(base + off, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (p) return p;
    }
    return VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
}

}  // namespace

// Installs the read-only probe. Never changes stow behaviour: the two displaced instructions and the
// flags feeding the following `jz` are reproduced exactly by the stub.
void InstallStowComponentProbe() {
    if (g_done) return;
    wchar_t off[8] = {};
    if (GetEnvironmentVariableW(L"SCO_STOW_PROBE", off, 8) != 0 && off[0] == L'0') {
        Log("[probe] stow component probe: disabled by SCO_STOW_PROBE=0");
        return;
    }
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] stow component probe: no game image base"); return; }
    g_base = reinterpret_cast<uintptr_t>(base);

    uint8_t* site = base + kSiteRva;
    if (memcmp(site, kExpect, sizeof(kExpect)) != 0) {
        char got[24] = "";
        for (size_t k = 0; k < sizeof(kExpect); ++k)
            snprintf(got + 3 * k, sizeof(got) - 3 * k, "%02X ", site[k]);
        Log("[!] stow component probe: pattern mismatch at 0x%p (got %s) - skipped",
            static_cast<void*>(site), got);
        return;
    }

    uint8_t* resume = base + kResumeRva;
    void* mem = AllocNear(base);
    if (!mem) { Log("[!] stow component probe: no executable memory for the stub"); return; }
    uint8_t* stub = BuildStub(mem, resume);

    const intptr_t delta = reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(site + 5);
    if (delta > 0x7FFFFFFF || delta < -0x7FFFFFFF) {
        Log("[!] stow component probe: stub 0x%p out of reach of 0x%p - skipped",
            static_cast<void*>(stub), static_cast<void*>(site));
        VirtualFree(mem, 0, MEM_RELEASE);
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), mem, 0x1000);

    uint8_t patch[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
    const int32_t rel = static_cast<int32_t>(delta);
    memcpy(patch + 1, &rel, 4);
    DWORD err = 0;
    if (!WriteCode(site, patch, sizeof(patch), err)) {
        Log("[!] stow component probe: write failed (%lu) at 0x%p", err, static_cast<void*>(site));
        VirtualFree(mem, 0, MEM_RELEASE);
        return;
    }
    g_done = true;
    Log("[+] stow component probe installed: 0x%p -> stub 0x%p (resume 0x%p, read-only)",
        static_cast<void*>(site), static_cast<void*>(stub), static_cast<void*>(resume));
}
