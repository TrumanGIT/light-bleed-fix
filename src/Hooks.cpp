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

    inline thread_local bool g_inDisableHook = false;

    struct ScopedDisableGuard {
        explicit ScopedDisableGuard(bool& a_flag) noexcept : flag(a_flag) { flag = true; }
        ~ScopedDisableGuard() noexcept { flag = false; }
        ScopedDisableGuard(const ScopedDisableGuard&) = delete;
        ScopedDisableGuard& operator=(const ScopedDisableGuard&) = delete;
        bool& flag;
    };

    std::string ExclusionWhy(std::uint32_t a_flags, bool a_bleedFlag) {
        std::string why;
        if (!a_bleedFlag) {
            why += "bleedFix clear";
        }

        const auto exclusions = a_flags & LBF::kLighExcludeMask;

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

        Manager::MarkNearbyDirty(a_ref);

        const auto count = Manager::CountWithin(a_ref->GetPosition(), 1000.0f);
        if (count == 0) {
            return;
        }

        logger::info("{} ref={:08X} baseType={} static=true thread={} lightsWithin1000={}{}", a_action,
                     a_ref->GetFormID(), Manager::FormTypeName(type), GetCurrentThreadId(), count,
                     a_extra != nullptr ? a_extra : "");
    }

    template <class Hook>
    bool InstallDetour(REL::RelocationID a_id, const char* a_name) {
        const auto src = a_id.address();
        const auto original = clib_utilsQTR::write_prologue_hook(src, &Hook::thunk);
        if (original == 0) {
            logger::error("{} hook failed", a_name);
            return false;
        }
        Hook::func = original;
        logger::info("{} hook installed address={:x} original={:x}", a_name, src, original);
        return true;
    }

}  // namespace

namespace Hooks {

    std::uint64_t ShadowSceneNode_RemoveLight::thunk(RE::ShadowSceneNode* a_this,
                                                     const RE::NiPointer<RE::BSLight>* a_entry, void* a_lockOwner,
                                                     void* a_lockIndex, std::int32_t a_flags) {
        RE::NiLight* light = nullptr;
        if (a_entry != nullptr && *a_entry != nullptr) {
            if (auto* bsLight = (*a_entry).get()) {
                light = bsLight->light.get();
            }
        }

        const bool wasRegistered = light != nullptr && Manager::g_registry.Erase(light);
        logger::info("RemoveLight ptr={:x} registered={} thread={} registrySize={}",
                     reinterpret_cast<std::uintptr_t>(light), wasRegistered ? "true" : "false", GetCurrentThreadId(),
                     Manager::g_registry.Size());

        if (wasRegistered) {
            Manager::g_renderQueue.Push(Manager::EventKind::Release, light);
        }

        return func(a_this, a_entry, a_lockOwner, a_lockIndex, a_flags);
    }

    void ShadowSceneNode_RemoveLightRaw::thunk(RE::ShadowSceneNode* a_this, RE::NiLight* a_light) {
        const bool wasRegistered = a_light != nullptr && Manager::g_registry.Erase(a_light);
        logger::info("RemoveLight raw ptr={:x} registered={} thread={} registrySize={}",
                     reinterpret_cast<std::uintptr_t>(a_light), wasRegistered ? "true" : "false", GetCurrentThreadId(),
                     Manager::g_registry.Size());
        if (wasRegistered) {
            Manager::g_renderQueue.Push(Manager::EventKind::Release, a_light);
        }
        func(a_this, a_light);
    }

    bool ShadowSceneNode_RemoveLightRaw::Install() {
        return InstallDetour<ShadowSceneNode_RemoveLightRaw>(RELOCATION_ID(99697, 106331),
                                                             "ShadowSceneNode::RemoveLight(NiLight*)");
    }

    RE::BSLight* ShadowSceneNode_AddLight::thunk(RE::ShadowSceneNode* a_this, RE::NiLight* a_light,
                                                 const RE::ShadowSceneNode::LIGHT_CREATE_PARAMS& a_params) {
        RE::BSLight* result = func(a_this, a_light, a_params);

        if (a_light != nullptr) {
            auto* overlay = LBF::GetOverlay(a_light);
            const bool runtime = LBF::IsRuntimeFlagged(a_light);
            logger::info(
                "AddLight ptr={:x} bslight={:x} refcount={} ref=00000000 lighFormId={:08X} flags={:X} runtime={} "
                "thread={} arrival={} cell={:08X}",
                reinterpret_cast<std::uintptr_t>(a_light), reinterpret_cast<std::uintptr_t>(result),
                a_light->GetRefCount(), overlay->lighFormId, overlay->flags, runtime ? "true" : "false",
                GetCurrentThreadId(), ArrivalText(), Manager::g_cellState.CellID());

            if (runtime) {
                if (a_light->world.translate.x == 0.0f && a_light->world.translate.y == 0.0f &&
                    a_light->world.translate.z == 0.0f) {
                    logger::info("AddLight runtime zero position ptr={:x} thread={}",
                                 reinterpret_cast<std::uintptr_t>(a_light), GetCurrentThreadId());
                }
                if (!Manager::g_registry.Contains(a_light)) {
                    Manager::Entry entry{};
                    entry.refFormID = Manager::ResolveLightRef(a_light);
                    entry.lighFormID = overlay->lighFormId;
                    entry.position = a_light->world.translate;
                    entry.radius = overlay->radius;
                    entry.cellID = Manager::g_registry.CellID(a_light);
                    entry.firstSeen = Manager::NowMs();
                    if (Manager::g_registry.Register(a_light, std::move(entry))) {
                        logger::info("AddLight runtime registered ptr={:x} flags={:X} radius={:.1f}",
                                     reinterpret_cast<std::uintptr_t>(a_light), overlay->flags, overlay->radius);
                    }
                }
            }
        }

        return result;
    }

