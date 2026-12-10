#include "Manager.h"

#include <Windows.h>
#include <dxgi1_6.h>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "Events.h"
#include "Hooks.h"
#include "Overlay.h"
#include "SKSEMenuFramework.h"
#include "SKSE/API.h"
#include "clibqtrutils/hooks.h"
#include "RE/B/BSShaderManager.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/R/Renderer.h"
#include "RE/S/ShadowSceneNode.h"
#include "RE/T/TESObjectCELL.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <string>
#include <utility>

namespace Manager {
namespace {

std::atomic<bool> g_running{ false };
std::thread g_worker;
std::int64_t g_lastCrossCheck{};

std::string IniPath() {
    char path[MAX_PATH]{};
    HMODULE module{};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCSTR>(&NowMs), &module)) {
        GetModuleFileNameA(module, path, MAX_PATH);
    }

    std::string full(path);
    const auto dot = full.rfind(".dll");
    if (dot != std::string::npos) {
        full.replace(dot, 4, ".ini");
    } else {
        full += ".ini";
    }
    return full;
}

bool DebugSceneCrossCheckEnabled() {
    static const bool enabled = GetPrivateProfileIntA("LightBleedFix", "DebugSceneCrossCheck", 0, IniPath().c_str()) != 0;
    return enabled;
}

bool IsFlaggedLigh(const RE::TESObjectLIGH* a_ligh) {
    if (a_ligh == nullptr) {
        return false;
    }
    const auto flags = a_ligh->data.flags.underlying();
    return (flags & (1u << 18)) != 0 &&
        (flags & ((1u << 2) | (1u << 10) | (1u << 11) | (1u << 12))) == 0;
}

void CrossCheckScene() {
    const auto* shaderManager = &RE::BSShaderManager::State::GetSingleton();
    RE::ShadowSceneNode* scene = shaderManager->shadowSceneNode[0];
    static bool unavailable = false;
    if (scene == nullptr) {
        if (!unavailable) {
            logger::info("cross-check scene node unavailable");
            unavailable = true;
        }
        return;
    }
    if (unavailable) {
        logger::info("cross-check scene node available");
        unavailable = false;
    }

    struct LightArray {
        RE::NiPointer<RE::BSLight>* data{};
        std::uint32_t capacity{};
        std::uint32_t pad{};
        std::uint32_t size{};
        std::uint32_t tail{};
    };
    static_assert(sizeof(LightArray) == 0x18);

    const auto* base = reinterpret_cast<const std::uint8_t*>(scene);
    const auto* list1 = reinterpret_cast<const LightArray*>(base + 0x130);
    const auto* list2 = reinterpret_cast<const LightArray*>(base + 0x148);

    std::unordered_set<RE::NiLight*> inScene;
    std::unordered_set<RE::NiLight*> inSceneFlagged;
    auto collect = [&](const LightArray* list) {
        if (list == nullptr || list->data == nullptr) {
            return;
        }
        const auto count = list->size < list->capacity ? list->size : list->capacity;
        for (std::uint32_t i = 0; i < count; ++i) {
            RE::BSLight* bsLight = list->data[i].get();
            if (bsLight == nullptr) {
                continue;
            }
            RE::NiLight* light = bsLight->light.get();
            if (light == nullptr) {
                continue;
            }
            inScene.insert(light);
            const auto* overlay = LBF::GetOverlay(light);
            if (LBF::IsRuntimeFlagged(light) ||
                IsFlaggedLigh(RE::TESObjectLIGH::LookupByID<RE::TESObjectLIGH>(overlay->lighFormId))) {
                inSceneFlagged.insert(light);
            }
        }
    };
    collect(list1);
    collect(list2);

    std::unordered_set<RE::NiLight*> registered;
    g_registry.ForEach([&](RE::NiLight* light, const Entry&) {
        if (light != nullptr) {
            registered.insert(light);
        }
    });

    for (RE::NiLight* light : registered) {
        if (inScene.find(light) == inScene.end()) {
            logger::info("cross-check registered-not-in-scene ptr={:x}",
                reinterpret_cast<std::uintptr_t>(light));
        }
    }
    for (RE::NiLight* light : inSceneFlagged) {
        if (registered.find(light) == registered.end()) {
            logger::info("cross-check scene-not-registered ptr={:x}",
                reinterpret_cast<std::uintptr_t>(light));
        }
    }
}

} // namespace

