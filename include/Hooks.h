#pragma once

#include <cstdint>

#include "RE/B/BSLight.h"
#include "RE/N/NiLight.h"
#include "RE/N/NiSmartPointer.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "REL/Relocation.h"

namespace Hooks {

struct PlayerCharacter_Update
{
    static void thunk(RE::PlayerCharacter* player, float delta);
    static void Install();
    static inline REL::Relocation<decltype(thunk)> func;
};

struct BSLightingShader_SetupGeometry {
    static void thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags);
    static void Install();
    static inline REL::Relocation<decltype(thunk)> func;
};

using AddLightFn = RE::BSLight* (*)(void* a_this, RE::NiLight* a_light, const void* a_params);
using CreatePointLightFn = RE::NiLight* (*)(RE::TESObjectLIGH* a_ligh, RE::TESObjectREFR* a_ref, void* a_root, bool a_b4, bool a_b5, bool a_b6);
using EnableFn = void (*)(RE::TESObjectREFR* a_this, bool a_resetInventory);
using DisableFn = void (*)(RE::TESObjectREFR* a_this);
using RemoveLightCoreFn = std::uint64_t (*)(void* a_this, const RE::NiPointer<RE::BSLight>* a_entry, void* a_lockOwner, void* a_lockIndex, std::int32_t a_flags);

bool Install();

} // namespace Hooks