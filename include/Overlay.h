#pragma once

#include <bit>
#include <cstdint>

#include "RE/N/NiColor.h"
#include "RE/N/NiLight.h"
#include "RE/T/TESForm.h"

namespace LBF {

    // Light Bleed Fix uses bit 15 everywhere (free in vanilla, CS, Open Shaders, Light Placer)
    inline constexpr std::uint32_t kBleedFixBit = 1u << 15;

    // LIGH record DATA flags
    inline constexpr std::uint32_t kLighBleedFixFlag = kBleedFixBit;
    inline constexpr std::uint32_t kLighExcludeMask = (1u << 2) |   // negative
                                                      (1u << 10) |  // spot shadow
                                                      (1u << 11) |  // hemi shadow
                                                      (1u << 12);   // omni shadow

    // CS NiLight overlay flags (runtime lights)
    inline constexpr std::uint32_t kRuntimeBleedFixFlag = kBleedFixBit;
    inline constexpr std::uint32_t kRuntimeBleedFixMarker = 0x4C424658u;  // "LBFX" in pad1C
    inline constexpr std::uint32_t kOverlayInitialisedBit = 1u << 8;

    struct RuntimeLightDataExt {
        std::uint32_t flags{};
        float cutoffOverride{};
        RE::FormID lighFormId{};
        RE::NiColor diffuse{};
        float radius{};
        float pad1C{};
        float size{};
        float fade{};
        std::uint32_t unk138{};
    };
    static_assert(sizeof(RuntimeLightDataExt) == 0x2C, "RuntimeLightDataExt layout");

    inline bool IsLighFlagged(std::uint32_t a_flags) {
        return (a_flags & kLighBleedFixFlag) != 0 && (a_flags & kLighExcludeMask) == 0;
    }

    inline RuntimeLightDataExt* GetOverlay(RE::NiLight* a_light) {
        return reinterpret_cast<RuntimeLightDataExt*>(&a_light->GetLightRuntimeData());
    }

    inline bool IsRuntimeFlagged(RE::NiLight* a_light) {
        auto* overlay = GetOverlay(a_light);
        return (overlay->flags & kRuntimeBleedFixFlag) != 0 &&
               std::bit_cast<std::uint32_t>(overlay->pad1C) == kRuntimeBleedFixMarker;
    }

    inline bool IsOverlayInitialised(RE::NiLight* a_light) {
        return (GetOverlay(a_light)->flags & kOverlayInitialisedBit) != 0;
    }

}  // namespace LBF