#pragma once

#include <cstdint>

#include "RE/B/BSLight.h"
#include "RE/B/BSRenderPass.h"
#include "RE/B/BSShader.h"
#include "RE/N/NiLight.h"
#include "RE/N/NiSmartPointer.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/S/ShadowSceneNode.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "REL/Relocation.h"

namespace Hooks {

    struct PlayerCharacter_Update {
        static void thunk(RE::PlayerCharacter* player, float delta);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct BSLightingShader_SetupGeometry {
        static void thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct ShadowSceneNode_RemoveLight {
        static std::uint64_t thunk(RE::ShadowSceneNode* a_this, const RE::NiPointer<RE::BSLight>* a_entry,
                                   void* a_lockOwner, void* a_lockIndex, std::int32_t a_flags);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct ShadowSceneNode_RemoveLightRaw {
        static void thunk(RE::ShadowSceneNode* a_this, RE::NiLight* a_light);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct ShadowSceneNode_AddLight {
        static RE::BSLight* thunk(RE::ShadowSceneNode* a_this, RE::NiLight* a_light,
                                  const RE::ShadowSceneNode::LIGHT_CREATE_PARAMS& a_params);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct CreatePointLight {
        static RE::NiLight* thunk(RE::TESObjectLIGH* a_ligh, RE::TESObjectREFR* a_ref, void* a_root, bool a_b4,
                                  bool a_b5, bool a_b6);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct TESObjectREFR_Enable {
        static void thunk(RE::TESObjectREFR* a_this, bool a_resetInventory);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct TESObjectREFR_Disable {
        static void thunk(RE::TESObjectREFR* a_this);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct TESObjectREFR_DisableCaller {
        static void thunk(RE::TESObjectREFR* a_this, void* a_params);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct TESObjectREFR_DisableNoWait {
        static void thunk(RE::TESObjectREFR* a_this, bool a_disable);
        static bool Install();
        static inline REL::Relocation<decltype(thunk)> func;
    };

    bool Install();

}  // namespace Hooks