namespace {

using PresentFn = HRESULT (__stdcall*)(::IDXGISwapChain*, UINT, UINT);

PresentFn g_presentOriginal = nullptr;
std::atomic<bool> g_presentInstalled{ false };
std::atomic<bool> g_presentThreadBad{ false };
std::atomic<int> g_presentCalls{ 0 };
std::atomic<std::uint32_t> g_presentTid{ 0 };
std::uint64_t g_lastUIFrames = 0;
int g_uiStalled = 0;
bool t_inFrameTick = false;

void WriteIniString(const char* a_key, const char* a_value) {
    WritePrivateProfileStringA("LightBleedFix", a_key, a_value, IniPath().c_str());
}

void SaveIni() {
    WriteIniString("Enabled", Manager::g_featureEnabled.load() ? "1" : "0");
    WriteIniString("DebugSceneCrossCheck", DebugSceneCrossCheckEnabled() ? "1" : "0");
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%u", Manager::g_cubeDepthMap.GetMaxLights());
    WriteIniString("MaxLights", buffer);
    std::snprintf(buffer, sizeof(buffer), "%u", Manager::g_cubeDepthMap.GetCubeSize());
    WriteIniString("CubeSize", buffer);
    std::snprintf(buffer, sizeof(buffer), "%.1f", Manager::g_contrast.load());
    WriteIniString("Contrast", buffer);
    logger::info("[LBF] INI saved {}", IniPath());
}

void LoadSettings() {
    const auto path = IniPath();
    Manager::g_featureEnabled.store(GetPrivateProfileIntA("LightBleedFix", "Enabled", 1, path.c_str()) != 0);
    char contrastDefault[32];
    std::snprintf(contrastDefault, sizeof(contrastDefault), "%.1f", 1.0f);
    char contrastBuffer[32];
    const auto copied = GetPrivateProfileStringA("LightBleedFix", "Contrast", contrastDefault, contrastBuffer, sizeof(contrastBuffer), path.c_str());
    Manager::g_contrast.store(copied > 0 && copied < sizeof(contrastBuffer) ? std::strtof(contrastBuffer, nullptr) : 1.0f);
    const auto maxLights = static_cast<std::uint32_t>(
        GetPrivateProfileIntA("LightBleedFix", "MaxLights", 8, path.c_str()));
    const auto cubeSize = static_cast<std::uint32_t>(
        GetPrivateProfileIntA("LightBleedFix", "CubeSize", 256, path.c_str()));
    Manager::g_cubeDepthMap.Configure(maxLights, cubeSize);
    logger::info("[LBF] settings enabled={} contrast={:.2f} maxLights={} cubeSize={}",
        Manager::g_featureEnabled.load(), Manager::g_contrast.load(),
        Manager::g_cubeDepthMap.GetMaxLights(), Manager::g_cubeDepthMap.GetCubeSize());
}

void __stdcall DrawLightBleedPage() {
    if (!SKSEMenuFramework::IsInstalled()) {
        ImGuiMCP::Text("SKSEMenuFramework is not installed");
        return;
    }

    bool enabled = Manager::g_featureEnabled.load();
    if (ImGuiMCP::Checkbox("Enable Light Bleed Fix", &enabled)) {
        Manager::g_featureEnabled.store(enabled);
        WriteIniString("Enabled", enabled ? "1" : "0");
    }

    ImGuiMCP::Separator();
    ImGuiMCP::Text("Registered lights (%d)", static_cast<int>(Manager::g_registry.Size()));

    std::vector<Manager::RegistryEntry> entries;
    Manager::Snapshot(entries);

    if (ImGuiMCP::BeginTable("##LBFLights", 9, ImGuiMCP::ImGuiTableFlags_RowBg | ImGuiMCP::ImGuiTableFlags_Borders)) {
        ImGuiMCP::TableSetupColumn("FormID");
        ImGuiMCP::TableSetupColumn("Ref");
        ImGuiMCP::TableSetupColumn("Radius");
        ImGuiMCP::TableSetupColumn("Built");
        ImGuiMCP::TableSetupColumn("Slot");
        ImGuiMCP::TableSetupColumn("Shapes");
        ImGuiMCP::TableSetupColumn("Tris");
        ImGuiMCP::TableSetupColumn("Ms");
        ImGuiMCP::TableSetupColumn("Actions");

        for (const auto& entry : entries) {
            ImGuiMCP::TableNextRow();
            const bool selected = Manager::g_selectedLight.load() == entry.light;

            ImGuiMCP::TableNextColumn();
            if (ImGuiMCP::Selectable(std::format("{:08X}##{:016X}",
                static_cast<std::uint32_t>(entry.entry.lighFormID),
                reinterpret_cast<std::uintptr_t>(entry.light)).c_str(), selected)) {
                Manager::g_selectedLight.store(entry.light);
            }

            ImGuiMCP::TableNextColumn();
            ImGuiMCP::Text("%08X", static_cast<std::uint32_t>(entry.entry.refFormID));

            ImGuiMCP::TableNextColumn();
            ImGuiMCP::Text("%.1f", entry.entry.built ? entry.entry.builtRadius : entry.entry.radius);

            ImGuiMCP::TableNextColumn();
            ImGuiMCP::Text("%s", entry.entry.built ? "yes" : "no");

            ImGuiMCP::TableNextColumn();
            if (entry.entry.built) {
                ImGuiMCP::Text("%u", entry.entry.cubeSlot);
            } else {
                ImGuiMCP::Text("-");
            }

            ImGuiMCP::TableNextColumn();
            ImGuiMCP::Text("%u", entry.entry.shapes);

            ImGuiMCP::TableNextColumn();
            ImGuiMCP::Text("%u", entry.entry.tris);

            ImGuiMCP::TableNextColumn();
            if (entry.entry.built) {
                ImGuiMCP::Text("%lld", static_cast<long long>(entry.entry.builtMs));
            } else {
                ImGuiMCP::Text("-");
            }

            ImGuiMCP::TableNextColumn();
            if (ImGuiMCP::Button("Rebuild")) {
                Manager::g_selectedLight.store(entry.light);
                Manager::g_rebuildRequested.store(true);
            }
        }

        ImGuiMCP::EndTable();
    }

    ImGuiMCP::Separator();
    float contrast = Manager::g_contrast.load();
    if (ImGuiMCP::SliderFloat("Contrast", &contrast, 0.2f, 3.0f, "%.2f")) {
        Manager::g_contrast.store(contrast);
    }

    if (Manager::g_selectedLight.load() != nullptr) {
        ImGuiMCP::Text("Faces");
        static bool textureAssumptionLogged = false;
        for (std::uint32_t face = 0; face < 6; ++face) {
            auto* srv = Manager::g_cubeDepthMap.GetPreviewSRV(face);
            if (srv != nullptr) {
                if (!textureAssumptionLogged) {
                    logger::info("[LBF] ImTextureID assumption: ImGuiMCP::Image receives an ID3D11ShaderResourceView* (void*); SKSEMenuFramework.h does not establish the pointed-to type");
                    textureAssumptionLogged = true;
                }
                ImGuiMCP::Image(srv, ImGuiMCP::ImVec2(128.0f, 128.0f));
            } else {
                ImGuiMCP::Text("face %u: no preview", face);
            }
            if (face < 5) {
                ImGuiMCP::SameLine();
            }
        }
    } else {
        ImGuiMCP::Text("Select a light to see its cube faces.");
    }

    ImGuiMCP::Separator();
    if (ImGuiMCP::Button("Save INI")) {
        SaveIni();
        ImGuiMCP::Text("Saved");
    }

    Manager::g_uIFrames.fetch_add(1);
}

HRESULT __stdcall PresentHook(::IDXGISwapChain* a_swapChain, UINT a_sync, UINT a_flags) {
    const auto tid = GetCurrentThreadId();
    g_presentTid.store(tid);
    const auto call = g_presentCalls.fetch_add(1) + 1;
    if (call <= 3) {
        logger::info("[LBF] Present call={} thread={}", call, tid);
    }

    try {
        Manager::FrameTick();
    } catch (const std::exception& e) {
        logger::error("[LBF] FrameTick exception: {}", e.what());
        Manager::g_failed.store(true);
    } catch (...) {
        logger::error("[LBF] FrameTick unknown exception");
        Manager::g_failed.store(true);
    }
    return g_presentOriginal != nullptr ? g_presentOriginal(a_swapChain, a_sync, a_flags) : S_OK;
}

} // namespace

