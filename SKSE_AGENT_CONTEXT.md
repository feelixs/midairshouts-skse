# SKSE Plugin Development — Agent Context

This document captures the toolchain, patterns, and hard-won knowledge from building NOFF (No Offensive Friendly Fire) for Skyrim AE 1.6.1170. Use it as the starting context for any new SKSE plugin project.

---

## Environment

- **Target**: Skyrim AE 1.6.1170 (Steam)
- **Framework**: CommonLibSSE-NG
- **Build**: CMake + MSVC (Visual Studio), builds to `build/noff.dll`
- **Platform**: Windows (WSL2 for editing, native Windows for building/running)
- **Log output**: `%USERPROFILE%\Documents\My Games\Skyrim Special Edition\SKSE\<plugin>.log`
- **Plugin install**: `Data\SKSE\Plugins\<plugin>.dll` + `<plugin>.json`

---

## Project Structure

```
CMakeLists.txt          — build definition, contains VERSION x.y.z
src/
  pch.h                 — precompiled header, include STL headers here
  main.cpp              — all plugin logic
build/                  — cmake output (gitignored)
Data/                   — staging area for zip packaging (gitignored)
build.bat               — runs cmake --build
zipup.bat               — packages build/ into NOFF-v{version}.zip
```

`pch.h` must include any STL headers used in `main.cpp` (e.g. `<unordered_map>`, `<unordered_set>`). Forgetting this causes C2039 build errors.

---

## Hook Patterns

### vtable hook (`write_vfunc`)

Used when you want to intercept a virtual function on a class. Patch the same slot on all relevant vtables (Actor, Character, PlayerCharacter etc.).

```cpp
struct MyHook {
    static ReturnType thunk(ThisType* a_this, Args...) {
        // your logic
        return func(a_this, args...);  // call original
    }
    static inline REL::Relocation<decltype(thunk)> func;

    static void Install() {
        REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_Actor[0] };
        func = vtbl.write_vfunc(slotIndex, thunk);
        // patch Character and PlayerCharacter too if needed
    }
};
```

### call-site hook (`write_call<5>`)

Used when you want to intercept a specific call instruction at a known offset. Requires AE-specific offset verification in Ghidra. Each hook consumes **14 bytes** of trampoline space.

```cpp
struct MyHook {
    static void thunk(Args...) {
        // your logic
        return func(args...);  // call original
    }
    static inline REL::Relocation<decltype(thunk)> func;

    static void Install() {
        if (!REL::Module::IsAE()) {
            logger::warn("NOFF: MyHook requires AE — skipped");
            return;
        }
        REL::Relocation<std::uintptr_t> target{ REL::Offset(0xOFFSET) };
        func = SKSE::GetTrampoline().write_call<5>(target.address(),
            reinterpret_cast<std::uintptr_t>(thunk));
        logger::info("NOFF: MyHook installed at {:08X}", 0xOFFSETu);
    }
};
```

Allocate trampoline before installing hooks:
```cpp
SKSE::AllocTrampoline(14 * N);  // N = number of write_call<5> hooks
```

### Entry-point hook (`write_branch<5>`)

To hook a function at its entry point (jmp instead of call), use `write_branch<5>` with the same pattern.

---

## AE Offset Discovery (Ghidra Workflow)

1. Load `SkyrimSE.exe` in Ghidra.
2. Ghidra base address: `0x140000000`. Subtract this to get the offset for `REL::Offset(...)`.
3. Save decompiled functions to `dev/decomp/` for reference. The user will find these using Ghidra - you should instruct them which functions to look at (they will use the `G` hotkey).
4. Use x64dbg to verify offsets at runtime. Attach to SkyrimSE.exe while its running (direct user to do this and work with them, guiding them through what you need them to do).
5. `REL::Offset(x)` = actual VA minus `0x140000000`.

**x64dbg tips for the user:**
- Navigate to address: `Ctrl+G` → type `SkyrimSE.exe+OFFSET`
- Hardware breakpoint: right-click instruction → Breakpoint → Hardware → Execute
- Follow pointer in dump to inspect vtables and object fields
- Use Memory Map tab to identify which DLL owns an address

---

## CommonLibSSE-NG Patterns

### TESShout word-combo spells

Shout SpellItems have type `kVoicePower`. To get the parent shout name:

```cpp
if (spell->data.spellType == RE::MagicSystem::SpellType::kVoicePower) {
    for (auto* shout : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESShout>()) {
        for (auto& variation : shout->variations) {  // NOT shout->words
            if (variation.spell == spell) return shout->GetName();
        }
    }
}
```

### HUD notification

```cpp
RE::DebugNotification("Your message here", nullptr, true);
// third param = cancelIfAlreadyQueued
```

### FormID lookup

```cpp
auto* form = RE::TESForm::LookupByID(formID);
auto* typed = skyrim_cast<RE::TargetType*>(form);
```

---

## Debugging Approach

1. **Enable trace logging** during development: `log->set_level(spdlog::level::trace)`. Switch to `info` for production.
2. **Add passthrough trace logs** to every hook immediately — log what the hook sees before any decision logic. This makes it clear what's firing and when.
3. **Check the log** (`%USERPROFILE%\Documents\My Games\Skyrim Special Edition\SKSE\<plugin>.log`) after in-game testing.
4. **Use Ghidra + x64dbg together**: Ghidra for static analysis, x64dbg for runtime verification of addresses and register values.
5. **If you want to use Ghidra yoursself**: Modify ./dev/scripts/ghidra-script-midair.py and direct the user to run it inside Ghidra.
---

## Plugin Entry Point

```cpp
SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    InitLogger();

    const auto* plugin = SKSE::PluginDeclaration::GetSingleton();
    logger::info("{} v{} loading", plugin->GetName(), plugin->GetVersion());

    SKSE::AllocTrampoline(14 * N);

    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            MyHook::Install();
        }
    });

    return true;
}
```
