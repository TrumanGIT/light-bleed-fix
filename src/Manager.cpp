#include "Manager.h"

#include <Windows.h>
#include <dxgi1_6.h>

#include <CLibUtilsQTR/Tasker.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Events.h"
#include "Hooks.h"
#include "Overlay.h"
#include "RE/B/BSShaderManager.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/R/Renderer.h"
#include "RE/S/ShadowSceneNode.h"
#include "RE/T/TESObjectCELL.h"
#include "SKSE/API.h"
#include "SKSEMenuFramework.h"
#include "clibqtrutils/hooks.h"

namespace Manager {
    namespace {

        std::atomic<std::uint64_t> g_frameCounter{0};
        const auto g_clockStart = Clock::now();
        std::int64_t g_lastCrossCheck{};

        float NowSeconds() { return std::chrono::duration<float>(Clock::now() - g_clockStart).count(); }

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
            static const bool enabled =
                GetPrivateProfileIntA("LightBleedFix", "DebugSceneCrossCheck", 0, IniPath().c_str()) != 0;
            return enabled;
        }

        bool IsFlaggedLigh(const RE::TESObjectLIGH* a_ligh) {
            if (a_ligh == nullptr) {
                return false;
            }
            return LBF::IsLighFlagged(a_ligh->data.flags.underlying());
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

            const auto& runtime = scene->GetRuntimeData();

            std::unordered_set<RE::NiLight*> inScene;
            std::unordered_set<RE::NiLight*> inSceneFlagged;
            auto collect = [&](const RE::BSTArray<RE::NiPointer<RE::BSLight>>& list) {
                for (auto& bsLight : list) {
                    if (!bsLight) {
                        continue;
                    }
                    RE::BSLight* bsLightObj = bsLight.get();
                    if (bsLightObj == nullptr) {
                        continue;
                    }
                    RE::NiLight* light = bsLightObj->light.get();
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

            collect(runtime.activeLights);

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
                    logger::info("cross-check scene-not-registered ptr={:x}", reinterpret_cast<std::uintptr_t>(light));
                }
            }
        }

    }  // namespace

    std::unordered_set<RE::NiLight*> GetActiveLights() {
        std::unordered_set<RE::NiLight*> active;
        const auto& shaderManager = RE::BSShaderManager::State::GetSingleton();
        auto* scene = shaderManager.shadowSceneNode[0];
        if (scene == nullptr) {
            return active;
        }
        for (const auto& bsLight : scene->GetRuntimeData().activeLights) {
            if (bsLight == nullptr) {
                continue;
            }
            auto* light = bsLight->light.get();
            if (light != nullptr) {
                active.insert(light);
            }
        }
        return active;
    }

    RE::FormID ResolveLightRef(RE::NiLight* a_light) {
        if (a_light == nullptr) {
            return 0;
        }
        const auto active = GetActiveLights();
        if (active.find(a_light) == active.end()) {
            return 0;
        }
        auto* ref = a_light->GetUserData();
        if (ref == nullptr || ref->GetFormType() != RE::FormType::Reference) {
            return 0;
        }
        return ref->GetFormID();
    }

    namespace {

        using PresentFn = HRESULT(__stdcall*)(::IDXGISwapChain*, UINT, UINT);

        PresentFn g_presentOriginal = nullptr;
        std::atomic<bool> g_presentInstalled{false};
        std::atomic<bool> g_presentThreadBad{false};
        std::atomic<int> g_presentCalls{0};
        std::atomic<std::uint32_t> g_presentTid{0};
        std::uint64_t g_lastUIFrames = 0;
        int g_uiStalled = 0;
        bool t_inFrameTick = false;
        std::chrono::steady_clock::time_point g_lastStatusLog{std::chrono::steady_clock::now()};

        void TickLightStatus() {
            if (!Manager::g_debugCounters.load()) return;
            const auto active = Manager::GetActiveLights();
            const auto now = std::chrono::steady_clock::now();
            if (now - g_lastStatusLog < std::chrono::seconds(1)) return;
            g_lastStatusLog = now;

            Manager::g_registry.ForEach([&](RE::NiLight* light, const Manager::Entry& entry) {
                if (light == nullptr || active.find(light) == active.end()) return;
                const auto* overlay = LBF::GetOverlay(light);
                const auto flags = overlay->flags;
                logger::info(
                    "light status ptr={:x} ref={:08X} slot={} flags={:#010X} bit16={} overlayRadius={:.1f} "
                    "builtRadius={:.1f} pos=({:.1f},{:.1f},{:.1f})",
                    reinterpret_cast<std::uintptr_t>(light), entry.refFormID, entry.cubeSlot, flags,
                    (flags & (1u << 16)) ? 1 : 0, overlay->radius, entry.built ? entry.builtRadius : 0.0f,
                    light->world.translate.x, light->world.translate.y, light->world.translate.z);
            });
        }

        void WriteIniString(const char* a_key, const char* a_value) {
            WritePrivateProfileStringA("LightBleedFix", a_key, a_value, IniPath().c_str());
        }

        void SaveIni() {
            WriteIniString("Enabled", Manager::g_featureEnabled.load() ? "1" : "0");
            WriteIniString("DebugSceneCrossCheck", DebugSceneCrossCheckEnabled() ? "1" : "0");
            WriteIniString("BindEveryDraw", Manager::g_bindEveryDraw.load() ? "1" : "0");
            WriteIniString("DebugCounters", Manager::g_debugCounters.load() ? "1" : "0");
            char debugViewBuffer[16];
            std::snprintf(debugViewBuffer, sizeof(debugViewBuffer), "%d", Manager::g_debugView.load());
            WriteIniString("DebugView", debugViewBuffer);
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%u", Manager::g_cubeDepthMap.GetMaxLights());
            WriteIniString("MaxLights", buffer);
            std::snprintf(buffer, sizeof(buffer), "%u", Manager::g_cubeDepthMap.GetCubeSize());
            WriteIniString("CubeSize", buffer);
            std::snprintf(buffer, sizeof(buffer), "%.1f", Manager::g_minOccluderRadius.load());
            WriteIniString("MinOccluderRadius", buffer);
            std::snprintf(buffer, sizeof(buffer), "%.1f", Manager::g_contrast.load());
            WriteIniString("Contrast", buffer);
            std::snprintf(buffer, sizeof(buffer), "%.1f", Manager::g_softness.load());
            WriteIniString("Softness", buffer);
            std::snprintf(buffer, sizeof(buffer), "%.2f", Manager::g_settleSeconds.load());
            WritePrivateProfileStringA("General", "fSettleSeconds", buffer, IniPath().c_str());
            logger::info("[LBF] INI saved {}", IniPath());
        }

        void LoadSettings() {
            const auto path = IniPath();
            Manager::g_featureEnabled.store(GetPrivateProfileIntA("LightBleedFix", "Enabled", 1, path.c_str()) != 0);
            Manager::g_bindEveryDraw.store(GetPrivateProfileIntA("LightBleedFix", "BindEveryDraw", 0, path.c_str()) !=
                                           0);
            Manager::g_debugCounters.store(GetPrivateProfileIntA("LightBleedFix", "DebugCounters", 0, path.c_str()) !=
                                           0);
            const auto debugView = GetPrivateProfileIntA("LightBleedFix", "DebugView", 0, path.c_str());
            Manager::g_debugView.store(debugView < 0 ? 0 : (debugView > 5 ? 5 : debugView));
            char contrastDefault[32];
            std::snprintf(contrastDefault, sizeof(contrastDefault), "%.1f", 1.0f);
            char contrastBuffer[32];
            const auto copied = GetPrivateProfileStringA("LightBleedFix", "Contrast", contrastDefault, contrastBuffer,
                                                         sizeof(contrastBuffer), path.c_str());
            Manager::g_contrast.store(
                copied > 0 && copied < sizeof(contrastBuffer) ? std::strtof(contrastBuffer, nullptr) : 1.0f);
            char softnessBuf[32]{};
            GetPrivateProfileStringA("LightBleedFix", "Softness", "4.0", softnessBuf, sizeof(softnessBuf),
                                     path.c_str());
            const float softness = std::strtof(softnessBuf, nullptr);
            Manager::g_softness.store(softness < 0.0f ? 0.0f : (softness > 32.0f ? 32.0f : softness));
            char minOccluderBuf[32]{};
            GetPrivateProfileStringA("LightBleedFix", "MinOccluderRadius", "300", minOccluderBuf,
                                     sizeof(minOccluderBuf), path.c_str());
            const float minOccluder = std::strtof(minOccluderBuf, nullptr);
            Manager::g_minOccluderRadius.store(minOccluder < 0.0f ? 0.0f
                                                                  : (minOccluder > 1000.0f ? 1000.0f : minOccluder));
            const auto maxLights =
                static_cast<std::uint32_t>(GetPrivateProfileIntA("LightBleedFix", "MaxLights", 12, path.c_str()));
            const auto cubeSize =
                static_cast<std::uint32_t>(GetPrivateProfileIntA("LightBleedFix", "CubeSize", 256, path.c_str()));
            Manager::g_cubeDepthMap.Configure(maxLights, cubeSize);
            char settleBuf[32]{};
            GetPrivateProfileStringA("General", "fSettleSeconds", "0.3", settleBuf, sizeof(settleBuf), path.c_str());
            const float settle = std::strtof(settleBuf, nullptr);
            Manager::g_settleSeconds.store(settle < 0.1f ? 0.1f : (settle > 2.0f ? 2.0f : settle));
            logger::info(
                "[LBF] settings enabled={} contrast={:.2f} maxLights={} cubeSize={} settleSeconds={:.2f} debugView={}",
                Manager::g_featureEnabled.load(), Manager::g_contrast.load(), Manager::g_cubeDepthMap.GetMaxLights(),
                Manager::g_cubeDepthMap.GetCubeSize(), Manager::g_settleSeconds.load(), Manager::g_debugView.load());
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

            bool bindEveryDraw = Manager::g_bindEveryDraw.load();
            if (ImGuiMCP::Checkbox("Bind SRVs every draw (BindEveryDraw)", &bindEveryDraw)) {
                Manager::g_bindEveryDraw.store(bindEveryDraw);
                WriteIniString("BindEveryDraw", bindEveryDraw ? "1" : "0");
            }

            bool debugCounters = Manager::g_debugCounters.load();
            if (ImGuiMCP::Checkbox("Debug counters (DebugCounters)", &debugCounters)) {
                Manager::g_debugCounters.store(debugCounters);
                WriteIniString("DebugCounters", debugCounters ? "1" : "0");
            }
            int debugView = Manager::g_debugView.load();
            static const char* debugViewItems[] = {"0 normal",      "1 unmatched=0",  "2 matched=0",
                                                   "3 radius test", "4 stored=1 tap", "5 dist=1 tap"};
            if (ImGuiMCP::Combo("Debug view (DebugView)", &debugView, debugViewItems, 6)) {
                Manager::g_debugView.store(debugView);
                char debugViewIni[16];
                std::snprintf(debugViewIni, sizeof(debugViewIni), "%d", debugView);
                WriteIniString("DebugView", debugViewIni);
            }

            ImGuiMCP::Separator();
            ImGuiMCP::Text("Registered lights (%d)", static_cast<int>(Manager::g_registry.Size()));

            std::vector<Manager::RegistryEntry> entries;
            Manager::Snapshot(entries);

            if (ImGuiMCP::BeginTable("##LBFLights", 9,
                                     ImGuiMCP::ImGuiTableFlags_RowBg | ImGuiMCP::ImGuiTableFlags_Borders)) {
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
                    if (ImGuiMCP::Selectable(
                            std::format("{:08X}##{:016X}", static_cast<std::uint32_t>(entry.entry.lighFormID),
                                        reinterpret_cast<std::uintptr_t>(entry.light))
                                .c_str(),
                            selected)) {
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

            float settle = Manager::g_settleSeconds.load();
            if (ImGuiMCP::SliderFloat("Settle Seconds", &settle, 0.1f, 2.0f, "%.2f")) {
                Manager::g_settleSeconds.store(settle);
            }

            float softness = Manager::g_softness.load();
            if (ImGuiMCP::SliderFloat("Edge softener", &softness, 0.0f, 24.0f, "%.1f")) {
                Manager::g_softness.store(softness);
                char softnessIni[32];
                std::snprintf(softnessIni, sizeof(softnessIni), "%.1f", softness);
                WriteIniString("Softness", softnessIni);
            }

            float minOccluderRadius = Manager::g_minOccluderRadius.load();
            if (ImGuiMCP::SliderFloat("Min occluder radius", &minOccluderRadius, 0.0f, 1000.0f, "%.1f")) {
                Manager::g_minOccluderRadius.store(minOccluderRadius);
                char minOccluderIni[32];
                std::snprintf(minOccluderIni, sizeof(minOccluderIni), "%.1f", minOccluderRadius);
                WriteIniString("MinOccluderRadius", minOccluderIni);
            }
            if (ImGuiMCP::IsItemDeactivatedAfterEdit()) {
                std::vector<RE::NiLight*> built;
                Manager::g_registry.ForEach([&](RE::NiLight* light, Manager::Entry& entry) {
                    if (entry.built) built.push_back(light);
                });
                for (RE::NiLight* light : built) {
                    Manager::g_registry.MarkDirty(light);
                }
            }
            if (Manager::g_selectedLight.load() != nullptr) {
                ImGuiMCP::Text("Faces");
                static bool textureAssumptionLogged = false;
                for (std::uint32_t face = 0; face < 6; ++face) {
                    auto* srv = Manager::g_cubeDepthMap.GetPreviewSRV(face);
                    if (srv != nullptr) {
                        if (!textureAssumptionLogged) {
                            logger::info(
                                "[LBF] ImTextureID assumption: ImGuiMCP::Image receives an ID3D11ShaderResourceView* "
                                "(void*); SKSEMenuFramework.h does not establish the pointed-to type");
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

            Manager::g_cubeDepthMap.AdvanceFrame();
            Manager::g_cubeDepthMap.TickCounters(Manager::g_debugCounters.load());
            TickLightStatus();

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

    }  // namespace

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

    }  // namespace

    bool Registry::Register(RE::NiLight* a_light, Entry&& a_entry) {
        if (a_light == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (entries.find(a_light) != entries.end()) {
            return false;
        }
        a_entry.generation = nextGeneration.fetch_add(1);
        a_entry.state = BuildState::Pending;
        a_entry.lastDirtyFrame = g_frameCounter.load();
        a_entry.lastDirtyTime = NowSeconds();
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
            a_entry.state = BuildState::Pending;
            a_entry.lastDirtyFrame = g_frameCounter.load();
            a_entry.lastDirtyTime = NowSeconds();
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
                     reinterpret_cast<std::uintptr_t>(a_light), it->second.refFormID, a_entry.refFormID, generation);

        a_entry.generation = generation;
        a_entry.state = BuildState::Pending;
        a_entry.lastDirtyFrame = g_frameCounter.load();
        a_entry.lastDirtyTime = NowSeconds();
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
        const auto now = NowMs();
        auto it = entries.find(a_light);
        if (it == entries.end()) {
            return false;
        }
        Entry& entry = it->second;
        if (entry.generation != a_generation) {
            return false;
        }
        if (entry.state != BuildState::Pending && entry.state != BuildState::Settling &&
            entry.state != BuildState::Failed) {
            return false;
        }
        if (entry.state == BuildState::Failed && now < entry.nextBuildAttempt) {
            return false;
        }
        auto bit = pending.find(a_light);
        if (bit != pending.end() && bit->second.contains(a_generation)) {
            return false;
        }

        PendingJob job;
        job.entry = entry;
        job.entry.state = BuildState::Settling;
        job.entry.stateSince = NowMs();
        job.collected = false;
        job.keep = RE::NiPointer<RE::NiLight>(a_light);
        pending[a_light][a_generation] = job;
        a_job = pending[a_light][a_generation];

        entry.state = BuildState::Settling;
        entry.stateSince = a_job.entry.stateSince;
        entry.built = false;
        entry.hasSlot = false;
        entry.collectStaleLogged = false;
        return true;
    }

    bool Registry::MarkSettling(RE::NiLight* a_light, std::uint32_t a_generation) {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = entries.find(a_light);
        if (it == entries.end() || it->second.generation != a_generation) {
            return false;
        }
        if (it->second.state != BuildState::Pending) {
            return false;
        }
        it->second.state = BuildState::Settling;
        it->second.lastDirtyFrame = g_frameCounter.load();
        it->second.lastDirtyTime = NowSeconds();
        it->second.stateSince = NowMs();
        return true;
    }

    bool Registry::CompleteCollect(RE::NiLight* a_light, std::uint32_t a_generation,
                                   CubeDepthMap::CollectResult&& a_result, std::uint32_t a_collectTid,
                                   const char** a_dropReason) {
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
        if (entry.generation != a_generation || entry.state != BuildState::Settling) {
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
        job.skippedSmall = a_result.skippedSmall;
        job.halfPrec = a_result.halfPrec;
        job.degenerate = a_result.degenerate;
        job.misplaced = a_result.misplaced;
        job.nonfinite = a_result.nonfinite;
        job.nearest = std::move(a_result.nearest);

        entry.state = BuildState::Collected;
        entry.stateSince = job.collectedAt;
        entry.collectMs = a_result.ms;
        entry.collectTid = a_collectTid;
        entry.collectedAt = job.collectedAt;
        entry.collectStaleLogged = false;
        return true;
    }

    bool Registry::TakeCollected(RE::NiLight* a_light, std::uint32_t a_generation, PendingJob& a_out,
                                 const char** a_dropReason) {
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
                             const CubeDepthMap::RenderOutcome& a_outcome) {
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
        entry.state = BuildState::Built;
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
        entry.state = BuildState::Failed;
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
        entry.state = BuildState::Pending;
        entry.lastDirtyFrame = g_frameCounter.load();
        entry.lastDirtyTime = NowSeconds();
        entry.stateSince = NowMs();
        return true;
    }

    bool Registry::MarkDirty(RE::NiLight* a_light) {
        if (a_light == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex);
        auto it = entries.find(a_light);
        if (it == entries.end()) {
            return false;
        }
        Entry& entry = it->second;
        // keep slot + built cube; the rebuild re-renders into the same slot
        DropPendingForLightLocked(a_light, "dirty");
        entry.state = BuildState::Pending;
        entry.nextBuildAttempt = 0;
        entry.lastDirtyFrame = g_frameCounter.load();
        entry.lastDirtyTime = NowSeconds();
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
        events.push_back(QueueEvent{a_kind, a_light});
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
        enterMs.store(NowMs());
        cellID.store(a_cellID);
        interior.store(a_interior);
        hasEntered.store(true);
    }

    void CellState::ForceNow(RE::FormID a_cellID, bool a_interior) { OnEnter(a_cellID, a_interior); }

    void CellState::Reset() {
        enterMs.store(0);
        cellID.store(0);
        interior.store(false);
        hasEntered.store(false);
    }

    bool CellState::HasEntered() const { return hasEntered.load(); }

    std::int64_t CellState::EnterMs() const { return enterMs.load(); }

    std::int64_t CellState::MsSinceEnter() const {
        if (!hasEntered.load()) {
            return -1;
        }
        return NowMs() - enterMs.load();
    }

    RE::FormID CellState::CellID() const { return cellID.load(); }

    bool CellState::IsInterior() const { return interior.load(); }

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

    void MarkNearbyDirty(RE::TESObjectREFR* a_ref) {
        if (a_ref == nullptr) {
            return;
        }
        const auto pos = a_ref->GetPosition();
        float bound = 1000.0f;  // fallback when 3D isn't loaded yet (Enable)
        if (auto* node = a_ref->Get3D()) {
            bound = (std::max)(node->worldBound.radius, 64.0f);
        }

        // collect first, mark after: the registry mutex is non-recursive
        std::vector<RE::NiLight*> hits;
        g_registry.ForEach([&](RE::NiLight* a_light, const Entry& a_entry) {
            const float reach = a_entry.radius + bound;
            const auto dx = a_entry.position.x - pos.x;
            const auto dy = a_entry.position.y - pos.y;
            const auto dz = a_entry.position.z - pos.z;
            if (dx * dx + dy * dy + dz * dz <= reach * reach) {
                hits.push_back(a_light);
            }
        });

        for (auto* light : hits) {
            g_registry.MarkDirty(light);
        }
        if (!hits.empty()) {
            logger::info("static change ref={:08X} bound={:.0f} marked={}", a_ref->GetFormID(), bound, hits.size());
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

    void Snapshot(std::vector<RegistryEntry>& a_out) {
        a_out.clear();
        g_registry.ForEach(
            [&](RE::NiLight* a_light, const Entry& a_entry) { a_out.push_back(RegistryEntry{a_light, a_entry}); });
    }

    bool GetEntry(RE::NiLight* a_light, Entry& a_out) { return g_registry.Get(a_light, a_out); }

    namespace {

        void RunCollect(PendingJob a_job) {
            auto result = g_cubeDepthMap.Collect(a_job.keep.get(), a_job.entry);
            if (!result.success) {
                g_registry.Fail(a_job.keep.get(), a_job.entry.generation, NowMs() + 1000, "collect");
                return;
            }

            const char* reason = nullptr;
            if (!g_registry.CompleteCollect(a_job.keep.get(), a_job.entry.generation, std::move(result),
                                            GetCurrentThreadId(), &reason) &&
                reason != nullptr) {
                logger::info("pending dropped ptr={:x} reason={}", reinterpret_cast<std::uintptr_t>(a_job.keep.get()),
                             reason);
            }
        }

        std::size_t CountEnclosing(const RE::NiPoint3& a_position, RE::NiLight* a_exclude) {
            std::size_t count = 0;
            g_registry.ForEach([&](RE::NiLight* light, const Manager::Entry& entry) {
                if (light == a_exclude || !entry.built || entry.builtRadius <= 0.0f) return;
                const auto dx = entry.position.x - a_position.x;
                const auto dy = entry.position.y - a_position.y;
                const auto dz = entry.position.z - a_position.z;
                if ((dx * dx + dy * dy + dz * dz) <= entry.builtRadius * entry.builtRadius) ++count;
            });
            return count;
        }

        bool RenderCollected() {
            std::vector<std::pair<RE::NiLight*, std::uint32_t>> candidates;
            g_registry.ForEach([&](RE::NiLight* a_light, const Entry& a_entry) {
                if (a_entry.state == BuildState::Collected) {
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
                        logger::info("pending dropped ptr={:x} reason={}", reinterpret_cast<std::uintptr_t>(light),
                                     reason);
                    }
                    continue;
                }

                const auto drawTid = static_cast<std::uint32_t>(GetCurrentThreadId());
                const auto presentTid = g_presentTid.load();
                if (presentTid != 0 && drawTid != presentTid) {
                    logger::error("[LBF] cube: render on non-present thread drawTid={} presentTid={}", drawTid,
                                  presentTid);
                    g_registry.Fail(light, generation, NowMs() + 1000, "offThread");
                    continue;
                }
                logger::info("cube draw ptr={:x} tid={} presentTid={}", reinterpret_cast<std::uintptr_t>(light),
                             drawTid, presentTid);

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
                    logger::info("pending dropped ptr={:x} reason={}", reinterpret_cast<std::uintptr_t>(light),
                                 markReason);
                    continue;
                }

                const auto enclosing = CountEnclosing(job.entry.position, light);

                g_cubeDepthMap.SetOccluder(outcome.slot, job.entry.position, job.builtRadius);

                logger::info(
                    "cube built ptr={:x} ref={:08X} slot={} pos=({},{},{}) radius={} shapesCollected={} "
                    "skipped(notTri={} outside={} noRenderer={} skinned={} alpha={} tooManyIndices={} noRawData={} "
                    "small={}) "
                    "halfPrec={} tris={} collectMs={} renderMs={} collectTid={} drawTid={} presentTid={} ms={} "
                    "enclosing={} "
                    "degenerate={} misplaced={} nonfinite={}",
                    reinterpret_cast<std::uintptr_t>(light), job.entry.refFormID, outcome.slot, job.entry.position.x,
                    job.entry.position.y, job.entry.position.z, job.builtRadius, job.shapesCount, job.skippedNotTri,
                    job.skippedOutside, job.skippedNoRenderer, job.skippedSkinned, job.skippedAlpha,
                    job.skippedTooManyIndices, job.skippedNoRawData, job.skippedSmall, job.halfPrec, outcome.tris,
                    job.collectMs, outcome.ms, job.collectTid, drawTid, presentTid, job.collectMs + outcome.ms,
                    enclosing, job.degenerate, job.misplaced, job.nonfinite);
                for (std::size_t i = 0; i < job.nearest.size() && i < 10; ++i) {
                    const auto& shape = job.nearest[i];
                    logger::info(
                        "cube nearest[{}] ptr={:x} ref={:08X} dist={:.3f} verts={} degenerate={} misplaced={} "
                        "nonfinite={}",
                        i, reinterpret_cast<std::uintptr_t>(light), job.entry.refFormID, shape.nearestDistance,
                        shape.vertices, shape.degenerate ? 1u : 0u, shape.misplaced ? 1u : 0u,
                        shape.nonfinite ? 1u : 0u);
                }
                return true;
            }
            return false;
        }

    }  // namespace

    static float FlickerAmplitude(const Entry& a_entry) {
        if (a_entry.lighFormID == 0) {
            return 0.0f;
        }
        if (auto* ligh = RE::TESObjectLIGH::LookupByID<RE::TESObjectLIGH>(a_entry.lighFormID)) {
            return ligh->data.flickerMovementAmplitude;
        }
        return 0.0f;
    }

    void OnGameFrame(float a_delta) {
        const auto frame = g_frameCounter.fetch_add(1) + 1;
        (void)a_delta;

        if (!g_featureEnabled.load() || g_failed.load()) return;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player == nullptr) return;

        if (DebugSceneCrossCheckEnabled() && NowMs() - g_lastCrossCheck >= 1000) {
            g_lastCrossCheck = NowMs();
            CrossCheckScene();
        }

        const auto active = GetActiveLights();
        const auto now = NowSeconds();
        const auto nowMs = NowMs();
        const auto playerPos = player->GetPosition();
        const float maxDistSq = 4096.0f * 4096.0f;
        constexpr std::uint32_t kMissingFrames = 120;

        struct Candidate {
            RE::NiLight* light{};
            std::uint32_t generation{};
            BuildState state{};
            std::uint64_t dirtyFrame{};
            float dirtyTime{};
            std::int64_t nextAttempt{};
            RE::FormID refFormID{};
            RE::NiPoint3 position{};
        };

        std::vector<Candidate> candidates;
        std::vector<RE::NiLight*> rebuildQueued;
        std::vector<RE::NiLight*> stale;

        g_registry.ForEach([&](RE::NiLight* light, Manager::Entry& entry) {
            if (light == nullptr || active.find(light) == active.end()) {
                ++entry.missingFrames;
                if (entry.missingFrames >= kMissingFrames) {
                    stale.push_back(light);
                }
                return;
            }
            entry.missingFrames = 0;

            if (entry.refFormID == 0 && nowMs >= entry.nextRefRetryMs) {
                const auto ref = ResolveLightRef(light);
                if (ref != 0) {
                    entry.refFormID = ref;
                    logger::info("Runtime entry ref resolved ptr={:x} ref={:08X}",
                                 reinterpret_cast<std::uintptr_t>(light), ref);
                }
                entry.nextRefRetryMs = nowMs + 1000;
            }
            entry.position = light->world.translate;

            if (entry.built) {
                const float amplitude = FlickerAmplitude(entry);
                const float posThreshold = std::max(4.0f, 2.0f * amplitude);
                const float radiusThreshold = entry.builtRadius * 0.02f;
                float liveRadius = entry.radius;
                if (auto* overlay = LBF::GetOverlay(light)) {
                    liveRadius = overlay->radius;
                }
                const auto dx = entry.position.x - entry.builtPosition.x;
                const auto dy = entry.position.y - entry.builtPosition.y;
                const auto dz = entry.position.z - entry.builtPosition.z;
                const bool moved = dx * dx + dy * dy + dz * dz > posThreshold * posThreshold;
                const bool resized = std::abs(liveRadius - entry.builtRadius) > radiusThreshold;
                if (moved || resized) {
                    if (!entry.driftDirty) {
                        entry.driftDirty = true;
                        entry.lastDirtyFrame = frame;
                        entry.lastDirtyTime = now;
                        logger::info(
                            "Light moved/resized ptr={:x} ref={:08X} pos=({:.1f},{:.1f},{:.1f}) "
                            "builtPos=({:.1f},{:.1f},{:.1f}) radius={:.1f} builtRadius={:.1f} flickerAmp={:.1f}",
                            reinterpret_cast<std::uintptr_t>(light), entry.refFormID, entry.position.x,
                            entry.position.y, entry.position.z, entry.builtPosition.x, entry.builtPosition.y,
                            entry.builtPosition.z, liveRadius, entry.builtRadius, amplitude);
                    } else if (now - entry.lastDirtyTime >= 0.5f) {
                        entry.driftDirty = false;
                        entry.lastDirtyTime = 0.0f;
                        rebuildQueued.push_back(light);
                    }
                } else if (entry.driftDirty) {
                    entry.driftDirty = false;
                    entry.lastDirtyTime = 0.0f;
                }
            }

            if (entry.state == BuildState::Pending || entry.state == BuildState::Settling ||
                entry.state == BuildState::Failed) {
                candidates.push_back({light, entry.generation, entry.state, entry.lastDirtyFrame, entry.lastDirtyTime,
                                      entry.nextBuildAttempt, entry.refFormID, entry.position});
            }
        });

        for (auto* light : rebuildQueued) {
            if (g_registry.RequestRebuild(light)) {
                Entry entry{};
                if (GetEntry(light, entry)) {
                    logger::info("rebuild queued ptr={:x} ref={:08X}", reinterpret_cast<std::uintptr_t>(light),
                                 entry.refFormID);
                } else {
                    logger::info("rebuild queued ptr={:x}", reinterpret_cast<std::uintptr_t>(light));
                }
            }
        }
        for (auto* light : stale) {
            if (g_registry.Erase(light)) {
                g_renderQueue.Push(Manager::EventKind::Release, light);
                logger::info("dropped stale ptr={:x} missingFrames={}", reinterpret_cast<std::uintptr_t>(light),
                             kMissingFrames);
            }
        }

        for (const auto& c : candidates) {
            if (c.state == BuildState::Failed && NowMs() < c.nextAttempt) continue;

            auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(c.refFormID);
            if (ref == nullptr) continue;
            auto* ni = ref->Get3D();
            auto* cell = ref->GetParentCell();
            if (ni == nullptr || cell == nullptr || !cell->IsAttached()) continue;

            const auto dx = c.position.x - playerPos.x;
            const auto dy = c.position.y - playerPos.y;
            const auto dz = c.position.z - playerPos.z;
            if (dx * dx + dy * dy + dz * dz > maxDistSq) continue;

            if (c.state == BuildState::Pending) {
                g_registry.MarkSettling(c.light, c.generation);
                continue;
            }

            if (frame - c.dirtyFrame < 3) continue;
            if (now - c.dirtyTime < g_settleSeconds.load()) continue;

            PendingJob job{};
            if (g_registry.RequestCollect(c.light, c.generation, job)) {
                RunCollect(std::move(job));
                return;
            }
        }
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

        RenderCollected();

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
        auto& runtimeData = renderer->data;
        auto* swapChain = reinterpret_cast<::IDXGISwapChain*>(runtimeData.renderWindows[0].swapChain);
        if (swapChain == nullptr) {
            logger::error("[LBF] Present hook: swap chain unavailable at kDataLoaded");
            return;
        }

        void** vtable = *reinterpret_cast<void***>(swapChain);
        constexpr std::uint32_t kPresentIndex = 8;
        const auto original =
            clib_utilsQTR::write_prologue_hook(reinterpret_cast<std::uintptr_t>(vtable[kPresentIndex]), &PresentHook);
        if (original == 0) {
            logger::error("[LBF] Present hook: write_prologue_hook failed");
            return;
        }

        g_presentOriginal = reinterpret_cast<PresentFn>(original);
        g_presentInstalled.store(true);
        logger::info("[LBF] Present hook installed vtableIndex={} original={:x} thread={}", kPresentIndex, original,
                     GetCurrentThreadId());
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
        logger::info("post-post-load: hooks ready");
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

}  // namespace Manager