namespace {

std::uint32_t CountTris(const PendingJob& a_job) {
    std::uint32_t tris = 0;
    for (const auto& shape : a_job.shapes) {
        tris += static_cast<std::uint32_t>(shape.indices.size() / 3);
    }
    return tris;
}

void LogPendingDrop(RE::NiLight* a_light, const char* a_reason) {
    logger::info("pending dropped ptr={:x} reason={}", reinterpret_cast<std::uintptr_t>(a_light), a_reason);
}

} // namespace

bool Registry::Register(RE::NiLight* a_light, Entry&& a_entry) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (entries.find(a_light) != entries.end()) {
        return false;
    }
    a_entry.generation = nextGeneration.fetch_add(1);
    a_entry.state = EntryState::Idle;
    a_entry.stateSince = NowMs();
    a_entry.hasSlot = false;
    auto result = entries.emplace(a_light, std::move(a_entry));
    return result.second;
}

bool Registry::Upsert(RE::NiLight* a_light, Entry&& a_entry) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        a_entry.generation = nextGeneration.fetch_add(1);
        a_entry.state = EntryState::Idle;
        a_entry.stateSince = NowMs();
        a_entry.hasSlot = false;
        entries.emplace(a_light, std::move(a_entry));
        return false;
    }

    if (it->second.hasSlot) {
        g_renderQueue.Push(EventKind::Release, a_light);
    }
    DropPendingForLightLocked(a_light, "generation");

    const auto generation = nextGeneration.fetch_add(1);
    logger::info("replaced stale entry ptr={:x} oldRef={:08X} newRef={:08X} generation={}",
        reinterpret_cast<std::uintptr_t>(a_light),
        it->second.refFormID,
        a_entry.refFormID,
        generation);

    a_entry.generation = generation;
    a_entry.state = EntryState::Idle;
    a_entry.stateSince = NowMs();
    a_entry.hasSlot = false;
    a_entry.built = false;
    a_entry.rebuildRequested = false;
    a_entry.cubeSlot = 0;
    a_entry.collectMs = 0;
    a_entry.renderMs = 0;
    a_entry.collectTid = 0;
    a_entry.renderTid = 0;
    a_entry.collectedAt = 0;
    a_entry.collectStaleLogged = false;
    it->second = std::move(a_entry);
    return true;
}

bool Registry::Erase(RE::NiLight* a_light) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        return false;
    }
    DropPendingForLightLocked(a_light, "gone");
    entries.erase(it);
    return true;
}

bool Registry::Contains(RE::NiLight* a_light) const {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    return entries.find(a_light) != entries.end();
}

bool Registry::Get(RE::NiLight* a_light, Entry& a_out) const {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        return false;
    }
    a_out = it->second;
    return true;
}

