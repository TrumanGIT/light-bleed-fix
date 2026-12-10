#include "Hooks.h"

#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>

#include "Manager.h"
#include "Overlay.h"
#include "clibqtrutils/hooks.h"

namespace {

Hooks::RemoveLightCoreFn g_removeLightTrampoline = nullptr;
Hooks::AddLightFn g_addLightTrampoline = nullptr;
Hooks::CreatePointLightFn g_createPointLightTrampoline = nullptr;
Hooks::EnableFn g_enableTrampoline = nullptr;
Hooks::DisableFn g_disableTrampoline = nullptr;

using DisableCallerFn = void (*)(void* a_this, void* a_params);
using DisableNoWaitFn = void (*)(void* a_this, bool a_disable);
DisableCallerFn g_disableCallerTrampoline = nullptr;
DisableNoWaitFn g_disableNoWaitTrampoline = nullptr;
inline thread_local bool g_inDisableHook = false;

struct ScopedDisableGuard {
    explicit ScopedDisableGuard(bool& a_flag) noexcept : flag(a_flag) { flag = true; }
    ~ScopedDisableGuard() noexcept { flag = false; }
    ScopedDisableGuard(const ScopedDisableGuard&) = delete;
    ScopedDisableGuard& operator=(const ScopedDisableGuard&) = delete;
    bool& flag;
};

std::string ExclusionWhy(std::uint32_t a_flags, bool a_bit18) {
    std::string why;
    if (!a_bit18) {
        why += "bit18 clear";
    }

    const auto exclusions = a_flags & ((1u << 2) | (1u << 10) | (1u << 11) | (1u << 12));
    if (exclusions != 0) {
        if (!why.empty()) {
            why += "; ";
        }
        why += "exclusions=";
        if ((a_flags & (1u << 2)) != 0) {
            why += "negative";
        }
        if ((a_flags & (1u << 10)) != 0) {
            why += ",spotShadow";
        }
        if ((a_flags & (1u << 11)) != 0) {
            why += ",hemiShadow";
        }
        if ((a_flags & (1u << 12)) != 0) {
            why += ",omniShadow";
        }
    }

    if (why.empty()) {
        why = "ok";
    }
    return why;
}

std::string ArrivalText() {
    const auto ms = Manager::g_cellState.MsSinceEnter();
    return ms < 0 ? std::string("no cell enter") : std::to_string(ms);
}

const char* BaseTypeName(RE::TESObjectREFR* a_ref) {
    if (a_ref == nullptr) {
        return "null";
    }
    auto* base = a_ref->GetBaseObject();
    const auto type = base != nullptr ? base->GetFormType() : RE::FormType::None;
    return Manager::FormTypeName(type);
}

void LogStaticChange(RE::TESObjectREFR* a_ref, const char* a_action, const char* a_extra = nullptr) {
    if (a_ref == nullptr) {
        return;
    }

    auto* base = a_ref->GetBaseObject();
    const auto type = base != nullptr ? base->GetFormType() : RE::FormType::None;
    if (type != RE::FormType::Static) {
        return;
    }

    const auto count = Manager::CountWithin(a_ref->GetPosition(), 1000.0f);
    if (count == 0) {
        return;
    }

    logger::info("{} ref={:08X} baseType={} static=true thread={} lightsWithin1000={}{}",
        a_action, a_ref->GetFormID(), Manager::FormTypeName(type),
        GetCurrentThreadId(), count, a_extra != nullptr ? a_extra : "");
}

std::uint64_t RemoveLightCoreHook(void* a_this, const RE::NiPointer<RE::BSLight>* a_entry, void* a_lockOwner, void* a_lockIndex, std::int32_t a_flags) {
    RE::NiLight* light = nullptr;
    if (a_entry != nullptr && *a_entry != nullptr) {
        if (auto* bsLight = (*a_entry).get()) {
            light = bsLight->light.get();
        }
    }

    const bool wasRegistered = light != nullptr && Manager::g_registry.Erase(light);
    logger::info("RemoveLight ptr={:x} registered={} thread={} registrySize={}",
        reinterpret_cast<std::uintptr_t>(light),
        wasRegistered ? "true" : "false",
        GetCurrentThreadId(),
        Manager::g_registry.Size());

    if (wasRegistered) {
        Manager::g_renderQueue.Push(Manager::EventKind::Release, light);
    }

    if (g_removeLightTrampoline == nullptr) {
        return 0;
    }
    return g_removeLightTrampoline(a_this, a_entry, a_lockOwner, a_lockIndex, a_flags);
}

RE::BSLight* AddLightHook(void* a_this, RE::NiLight* a_light, const void* a_params) {
    RE::BSLight* result = g_addLightTrampoline != nullptr ? g_addLightTrampoline(a_this, a_light, a_params) : nullptr;

    if (a_light != nullptr) {
        auto* overlay = LBF::GetOverlay(a_light);
        const bool runtime = LBF::IsRuntimeFlagged(a_light);
        logger::info("AddLight ptr={:x} bslight={:x} refcount={} ref=00000000 lighFormId={:08X} flags={:X} runtime={} thread={} arrival={} cell={:08X}",
            reinterpret_cast<std::uintptr_t>(a_light),
            reinterpret_cast<std::uintptr_t>(result),
            a_light->GetRefCount(),
            overlay->lighFormId,
            overlay->flags,
            runtime ? "true" : "false",
            GetCurrentThreadId(),
            ArrivalText(),
            Manager::g_cellState.CellID());

        if (runtime) {
            Manager::Entry entry{};
            entry.refFormID = overlay->lighFormId;
            entry.position = a_light->world.translate;
            entry.radius = overlay->radius;
            entry.cellID = Manager::g_registry.CellID(a_light);
            entry.firstSeen = Manager::NowMs();
            if (a_light->world.translate.x == 0.0f && a_light->world.translate.y == 0.0f && a_light->world.translate.z == 0.0f) {
                logger::info("AddLight runtime zero position ptr={:x} thread={}",
                    reinterpret_cast<std::uintptr_t>(a_light), GetCurrentThreadId());
            }
            if (Manager::g_registry.Contains(a_light)) {
                Manager::g_registry.Upsert(a_light, std::move(entry));
            } else {
                const bool registered = Manager::g_registry.Register(a_light, std::move(entry));
                logger::info("AddLight runtime registered ptr={:x} registered={} thread={}",
                    reinterpret_cast<std::uintptr_t>(a_light),
                    registered ? "true" : "false",
                    GetCurrentThreadId());
            }
        }
    }

    return result;
}

RE::NiLight* CreatePointLightHook(RE::TESObjectLIGH* a_ligh, RE::TESObjectREFR* a_ref, void* a_root, bool a_b4, bool a_b5, bool a_b6) {
    RE::NiLight* light = g_createPointLightTrampoline != nullptr
        ? g_createPointLightTrampoline(a_ligh, a_ref, a_root, a_b4, a_b5, a_b6)
        : nullptr;

    if (a_ligh != nullptr && a_ref != nullptr && light != nullptr) {
        const auto flags = a_ligh->data.flags.underlying();
        const bool bit18 = (flags & (1u << 18)) != 0;
        const bool excluded = (flags & ((1u << 2) | (1u << 10) | (1u << 11) | (1u << 12))) != 0;
        const auto why = ExclusionWhy(flags, bit18);
        const bool overlayInit = LBF::IsOverlayInitialised(light);

        logger::info("CreatePointLight ligh={:08X} ref={:08X} flags={:X} bit18={} excluded={} why={} thread={} overlayInit={} arrival={} cell={:08X}",
            a_ligh->GetFormID(),
            a_ref->GetFormID(),
            flags,
            bit18 ? "true" : "false",
            excluded ? "true" : "false",
            why,
            GetCurrentThreadId(),
            overlayInit ? "true" : "false",
            ArrivalText(),
            Manager::g_cellState.CellID());

        const bool flagged = bit18 && !excluded;
        if (flagged) {
            Manager::Entry entry{};
            entry.refFormID = a_ref->GetFormID();
            entry.lighFormID = a_ligh->GetFormID();
            entry.position = a_ref->GetPosition();
            entry.radius = static_cast<float>(a_ligh->data.radius);
            if (auto* cell = a_ref->GetParentCell()) {
                entry.cellID = cell->GetFormID();
            }
            entry.firstSeen = Manager::NowMs();
            if (Manager::g_registry.Contains(light)) {
                Manager::g_registry.Upsert(light, std::move(entry));
            } else {
                const bool registered = Manager::g_registry.Register(light, std::move(entry));
                logger::info("CreatePointLight registered ptr={:x} ligh={:08X} ref={:08X} thread={} registrySize={} registered={}",
                    reinterpret_cast<std::uintptr_t>(light),
                    a_ligh->GetFormID(),
                    a_ref->GetFormID(),
                    GetCurrentThreadId(),
                    Manager::g_registry.Size(),
                    registered ? "true" : "false");
            }
        } else if (Manager::g_registry.Contains(light)) {
            logger::info("CreatePointLight not flagged, erasing registered ptr={:x} ref={:08X}",
                reinterpret_cast<std::uintptr_t>(light),
                a_ref->GetFormID());
            Manager::g_registry.Erase(light);
            Manager::g_renderQueue.Push(Manager::EventKind::Release, light);
        }
    }

    return light;
}

void EnableHook(RE::TESObjectREFR* a_this, bool a_resetInventory) {
    LogStaticChange(a_this, "Enable", a_resetInventory ? " resetInventory=true" : " resetInventory=false");
    if (g_enableTrampoline != nullptr) {
        g_enableTrampoline(a_this, a_resetInventory);
    }
}

void DisableHook(RE::TESObjectREFR* a_this) {
    if (g_inDisableHook) {
        if (g_disableTrampoline != nullptr) {
            g_disableTrampoline(a_this);
        }
        return;
    }

    ScopedDisableGuard guard{ g_inDisableHook };
    LogStaticChange(a_this, "Disable");
    if (g_disableTrampoline != nullptr) {
        g_disableTrampoline(a_this);
    }
}

void DisableCallerHook(void* a_this, void* a_params) {
     auto* ref = static_cast<RE::TESObjectREFR*>(a_this);
    const auto* params = static_cast<const std::uint8_t*>(a_params);
    const auto flags = params != nullptr ? *reinterpret_cast<const std::uint32_t*>(params + 0x44) : 0u;
    const auto extra = params != nullptr ? static_cast<unsigned>(params[0x48]) : 0u;
    logger::info("DisableCaller ref={:08X} baseType={} flags={:08X} extra={:02X} thread={}",
        ref != nullptr ? ref->GetFormID() : 0u,
        BaseTypeName(ref),
        flags,
        extra,
        GetCurrentThreadId());

    if ((flags & 0x8000020) != 0 && ((extra >> 2) & 1) == 0) {
        const auto disable = (~((flags >> 5) & 1)) & 1;
        LogStaticChange(ref, disable ? "Disable" : "Enable");
    }
    if (g_disableCallerTrampoline != nullptr) {
        g_disableCallerTrampoline(a_this, a_params);
    }
}

void DisableNoWaitHook(void* a_this, bool a_disable) {
     auto* ref = static_cast<RE::TESObjectREFR*>(a_this);
    logger::info("DisableNoWait ref={:08X} baseType={} disable={} thread={}",
        ref != nullptr ? ref->GetFormID() : 0u,
        BaseTypeName(ref),
        a_disable ? "true" : "false",
        GetCurrentThreadId());
    if (a_disable) {
        LogStaticChange(ref, "Disable");
    }
    if (g_disableNoWaitTrampoline != nullptr) {
        g_disableNoWaitTrampoline(a_this, a_disable);
    }
}

} // namespace

