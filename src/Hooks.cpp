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

void LogStaticChange(RE::TESObjectREFR* a_ref, const char* a_action) {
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

    logger::info("{} ref={:08X} baseType={} static=true thread={} lightsWithin1000={}",
        a_action, a_ref->GetFormID(), Manager::FormTypeName(type),
        GetCurrentThreadId(), count);

    Manager::MarkNearbyDirty(a_ref, true);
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
    Manager::g_queue.Push(EventKind::Remove, light);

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
        logger::info("AddLight ptr={:x} ref=00000000 lighFormId={:08X} flags={:X} runtime={} thread={} arrival={} cell={:08X}",
            reinterpret_cast<std::uintptr_t>(a_light),
            overlay->lighFormId,
            overlay->flags,
            runtime ? "true" : "false",
            GetCurrentThreadId(),
            ArrivalText(),
            Manager::g_cellState.CellID());

        if (runtime && !Manager::g_registry.Contains(a_light)) {
            Manager::Entry entry{};
            entry.refFormID = overlay->lighFormId;
            entry.position = a_light->world.translate;
            entry.radius = overlay->radius;
            entry.cellID = Manager::g_cellState.CellID();
            entry.firstSeen = Manager::NowMs();
            if (a_light->world.translate.x == 0.0f && a_light->world.translate.y == 0.0f && a_light->world.translate.z == 0.0f) {
                logger::info("AddLight runtime zero position ptr={:x} thread={}",
                    reinterpret_cast<std::uintptr_t>(a_light), GetCurrentThreadId());
            }
            const bool registered = Manager::g_registry.Register(a_light, std::move(entry));
            logger::info("AddLight runtime registered ptr={:x} registered={} thread={}",
                reinterpret_cast<std::uintptr_t>(a_light),
                registered ? "true" : "false",
                GetCurrentThreadId());
        }

        Manager::g_queue.Push(EventKind::Add, a_light);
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

        if (bit18 && !excluded && !Manager::g_registry.Contains(light)) {
            Manager::Entry entry{};
            entry.refFormID = a_ref->GetFormID();
            entry.position = a_ref->GetPosition();
            entry.radius = static_cast<float>(a_ligh->data.radius);
            entry.cellID = Manager::g_cellState.CellID();
            entry.firstSeen = Manager::NowMs();
            const bool registered = Manager::g_registry.Register(light, std::move(entry));
            logger::info("CreatePointLight registered ptr={:x} ligh={:08X} ref={:08X} thread={} registrySize={} registered={}",
                reinterpret_cast<std::uintptr_t>(light),
                a_ligh->GetFormID(),
                a_ref->GetFormID(),
                GetCurrentThreadId(),
                Manager::g_registry.Size(),
                registered ? "true" : "false");
        }

        Manager::g_queue.Push(EventKind::Add, light);
    }

    return light;
}

void EnableHook(RE::TESObjectREFR* a_this) {
    LogStaticChange(a_this, "Enable");
    if (g_enableTrampoline != nullptr) {
        g_enableTrampoline(a_this);
    }
}

void DisableHook(RE::TESObjectREFR* a_this, bool a_disable) {
    LogStaticChange(a_this, a_disable ? "Disable" : "Enable");
    if (g_disableTrampoline != nullptr) {
        g_disableTrampoline(a_this, a_disable);
    }
}

} // namespace

namespace Hooks {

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
    if (GetModuleFileNameW(shaders, shadersPath, MAX_PATH) != 0) {
        const auto version = REL::GetFileVersion(std::wstring(shadersPath));
        logger::info("CommunityShaders loaded version={}",
            version ? version->string(".") : "unknown");
    } else {
        logger::info("CommunityShaders loaded (path unavailable)");
    }

    const auto moduleBase = REL::Module::get().base();
    const auto kRemoveLightCore = moduleBase + (0x1414A1250 - 0x140000000);
    const auto kAddLight = moduleBase + (0x1414A0940 - 0x140000000);
    const auto kCreatePointLight = moduleBase + (0x14026EC50 - 0x140000000);
    const auto kEnable = moduleBase + (0x1402EC2B0 - 0x140000000);
    const auto kDisable = moduleBase + (0x1402ECDA0 - 0x140000000);

    g_removeLightTrampoline = reinterpret_cast<RemoveLightCoreFn>(clib_utilsQTR::write_prologue_hook(kRemoveLightCore, &RemoveLightCoreHook));
    g_addLightTrampoline = reinterpret_cast<AddLightFn>(clib_utilsQTR::write_prologue_hook(kAddLight, &AddLightHook));
    g_createPointLightTrampoline = reinterpret_cast<CreatePointLightFn>(clib_utilsQTR::write_prologue_hook(kCreatePointLight, &CreatePointLightHook));
    g_enableTrampoline = reinterpret_cast<EnableFn>(clib_utilsQTR::write_prologue_hook(kEnable, &EnableHook));
    g_disableTrampoline = reinterpret_cast<DisableFn>(clib_utilsQTR::write_prologue_hook(kDisable, &DisableHook));

    const bool ok = g_removeLightTrampoline != nullptr && g_addLightTrampoline != nullptr &&
        g_createPointLightTrampoline != nullptr && g_enableTrampoline != nullptr && g_disableTrampoline != nullptr;

    logger::info("hooks installed remove={:x} add={:x} create={:x} enable={:x} disable={:x}",
        reinterpret_cast<std::uintptr_t>(g_removeLightTrampoline),
        reinterpret_cast<std::uintptr_t>(g_addLightTrampoline),
        reinterpret_cast<std::uintptr_t>(g_createPointLightTrampoline),
        reinterpret_cast<std::uintptr_t>(g_enableTrampoline),
        reinterpret_cast<std::uintptr_t>(g_disableTrampoline));

    if (ok) {
        installed.store(true);
    }
    return ok;
}

} // namespace Hooks