bool Registry::RequestCollect(RE::NiLight* a_light, std::uint32_t a_generation, PendingJob& a_job) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        return false;
    }
    Entry& entry = it->second;
    if (entry.generation != a_generation) {
        return false;
    }
    if (entry.state != EntryState::Idle && entry.state != EntryState::Failed) {
        return false;
    }
    auto bit = pending.find(a_light);
    if (bit != pending.end() && bit->second.contains(a_generation)) {
        return false;
    }

    PendingJob job;
    job.entry = entry;
    job.entry.state = EntryState::Requested;
    job.entry.stateSince = NowMs();
    job.collected = false;
    job.keep = RE::NiPointer<RE::NiLight>(a_light);
    pending[a_light][a_generation] = job;
    a_job = pending[a_light][a_generation];

    entry.state = EntryState::Requested;
    entry.stateSince = a_job.entry.stateSince;
    entry.built = false;
    entry.hasSlot = false;
    entry.collectStaleLogged = false;
    return true;
}

bool Registry::CompleteCollect(RE::NiLight* a_light, std::uint32_t a_generation, CubeDepthMap::CollectResult&& a_result,
    std::uint32_t a_collectTid, const char** a_dropReason)
{
    if (a_dropReason != nullptr) {
        *a_dropReason = nullptr;
    }
    if (a_light == nullptr) {
        if (a_dropReason != nullptr) *a_dropReason = "gone";
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex);
    auto bit = pending.find(a_light);
    if (bit == pending.end()) {
        if (a_dropReason != nullptr) *a_dropReason = "gone";
        return false;
    }
    auto jit = bit->second.find(a_generation);
    if (jit == bit->second.end()) {
        if (a_dropReason != nullptr) *a_dropReason = "generation";
        return false;
    }

    auto eit = entries.find(a_light);
    if (eit == entries.end()) {
        bit->second.erase(jit);
        if (bit->second.empty()) pending.erase(bit);
        if (a_dropReason != nullptr) *a_dropReason = "gone";
        return false;
    }

    Entry& entry = eit->second;
    if (entry.generation != a_generation || entry.state != EntryState::Requested) {
        bit->second.erase(jit);
        if (bit->second.empty()) pending.erase(bit);
        if (a_dropReason != nullptr) *a_dropReason = "generation";
        return false;
    }

    PendingJob& job = jit->second;
    job.shapes = std::move(a_result.shapes);
    job.collectMs = a_result.ms;
    job.collectTid = a_collectTid;
    job.collectedAt = NowMs();
    job.collected = true;
    job.builtRadius = a_result.builtRadius;
    job.shapesCount = a_result.shapesCount;
    job.tris = CountTris(job);
    job.skippedNotTri = a_result.skippedNotTri;
    job.skippedOutside = a_result.skippedOutside;
    job.skippedNoRenderer = a_result.skippedNoRenderer;
    job.skippedSkinned = a_result.skippedSkinned;
    job.skippedAlpha = a_result.skippedAlpha;
    job.skippedTooManyIndices = a_result.skippedTooManyIndices;
    job.skippedNoRawData = a_result.skippedNoRawData;
    job.halfPrec = a_result.halfPrec;

    entry.state = EntryState::Collected;
    entry.stateSince = job.collectedAt;
    entry.collectMs = a_result.ms;
    entry.collectTid = a_collectTid;
    entry.collectedAt = job.collectedAt;
    entry.collectStaleLogged = false;
    return true;
}

bool Registry::TakeCollected(RE::NiLight* a_light, std::uint32_t a_generation, PendingJob& a_out, const char** a_dropReason)
{
    if (a_dropReason != nullptr) {
        *a_dropReason = nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex);

    auto eit = entries.find(a_light);
    if (eit == entries.end()) {
        DropPendingForLightLocked(a_light, "gone");
        if (a_dropReason != nullptr) *a_dropReason = "gone";
        return false;
    }
    if (eit->second.generation != a_generation) {
        DropPendingForLightLocked(a_light, "generation");
        if (a_dropReason != nullptr) *a_dropReason = "generation";
        return false;
    }

    auto bit = pending.find(a_light);
    if (bit == pending.end()) {
        return false;
    }
    auto jit = bit->second.find(a_generation);
    if (jit == bit->second.end()) {
        DropPendingForLightLocked(a_light, "generation");
        if (a_dropReason != nullptr) *a_dropReason = "generation";
        return false;
    }
    if (!jit->second.collected) {
        return false;
    }

    a_out = std::move(jit->second);
    bit->second.erase(jit);
    if (bit->second.empty()) pending.erase(bit);
    return true;
}

bool Registry::MarkBuilt(RE::NiLight* a_light, std::uint32_t a_generation, const PendingJob& a_job,
    const CubeDepthMap::RenderOutcome& a_outcome)
{
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        return false;
    }
    Entry& entry = it->second;
    if (entry.generation != a_generation) {
        return false;
    }

    entry.cubeSlot = a_outcome.slot;
    entry.hasSlot = true;
    entry.built = true;
    entry.rebuildRequested = false;
    entry.builtPosition = a_job.entry.position;
    entry.builtRadius = a_job.builtRadius;
    entry.builtMs = a_job.collectMs + a_outcome.ms;
    entry.shapes = a_job.shapesCount;
    entry.tris = a_outcome.tris;
    entry.nextBuildAttempt = 0;
    entry.collectMs = a_job.collectMs;
    entry.renderMs = a_outcome.ms;
    entry.collectTid = a_job.collectTid;
    entry.renderTid = static_cast<std::uint32_t>(GetCurrentThreadId());
    entry.collectedAt = 0;
    entry.state = EntryState::Built;
    entry.stateSince = NowMs();
    return true;
}