namespace Hooks {

void PlayerCharacter_Update::thunk(RE::PlayerCharacter* player, float delta)
{
    func(player, delta);

    if (!player) {
        static bool warned = false;
        if (!warned) { logger::warn("PlayerUpdate: player is null"); warned = true; }
        return;
    }

    static bool first = true;
    if (first) { logger::info("PlayerUpdate tid={}", GetCurrentThreadId()); first = false; }

    LightBleedFix::OnGameFrame(delta);
}

void PlayerCharacter_Update::Install()
{
    func = REL::Relocation<std::uintptr_t>(RE::PlayerCharacter::VTABLE[0])
        .write_vfunc(0xAD, thunk);
    logger::info("PlayerCharacter::Update hook installed");
}


void BSLightingShader_SetupGeometry::thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags) {
    func(a_this, a_pass, a_flags);
    Manager::g_cubeDepthMap.BindForLighting();
}

void BSLightingShader_SetupGeometry::Install() {
    func = REL::Relocation<std::uintptr_t>(RE::VTABLE_BSLightingShader[0]).write_vfunc(0x6, thunk);
    logger::info("BSLightingShader::SetupGeometry hook installed");
}

bool Install() {
    static std::atomic<bool> installed{ false };
    if (installed.load()) {
        return true;
    }

    logger::info("runtime version={}", Manager::g_runtimeVersion.string("."));
    if (Manager::g_runtimeVersion != REL::Version{ 1, 6, 1170, 0 }) {
        logger::error("unsupported runtime {} (expected 1.6.1170); not installing hooks",
            Manager::g_runtimeVersion.string("."));
        return false;
    }

    HMODULE shaders = GetModuleHandleA("CommunityShaders.dll");
    if (shaders == nullptr) {
        logger::error("CommunityShaders.dll is not loaded; not installing hooks or starting worker");
        return false;
    }

    wchar_t shadersPath[MAX_PATH]{};
    REL::Version shadersVersion{};
    bool shadersVersionKnown = false;
    if (GetModuleFileNameW(shaders, shadersPath, MAX_PATH) != 0) {
        const auto version = REL::GetFileVersion(std::wstring(shadersPath));
        if (version) {
            shadersVersion = *version;
            shadersVersionKnown = true;
        }
        logger::info("CommunityShaders loaded version={}",
            version ? version->string(".") : "unknown");
    } else {
        logger::info("CommunityShaders loaded (path unavailable)");
    }
    if (!shadersVersionKnown || shadersVersion != REL::Version{ 1, 8, 4, 0 }) {
        logger::warn("shipped Lighting.hlsl targets CS 1.8.4.0");
    }

    const auto moduleBase = REL::Module::get().base();
    const auto kRemoveLightCore = moduleBase + (0x1414A1250 - 0x140000000);
    const auto kAddLight = moduleBase + (0x1414A0940 - 0x140000000);
    const auto kCreatePointLight = moduleBase + (0x14026EC50 - 0x140000000);
    const auto kEnable = moduleBase + (0x1402EC2B0 - 0x140000000);
    // 0x1402EC7E0 is TESObjectREFR::Disable(); 0x1402ECDA0 is ResetInventory(bool) and is not hooked.
    const auto kDisable = moduleBase + (0x1402EC7E0 - 0x140000000);

    g_removeLightTrampoline = reinterpret_cast<RemoveLightCoreFn>(clib_utilsQTR::write_prologue_hook(kRemoveLightCore, &RemoveLightCoreHook));
    g_addLightTrampoline = reinterpret_cast<AddLightFn>(clib_utilsQTR::write_prologue_hook(kAddLight, &AddLightHook));
    g_createPointLightTrampoline = reinterpret_cast<CreatePointLightFn>(clib_utilsQTR::write_prologue_hook(kCreatePointLight, &CreatePointLightHook));
    g_enableTrampoline = reinterpret_cast<EnableFn>(clib_utilsQTR::write_prologue_hook(kEnable, &EnableHook));
    g_disableTrampoline = reinterpret_cast<DisableFn>(clib_utilsQTR::write_prologue_hook(kDisable, &DisableHook));

    const auto kDisableCaller = moduleBase + (0x1402DAEE0 - 0x140000000);
    const auto kDisableNoWait = moduleBase + (0x140665EC0 - 0x140000000);
    g_disableCallerTrampoline = reinterpret_cast<DisableCallerFn>(clib_utilsQTR::write_prologue_hook(kDisableCaller, &DisableCallerHook));
    g_disableNoWaitTrampoline = reinterpret_cast<DisableNoWaitFn>(clib_utilsQTR::write_prologue_hook(kDisableNoWait, &DisableNoWaitHook));

    PlayerCharacter_Update::Install();
    BSLightingShader_SetupGeometry::Install();

    const bool ok = g_removeLightTrampoline != nullptr && g_addLightTrampoline != nullptr &&
        g_createPointLightTrampoline != nullptr && g_enableTrampoline != nullptr && g_disableTrampoline != nullptr &&
        g_disableCallerTrampoline != nullptr && g_disableNoWaitTrampoline != nullptr;

    logger::info("hooks installed remove={:x} add={:x} create={:x} enable={:x} disable={:x} disableCaller={:x} disableNoWait={:x}",
        reinterpret_cast<std::uintptr_t>(g_removeLightTrampoline),
        reinterpret_cast<std::uintptr_t>(g_addLightTrampoline),
        reinterpret_cast<std::uintptr_t>(g_createPointLightTrampoline),
        reinterpret_cast<std::uintptr_t>(g_enableTrampoline),
        reinterpret_cast<std::uintptr_t>(g_disableTrampoline),
        reinterpret_cast<std::uintptr_t>(g_disableCallerTrampoline),
        reinterpret_cast<std::uintptr_t>(g_disableNoWaitTrampoline));

    if (ok) {
        installed.store(true);
    }
    return ok;
}

} // namespace Hooks