    RE::NiLight* CreatePointLight::thunk(RE::TESObjectLIGH* a_ligh, RE::TESObjectREFR* a_ref, void* a_root, bool a_b4,
                                         bool a_b5, bool a_b6) {
        RE::NiLight* light = func(a_ligh, a_ref, a_root, a_b4, a_b5, a_b6);

        if (a_ligh != nullptr && a_ref != nullptr && light != nullptr) {
            const auto flags = a_ligh->data.flags.underlying();
            const bool bleedFlag = (flags & LBF::kLighBleedFixFlag) != 0;
            const bool excluded = (flags & LBF::kLighExcludeMask) != 0;
            const auto why = ExclusionWhy(flags, bleedFlag);
            const bool overlayInit = LBF::IsOverlayInitialised(light);

            logger::info(
                "CreatePointLight ligh={:08X} ref={:08X} flags={:X} bleedFix={} excluded={} why={} thread={} "
                "overlayInit={} "
                "arrival={} cell={:08X}",
                a_ligh->GetFormID(), a_ref->GetFormID(), flags, bleedFlag ? "true" : "false",
                excluded ? "true" : "false", why, GetCurrentThreadId(), overlayInit ? "true" : "false", ArrivalText(),
                Manager::g_cellState.CellID());

            const bool flagged = bleedFlag && !excluded;

            auto* overlay = LBF::GetOverlay(light);
            if (flagged) {
                const auto flagsBefore = overlay->flags;
                overlay->flags |= LBF::kRuntimeBleedFixFlag;
                logger::info("overlay bleedFix bit set ptr={:x} ref={:08X} flagsBefore={:X} flagsAfter={:X}",
                             reinterpret_cast<std::uintptr_t>(light), a_ref->GetFormID(), flagsBefore, overlay->flags);
            } else {
                // CS ORs bits into the runtime flags and never clears them, so an
                // unflagged light reusing a pointer must not inherit bit 16.
                overlay->flags &= ~LBF::kRuntimeBleedFixFlag;
            }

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
                    logger::info(
                        "CreatePointLight registered ptr={:x} ligh={:08X} ref={:08X} thread={} registrySize={} "
                        "registered={}",
                        reinterpret_cast<std::uintptr_t>(light), a_ligh->GetFormID(), a_ref->GetFormID(),
                        GetCurrentThreadId(), Manager::g_registry.Size(), registered ? "true" : "false");
                }
            } else if (Manager::g_registry.Contains(light)) {
                logger::info("CreatePointLight not flagged, erasing registered ptr={:x} ref={:08X}",
                             reinterpret_cast<std::uintptr_t>(light), a_ref->GetFormID());
                Manager::g_registry.Erase(light);
                Manager::g_renderQueue.Push(Manager::EventKind::Release, light);
            }
        }

        return light;
    }

    void TESObjectREFR_Enable::thunk(RE::TESObjectREFR* a_this, bool a_resetInventory) {
        LogStaticChange(a_this, "Enable", a_resetInventory ? " resetInventory=true" : " resetInventory=false");
        func(a_this, a_resetInventory);
    }

    void TESObjectREFR_Disable::thunk(RE::TESObjectREFR* a_this) {
        if (g_inDisableHook) {
            func(a_this);
            return;
        }

        ScopedDisableGuard guard{g_inDisableHook};
        LogStaticChange(a_this, "Disable");
        func(a_this);
    }

    void TESObjectREFR_DisableCaller::thunk(RE::TESObjectREFR* a_this, void* a_params) {
        const auto* params = static_cast<const std::uint8_t*>(a_params);
        const auto flags = params != nullptr ? *reinterpret_cast<const std::uint32_t*>(params + 0x44) : 0u;
        const auto extra = params != nullptr ? static_cast<unsigned>(params[0x48]) : 0u;
        logger::info("DisableCaller ref={:08X} baseType={} flags={:08X} extra={:02X} thread={}",
                     a_this != nullptr ? a_this->GetFormID() : 0u, BaseTypeName(a_this), flags, extra,
                     GetCurrentThreadId());

        if ((flags & 0x8000020) != 0 && ((extra >> 2) & 1) == 0) {
            const auto disable = (~((flags >> 5) & 1)) & 1;
            LogStaticChange(a_this, disable ? "Disable" : "Enable");
        }
        func(a_this, a_params);
    }

    void TESObjectREFR_DisableNoWait::thunk(RE::TESObjectREFR* a_this, bool a_disable) {
        logger::info("DisableNoWait ref={:08X} baseType={} disable={} thread={}",
                     a_this != nullptr ? a_this->GetFormID() : 0u, BaseTypeName(a_this), a_disable ? "true" : "false",
                     GetCurrentThreadId());
        if (a_disable) {
            LogStaticChange(a_this, "Disable");
        }
        func(a_this, a_disable);
    }

    void PlayerCharacter_Update::thunk(RE::PlayerCharacter* player, float delta) {
        func(player, delta);

        if (!player) {
            static bool warned = false;
            if (!warned) {
                logger::warn("PlayerUpdate: player is null");
                warned = true;
            }
            return;
        }

        static bool first = true;
        if (first) {
            logger::info("PlayerUpdate tid={}", GetCurrentThreadId());
            first = false;
        }

        LightBleedFix::OnGameFrame(delta);
    }

    bool PlayerCharacter_Update::Install() {
        func = REL::Relocation<std::uintptr_t>(RE::PlayerCharacter::VTABLE[0]).write_vfunc(0xAD, thunk);
        logger::info("PlayerCharacter::Update hook installed slot=0xAD");
        return true;
    }

    void BSLightingShader_SetupGeometry::thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags) {
        Manager::g_cubeDepthMap.NotifySetupGeometry();
        func(a_this, a_pass, a_flags);
        Manager::g_cubeDepthMap.RefreshOccluders();
        Manager::g_cubeDepthMap.BindForLighting();
    }

    bool BSLightingShader_SetupGeometry::Install() {
        func = REL::Relocation<std::uintptr_t>(RE::VTABLE_BSLightingShader[0]).write_vfunc(0x6, thunk);
        logger::info("BSLightingShader::SetupGeometry hook installed slot=0x6");
        return true;
    }

    bool ShadowSceneNode_RemoveLight::Install() {
        return InstallDetour<ShadowSceneNode_RemoveLight>(RELOCATION_ID(99698, 106332), "ShadowSceneNode::RemoveLight");
    }

    bool ShadowSceneNode_AddLight::Install() {
        return InstallDetour<ShadowSceneNode_AddLight>(RELOCATION_ID(99692, 106326), "ShadowSceneNode::AddLight");
    }

    bool CreatePointLight::Install() {
        return InstallDetour<CreatePointLight>(RELOCATION_ID(17208, 17610), "CreatePointLight");
    }

    bool TESObjectREFR_Enable::Install() {
        return InstallDetour<TESObjectREFR_Enable>(RELOCATION_ID(19373, 19800), "TESObjectREFR::Enable");
    }

    bool TESObjectREFR_Disable::Install() {
        return InstallDetour<TESObjectREFR_Disable>(RELOCATION_ID(19374, 19801), "TESObjectREFR::Disable");
    }

    bool TESObjectREFR_DisableCaller::Install() {
        return InstallDetour<TESObjectREFR_DisableCaller>(RELOCATION_ID(19130, 19532), "TESObjectREFR::DisableCaller");
    }

    bool TESObjectREFR_DisableNoWait::Install() {
        return InstallDetour<TESObjectREFR_DisableNoWait>(RELOCATION_ID(36332, 37322), "TESObjectREFR::DisableNoWait");
    }

    bool Install() {
        static std::atomic<bool> installed{false};
        if (installed.load()) {
            return true;
        }

        logger::info("runtime version={}", Manager::g_runtimeVersion.string("."));
        if (REL::Module::IsVR()) {
            logger::error("VR not supported");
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
            logger::info("CommunityShaders loaded version={}", version ? version->string(".") : "unknown");
        } else {
            logger::info("CommunityShaders loaded (path unavailable)");
        }
        if (!shadersVersionKnown || shadersVersion != REL::Version{1, 8, 4, 0}) {
            logger::warn("shipped Lighting.hlsl targets CS 1.8.4.0");
        }

        // Hooks are installed at kPostPostLoad, before other threads can run the target (Hooks.h requires this).
        bool ok = true;
        ok &= ShadowSceneNode_RemoveLight::Install();
        ok &= ShadowSceneNode_RemoveLightRaw::Install();
        ok &= ShadowSceneNode_AddLight::Install();
        ok &= CreatePointLight::Install();
        ok &= TESObjectREFR_Enable::Install();
        ok &= TESObjectREFR_Disable::Install();
        ok &= TESObjectREFR_DisableCaller::Install();
        ok &= TESObjectREFR_DisableNoWait::Install();
        ok &= PlayerCharacter_Update::Install();
        ok &= BSLightingShader_SetupGeometry::Install();

        if (ok) {
            installed.store(true);
        }
        return ok;
    }

}  // namespace Hooks