bool Registry::Fail(RE::NiLight* a_light, std::uint32_t a_generation, std::int64_t a_retryMs,
    const char* a_dropReason) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        return false;
    }
    Entry& entry = it->second;
    if (entry.generation != a_generation) {
        return false;
    }

    if (entry.hasSlot) {
        g_renderQueue.Push(EventKind::Release, a_light);
    }
    entry.state = EntryState::Failed;
    entry.stateSince = NowMs();
    entry.nextBuildAttempt = a_retryMs;
    entry.built = false;
    entry.hasSlot = false;
    entry.cubeSlot = 0;
    entry.collectStaleLogged = false;
    DropPendingForLightLocked(a_light, a_dropReason);
    return true;
}

bool Registry::RequestRebuild(RE::NiLight* a_light) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        return false;
    }
    Entry& entry = it->second;
    if (entry.hasSlot) {
        g_renderQueue.Push(EventKind::Release, a_light);
    }
    DropPendingForLightLocked(a_light, "superseded");
    entry.built = false;
    entry.rebuildRequested = true;
    entry.nextBuildAttempt = 0;
    entry.hasSlot = false;
    entry.cubeSlot = 0;
    entry.collectMs = 0;
    entry.renderMs = 0;
    entry.collectTid = 0;
    entry.renderTid = 0;
    entry.collectedAt = 0;
    entry.collectStaleLogged = false;
    entry.state = EntryState::Idle;
    entry.stateSince = NowMs();
    return true;
}

void Registry::DropPendingForLightLocked(RE::NiLight* a_light, const char* a_reason) {
    auto bit = pending.find(a_light);
    if (bit == pending.end()) {
        return;
    }
    for (auto& item : bit->second) {
        LogPendingDrop(a_light, a_reason);
        item.second.collected = false;
    }
    pending.erase(bit);
}

void Registry::DropPendingForLight(RE::NiLight* a_light, const char* a_reason) {
    std::lock_guard<std::mutex> lock(mutex);
    DropPendingForLightLocked(a_light, a_reason);
}

void Registry::DropAllPendingLocked(const char* a_reason) {
    for (auto& item : pending) {
        for (auto& job : item.second) {
            LogPendingDrop(item.first, a_reason);
            job.second.collected = false;
        }
    }
    pending.clear();
}

void Registry::DropAllPending(const char* a_reason) {
    std::lock_guard<std::mutex> lock(mutex);
    DropAllPendingLocked(a_reason);
}

void Registry::TickTimeouts() {
    const auto now = NowMs();
    std::vector<std::pair<RE::NiLight*, std::uint32_t>> timedOut;

    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& [light, entry] : entries) {
            if (entry.state == EntryState::Requested && now - entry.stateSince > 5000) {
                timedOut.emplace_back(light, entry.generation);
            } else if (entry.state == EntryState::Collected && !entry.collectStaleLogged
                && now - entry.collectedAt > 2000) {
                entry.collectStaleLogged = true;
                logger::info("collected pending unconsumed ptr={:x} ref={:08X} ageMs={}",
                    reinterpret_cast<std::uintptr_t>(light), entry.refFormID, now - entry.collectedAt);
            }
        }
    }

    for (const auto& [light, generation] : timedOut) {
        if (Fail(light, generation, now + 1000, "timeout")) {
            Entry entry{};
            if (Get(light, entry)) {
                logger::info("collect request timed out ptr={:x} ref={:08X}", reinterpret_cast<std::uintptr_t>(light),
                    entry.refFormID);
            }
        }
    }
}

RE::FormID Registry::CellID(RE::NiLight* a_light) const {
    if (a_light == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    return it != entries.end() ? it->second.cellID : 0;
}

std::size_t Registry::Size() const {
    std::lock_guard<std::mutex> lock(mutex);
    return entries.size();
}

void Registry::Clear() {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& [light, entry] : entries) {
        if (entry.hasSlot) {
            g_renderQueue.Push(EventKind::Release, light);
        }
    }
    DropAllPendingLocked("gone");
    entries.clear();
}

void Queue::Push(EventKind a_kind, RE::NiLight* a_light) {
    std::lock_guard<std::mutex> lock(mutex);
    events.push_back(QueueEvent{ a_kind, a_light });
}

bool Queue::Pop(QueueEvent& a_event) {
    std::lock_guard<std::mutex> lock(mutex);
    if (events.empty()) {
        return false;
    }
    a_event = events.front();
    events.pop_front();
    return true;
}

std::size_t Queue::Size() const {
    std::lock_guard<std::mutex> lock(mutex);
    return events.size();
}

void CellState::OnEnter(RE::FormID a_cellID, bool a_interior) {
    loaded1sLogged.store(false);
    enterMs.store(NowMs());
    cellID.store(a_cellID);
    interior.store(a_interior);
    hasEntered.store(true);
}

void CellState::ForceNow(RE::FormID a_cellID, bool a_interior) {
    OnEnter(a_cellID, a_interior);
}

void CellState::Reset() {
    enterMs.store(0);
    cellID.store(0);
    interior.store(false);
    hasEntered.store(false);
    loaded1sLogged.store(false);
}

