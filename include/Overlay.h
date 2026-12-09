#pragma once

#include <bit>
#include <cstdint>

#include "RE/N/NiColor.h"
#include "RE/N/NiLight.h"
#include "RE/T/TESForm.h"

namespace LBF {

inline constexpr std::uint32_t kRuntimeBleedFixFlag = 1u << 30;
inline constexpr std::uint32_t kRuntimeBleedFixMarker = 0x4C424658u;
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

} // namespace LBF