bool CellState::HasEntered() const {
    return hasEntered.load();
}

std::int64_t CellState::EnterMs() const {
    return enterMs.load();
}

std::int64_t CellState::MsSinceEnter() const {
    if (!hasEntered.load()) {
        return -1;
    }
    return NowMs() - enterMs.load();
}

RE::FormID CellState::CellID() const {
    return cellID.load();
}

bool CellState::IsInterior() const {
    return interior.load();
}

bool CellState::Loaded1s() const {
    return loaded1sLogged.load();
}

void CellState::MarkLoaded1s() {
    loaded1sLogged.store(true);
}

std::size_t CountWithin(const RE::NiPoint3& a_position, float a_radius) {
    const float maxDistanceSq = a_radius * a_radius;
    std::size_t count = 0;
    g_registry.ForEach([&](RE::NiLight*, const Entry& entry) {
        const auto dx = entry.position.x - a_position.x;
        const auto dy = entry.position.y - a_position.y;
        const auto dz = entry.position.z - a_position.z;
        if ((dx * dx + dy * dy + dz * dz) <= maxDistanceSq) {
            ++count;
        }
    });
    return count;
}

void MarkNearbyDirty(const RE::TESObjectREFR* a_ref, bool a_static) {
    if (a_ref == nullptr || !a_static) {
        return;
    }
    const auto position = a_ref->GetPosition();
    const float maxDistanceSq = 1000.0f * 1000.0f;
    std::size_t marked = 0;
    g_registry.ForEach([&](RE::NiLight*, Entry& entry) {
        const auto dx = entry.position.x - position.x;
        const auto dy = entry.position.y - position.y;
        const auto dz = entry.position.z - position.z;
        if ((dx * dx + dy * dy + dz * dz) <= maxDistanceSq) {
            entry.dirty = true;
            entry.dirtyTimestamp = NowMs();
            ++marked;
        }
    });
    if (marked != 0) {
        g_queue.Push(EventKind::Rebuild, nullptr);
    }
}

const char* FormTypeName(RE::FormType a_type) {
    switch (a_type) {
    case RE::FormType::Static:
        return "Static";
    case RE::FormType::Reference:
        return "Reference";
    case RE::FormType::Light:
        return "Light";
    default:
        return "Other";
    }
}

void Start() {
    if (g_running.exchange(true)) {
        return;
    }

    g_worker = std::thread([] {
        logger::info("stage1 worker started thread={}", GetCurrentThreadId());
        while (g_running.load()) {
            Tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        logger::info("stage1 worker stopped thread={}", GetCurrentThreadId());
    });
    g_worker.detach();
}

void Stop() {
    g_running.store(false);
    if (g_worker.joinable()) {
        g_worker.join();
    }
}

// ponytail: Stage 1 timer worker stands in for the Stage 2 render-thread tick; swap in the render-thread callback when building the cube.
void Tick() {
    QueueEvent event{};
    while (g_queue.Pop(event)) {
        if (event.kind == EventKind::Add) {
            if (event.light != nullptr && g_registry.Contains(event.light)) {
                logger::info("queue add ptr={:x}", reinterpret_cast<std::uintptr_t>(event.light));
            }
        } else if (event.kind == EventKind::Release) {
            logger::info("queue release ptr={:x}", reinterpret_cast<std::uintptr_t>(event.light));
        } else {
            logger::info("queue rebuild marked");
        }
    }

    g_registry.TickTimeouts();

    if (g_cellState.HasEntered() && !g_cellState.Loaded1s()) {
        const auto now = NowMs();
        const auto age = now - g_cellState.EnterMs();
        if (age >= 1000) {
            g_cellState.MarkLoaded1s();
            logger::info("cell loaded after 1 s cell={:08X} interior={} msSinceEnter={}",
                g_cellState.CellID(), g_cellState.IsInterior(), age);
        }
    }

    if (DebugSceneCrossCheckEnabled() && NowMs() - g_lastCrossCheck >= 1000) {
        g_lastCrossCheck = NowMs();
        CrossCheckScene();
    }

    const auto cutoff = NowMs() - 3000;
    struct BackstopEntry {
        RE::NiLight* light{};
        RE::FormID refFormID{};
        RE::FormID cellID{};
        std::int64_t firstSeen{};
    };
    std::vector<BackstopEntry> due;
    g_registry.ForEach([&](RE::NiLight* a_light, Entry& a_entry) {
        if (!a_entry.built && a_entry.state == EntryState::Idle && a_entry.firstSeen <= cutoff
            && !a_entry.backstopLogged) {
            a_entry.backstopLogged = true;
            due.push_back({ a_light, a_entry.refFormID, a_entry.cellID, a_entry.firstSeen });
        }
    });
    for (const auto& entry : due) {
        logger::info("registered light not built after 3 s ptr={:x} ref={:08X} cell={:08X} firstSeen={} ageMs={}",
            reinterpret_cast<std::uintptr_t>(entry.light),
            entry.refFormID,
            entry.cellID,
            entry.firstSeen,
            NowMs() - entry.firstSeen);
    }
}

void Snapshot(std::vector<RegistryEntry>& a_out) {
    a_out.clear();
    g_registry.ForEach([&](RE::NiLight* a_light, const Entry& a_entry) {
        a_out.push_back(RegistryEntry{ a_light, a_entry });
    });
}

bool GetEntry(RE::NiLight* a_light, Entry& a_out) {
    return g_registry.Get(a_light, a_out);
}

namespace {

void RunCollect(PendingJob a_job) {
    auto result = g_cubeDepthMap.Collect(a_job.keep.get(), a_job.entry);
    if (!result.success) {
        g_registry.Fail(a_job.keep.get(), a_job.entry.generation, NowMs() + 1000, "collect");
        return;
    }

    const char* reason = nullptr;
    if (!g_registry.CompleteCollect(a_job.keep.get(), a_job.entry.generation, std::move(result), GetCurrentThreadId(), &reason)
        && reason != nullptr) {
        logger::info("pending dropped ptr={:x} reason={}", reinterpret_cast<std::uintptr_t>(a_job.keep.get()), reason);
    }
}

bool SubmitCollectDue() {
    const auto now = NowMs();
    std::vector<std::pair<RE::NiLight*, std::uint32_t>> due;
    g_registry.ForEach([&](RE::NiLight* a_light, const Entry& a_entry) {
        if (a_entry.state == EntryState::Built || a_entry.state == EntryState::Requested ||
            a_entry.state == EntryState::Collected)
            return;
        if (now < a_entry.nextBuildAttempt) return;
        if (!((g_cellState.Loaded1s() && a_entry.cellID == g_cellState.CellID()) || (now - a_entry.firstSeen >= 3000)))
            return;
        due.emplace_back(a_light, a_entry.generation);
    });
    for (const auto& [light, generation] : due) {
        PendingJob job{};
        if (g_registry.RequestCollect(light, generation, job)) {
            SKSE::GetTaskInterface()->AddTask([job = std::move(job)]() mutable { RunCollect(std::move(job)); });
            return true;
        }
    }
    return false;
}
bool RenderCollected() {
    std::vector<std::pair<RE::NiLight*, std::uint32_t>> candidates;
    g_registry.ForEach([&](RE::NiLight* a_light, const Entry& a_entry) {
        if (a_entry.state == EntryState::Collected) {
            candidates.emplace_back(a_light, a_entry.generation);
        }
    });
     
    for (const auto& [light, generation] : candidates) {
        if (!g_cubeDepthMap.HasFreeSlot()) {
            g_registry.Fail(light, generation, NowMs() + 1000, "slotsFull");
            continue;
        }

        PendingJob job{};
        const char* reason = nullptr;
        if (!g_registry.TakeCollected(light, generation, job, &reason)) {
            if (reason != nullptr) {
                logger::info("pending dropped ptr={:x} reason={}", reinterpret_cast<std::uintptr_t>(light), reason);
            }
            continue;
        }

        const auto drawTid = static_cast<std::uint32_t>(GetCurrentThreadId());
        const auto presentTid = g_presentTid.load();
        if (presentTid != 0 && drawTid != presentTid) {
            logger::error("[LBF] cube: render on non-present thread drawTid={} presentTid={}",
                drawTid, presentTid);
            g_registry.Fail(light, generation, NowMs() + 1000, "offThread");
            continue;
        }
        logger::info("cube draw ptr={:x} tid={} presentTid={}",
            reinterpret_cast<std::uintptr_t>(light), drawTid, presentTid);

        const auto slot = g_cubeDepthMap.AcquireSlot(light, job.entry.generation);
        auto outcome = g_cubeDepthMap.Render(light, job.entry, job.shapes, slot);
        if (!outcome.success) {
            g_cubeDepthMap.ReleaseSlot(light);
            g_registry.Fail(light, generation, NowMs() + 1000, "render");
            continue;
        }
        if (!g_registry.MarkBuilt(light, generation, job, outcome)) {
            g_cubeDepthMap.ReleaseSlot(light);
            Entry current{};
            const char* markReason = GetEntry(light, current) ? "generation" : "gone";
            logger::info("pending dropped ptr={:x} reason={}", reinterpret_cast<std::uintptr_t>(light), markReason);
            continue;
        }

        logger::info("cube built ptr={:x} ref={:08X} slot={} pos=({},{},{}) radius={} shapesCollected={} "
            "skipped(notTri={} outside={} noRenderer={} skinned={} alpha={} tooManyIndices={} noRawData={}) "
            "halfPrec={} tris={} collectMs={} renderMs={} collectTid={} drawTid={} presentTid={} ms={}",
            reinterpret_cast<std::uintptr_t>(light), job.entry.refFormID, outcome.slot,
            job.entry.position.x, job.entry.position.y, job.entry.position.z, job.builtRadius,
            job.shapesCount, job.skippedNotTri, job.skippedOutside, job.skippedNoRenderer,
            job.skippedSkinned, job.skippedAlpha, job.skippedTooManyIndices, job.skippedNoRawData,
            job.halfPrec, outcome.tris, job.collectMs, outcome.ms, job.collectTid, drawTid, presentTid,
            job.collectMs + outcome.ms);
        return true;
    }
    return false;
}

} // namespace

bool BuildOne() {
    SubmitCollectDue();
    return RenderCollected();
}

bool SceneWorkAllowed() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (player == nullptr) return false;
    if (player->GetParentCell() == nullptr) return false;
    if (player->Get3D() == nullptr) return false;
    return true;
}

void FrameTick() {
    if (t_inFrameTick) return;
    g_cubeDepthMap.TickPendingPreviewRelease();
    if (g_failed.load()) return;
    if (!g_featureEnabled.load()) return;

    t_inFrameTick = true;
    struct TickGuard {
        ~TickGuard() { t_inFrameTick = false; }
    } guard;

    const auto uiFrames = g_uIFrames.load();
    if (uiFrames != g_lastUIFrames) {
        g_lastUIFrames = uiFrames;
        g_uiStalled = 0;
    } else if (g_uiStalled < 2) {
        ++g_uiStalled;
    }
    const bool uiOpen = g_uiStalled == 0;

    QueueEvent event{};
    while (g_renderQueue.Pop(event)) {
        if (event.kind == EventKind::Release) {
            g_cubeDepthMap.ReleaseSlot(event.light);
            if (g_selectedLight.load() == event.light) {
                g_selectedLight.store(nullptr);
                g_cubeDepthMap.ReleasePreviews();
            }
        } else if (event.kind == EventKind::Rebuild && event.light != nullptr) {
            RequestRebuild(event.light);
        }
    }

    if (g_registry.Size() == 0) {
        if (g_selectedLight.load() != nullptr) {
            Entry entry{};
            if (!GetEntry(g_selectedLight.load(), entry)) {
                g_selectedLight.store(nullptr);
                g_cubeDepthMap.ReleasePreviews();
            }
        }
        return;
    }

    g_cubeDepthMap.UpdatePreviews(uiOpen, g_selectedLight.load(), g_contrast.load());

    if (!SceneWorkAllowed()) return;

    if (g_rebuildRequested.exchange(false)) {
        auto* selected = g_selectedLight.load();
        if (selected != nullptr) RequestRebuild(selected);
    }

    if (g_registry.Size() == 0) return;

    BuildOne();

    g_cubeDepthMap.UpdatePreviews(uiOpen, g_selectedLight.load(), g_contrast.load());
}

void RequestRebuild(RE::NiLight* a_light) {
    if (a_light == nullptr) return;
    g_registry.RequestRebuild(a_light);
}

void InstallPresentHook() {
    if (g_presentInstalled.load()) return;

    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) {
        logger::error("[LBF] Present hook: renderer unavailable");
        return;
    }
    auto& runtimeData = renderer->GetRuntimeData();
    auto* swapChain = reinterpret_cast<::IDXGISwapChain*>(runtimeData.renderWindows[0].swapChain);
    if (swapChain == nullptr) {
        logger::error("[LBF] Present hook: swap chain unavailable at kDataLoaded");
        return;
    }

    void** vtable = *reinterpret_cast<void***>(swapChain);
    constexpr std::uint32_t kPresentIndex = 8;
    const auto original = clib_utilsQTR::write_prologue_hook(
        reinterpret_cast<std::uintptr_t>(vtable[kPresentIndex]), &PresentHook);
    if (original == 0) {
        logger::error("[LBF] Present hook: write_prologue_hook failed");
        return;
    }

    g_presentOriginal = reinterpret_cast<PresentFn>(original);
    g_presentInstalled.store(true);
    logger::info("[LBF] Present hook installed vtableIndex={} original={:x} thread={}",
        kPresentIndex, original, GetCurrentThreadId());
}

void NoteMainThread() {
    const auto tid = static_cast<std::int32_t>(GetCurrentThreadId());
    if (g_mainThreadId.load() == 0) g_mainThreadId.store(tid);
    logger::info("[LBF] main thread id={}", tid);
}

void RegisterPage() {
    static bool registered = false;
    if (registered) return;
    if (!SKSEMenuFramework::IsInstalled()) {
        logger::warn("[LBF] SKSE Menu Framework not installed; no menu page");
        return;
    }
    SKSEMenuFramework::SetSection("Light Bleed Fix");
    SKSEMenuFramework::AddSectionItem("Settings", DrawLightBleedPage);
    registered = true;
    logger::info("[LBF] menu page registered section=Light Bleed Fix item=Settings");
}

void OnPostPostLoad() {
    LoadSettings();
    if (!Hooks::Install()) {
        logger::error("hook installation failed; stage1 worker not started");
        return;
    }
    Events::EnsureSinkRegistered();
    Start();
    logger::info("post-post-load: hooks and stage1 worker ready");
}

void OnDataLoaded() {
    NoteMainThread();
    InstallPresentHook();
    RegisterPage();
    Events::EnsureSinkRegistered();
}

void OnPreLoadGame() {
    g_registry.Clear();
    g_cellState.Reset();
    g_selectedLight.store(nullptr);
    g_cubeDepthMap.ReleasePreviews();
    logger::info("pre-load: registry and cell state cleared");
}

void OnLoadGame() {
    RE::FormID cellID{};
    bool interior{};
    if (auto* player = RE::PlayerCharacter::GetSingleton()) {
        if (auto* cell = player->GetParentCell()) {
            cellID = cell->GetFormID();
            interior = cell->IsInteriorCell();
        }
    }

    g_cellState.ForceNow(cellID, interior);
    logger::info("load game: cell enter forced cell={:08X} interior={} msSinceEnter=0", cellID, interior);
    InstallPresentHook();
    RegisterPage();
    Events::EnsureSinkRegistered();
}

} // namespace Manager