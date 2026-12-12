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
#include "Ini.h"
#include "MCP.h"
#include "Overlay.h"
#include "RE/B/BSShaderManager.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/R/Renderer.h"
#include "RE/S/ShadowSceneNode.h"
#include "RE/T/TESObjectCELL.h"
#include "SKSE/API.h"
#include "clibqtrutils/hooks.h"

namespace Manager {
    namespace {

        std::atomic<std::uint64_t> g_frameCounter{0};
        const auto g_clockStart = Clock::now();
        std::int64_t g_lastCrossCheck{};

        float NowSeconds() { return std::chrono::duration<float>(Clock::now() - g_clockStart).count(); }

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

    bool Manager::InitSwing(Entry& a_entry) {
        a_entry.knownAmplitude = 0.0f;
        if (a_entry.lighFormID != 0) {
            if (auto* ligh = RE::TESObjectLIGH::LookupByID<RE::TESObjectLIGH>(a_entry.lighFormID)) {
                a_entry.knownAmplitude = ligh->data.flickerMovementAmplitude;
            }
        }

        if (a_entry.knownAmplitude > 0.0f) {
            a_entry.swingSource = SwingSource::Ligh;
            a_entry.swingLimit = std::max(16.0f, 2.0f * a_entry.knownAmplitude);
            a_entry.smoothedCenter = a_entry.position;
            a_entry.centerUpdateTime = NowSeconds();
            a_entry.measurementArmed = false;
            a_entry.measurementActive = false;
            a_entry.measurementStarted = false;
            a_entry.maxSwingDistance = 0.0f;
            a_entry.windowCount = 0;

            if (a_entry.knownAmplitude > 48.0f) {
                logger::info("swing source=ligh({:.1f}) > 48, skipping light ref={:08X} ligh={:08X}",
                             a_entry.knownAmplitude, a_entry.refFormID, a_entry.lighFormID);
                return false;
            }

            logger::info("swing source=ligh({:.1f})", a_entry.knownAmplitude);
            return true;
        }

        a_entry.swingSource = SwingSource::None;
        a_entry.swingLimit = 16.0f;
        a_entry.measurementArmed = true;
        a_entry.measurementActive = false;
        a_entry.measurementStarted = false;
        a_entry.maxSwingDistance = 0.0f;
        a_entry.windowCount = 0;
        a_entry.windowSum = a_entry.position;
        a_entry.smoothedCenter = a_entry.position;
        a_entry.centerUpdateTime = NowSeconds();
        return true;
    }

    void Manager::OnRefDisabled(RE::TESObjectREFR* a_ref) {
        if (!a_ref) return;
        const auto refID = a_ref->GetFormID();
        g_registry.ForEach([refID](RE::NiLight*, Entry& e) {
            if (e.refFormID == refID) e.wasDisabled = true;
        });
    }

    void Manager::OnRefEnabled(RE::TESObjectREFR* a_ref) {
        if (!a_ref) return;
        const auto refID = a_ref->GetFormID();
        g_registry.ForEach([refID](RE::NiLight*, Entry& e) {
            if (e.refFormID != refID || !e.wasDisabled) return;
            e.wasDisabled = false;

            if (e.swingSource == SwingSource::Ligh) {
                e.smoothedCenter = e.position;
                e.centerUpdateTime = NowSeconds();
                return;
            }

            e.measurementArmed = true;
            e.measurementActive = false;
            e.measurementStarted = false;
            e.maxSwingDistance = 0.0f;
            e.windowCount = 0;
            e.windowSum = e.position;
            e.smoothedCenter = e.position;
            e.centerUpdateTime = NowSeconds();
            e.driftDirty = false;
            e.lastDirtyTime = 0.0f;
        });
    }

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

    bool Registry::RequestCollect(RE::NiLight* a_light, std::uint32_t a_generation, const RE::NiPoint3& a_position,
                                  PendingJob& a_job) {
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
        job.entry.position = a_position;
        job.entry.state = BuildState::Settling;
        job.entry.stateSince = NowMs();
        job.collected = false;
        job.keep = RE::NiPointer<RE::NiLight>(a_light);
        pending[a_light][a_generation] = job;
        a_job = pending[a_light][a_generation];
        a_job.entry.position = a_position;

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
        entry.hasRebuildPosition = false;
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

    void OnGameFrame(float a_delta) {
        const auto frame = g_frameCounter.fetch_add(1) + 1;
        (void)a_delta;

        if (!g_featureEnabled.load() || g_failed.load()) return;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player == nullptr) return;

        if (Ini::DebugSceneCrossCheckEnabled() && NowMs() - g_lastCrossCheck >= 1000) {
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
            RE::NiPoint3 rebuildPosition{};
        };

        std::vector<Candidate> candidates;
        std::vector<RE::NiLight*> rebuildQueued;
        std::vector<RE::NiLight*> stale;
        std::vector<RE::NiLight*> skipped;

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
                // One-time 3s window: EMA drives the ongoing center, window mean sets the first rebuild point.
                if (entry.measurementArmed && !entry.measurementStarted && entry.swingSource != SwingSource::Ligh) {
                    entry.measurementStarted = true;
                    entry.measurementActive = true;
                    entry.measurementStartMs = nowMs;
                    entry.windowSum = entry.position;
                    entry.windowCount = 1;
                    entry.maxSwingDistance = 0.0f;
                    entry.smoothedCenter = entry.position;
                    entry.centerUpdateTime = now;
                    entry.driftDirty = false;
                    entry.lastDirtyTime = 0.0f;
                }

                const float dt = now - entry.centerUpdateTime;
                if (dt > 0.0f) {
                    const float alpha = 1.0f - std::exp(-dt / 1.0f);
                    entry.smoothedCenter.x += (entry.position.x - entry.smoothedCenter.x) * alpha;
                    entry.smoothedCenter.y += (entry.position.y - entry.smoothedCenter.y) * alpha;
                    entry.smoothedCenter.z += (entry.position.z - entry.smoothedCenter.z) * alpha;
                    entry.centerUpdateTime = now;

                    if (entry.measurementActive) {
                        entry.windowSum.x += entry.position.x;
                        entry.windowSum.y += entry.position.y;
                        entry.windowSum.z += entry.position.z;
                        ++entry.windowCount;

                        const auto delta = entry.position - entry.smoothedCenter;
                        entry.maxSwingDistance = std::max(entry.maxSwingDistance, delta.GetDistance());
                    }
                }

                if (entry.measurementActive && nowMs - entry.measurementStartMs >= 3000) {
                    const float count = static_cast<float>(entry.windowCount);
                    entry.smoothedCenter = {entry.windowSum.x / count, entry.windowSum.y / count,
                                            entry.windowSum.z / count};

                    entry.observedSwing = entry.maxSwingDistance;
                    entry.swingLimit = std::max(16.0f, 1.5f * entry.observedSwing);
                    entry.swingSource = SwingSource::Observed;
                    entry.measurementActive = false;
                    entry.measurementArmed = false;
                    entry.driftDirty = false;
                    entry.lastDirtyTime = 0.0f;

                    if (entry.observedSwing > 48.0f) {
                        logger::info("swing source=observed({:.1f}) > 48, skipping light ref={:08X} ligh={:08X}",
                                     entry.observedSwing, entry.refFormID, entry.lighFormID);
                        skipped.push_back(light);
                    } else {
                        logger::info("swing source=observed({:.1f})", entry.observedSwing);

                        if (entry.smoothedCenter.GetSquaredDistance(entry.builtPosition) > 4.0f) {
                            entry.rebuildPosition = entry.smoothedCenter;
                            entry.hasRebuildPosition = true;
                            entry.driftDirty = true;
                            entry.lastDirtyTime = now;
                            rebuildQueued.push_back(light);
                        }
                    }
                }

                if (!entry.measurementActive && !entry.hasRebuildPosition) {
                    // Compare the lagged center to the last build, not the live position: flicker around a
                    // steady center must not rebuild, while real drift does.
                    const bool moved = entry.smoothedCenter.GetSquaredDistance(entry.builtPosition) >
                                       entry.swingLimit * entry.swingLimit;
                    if (moved) {
                        if (!entry.driftDirty) {
                            entry.driftDirty = true;
                            entry.lastDirtyFrame = frame;
                            entry.lastDirtyTime = now;
                            logger::info(
                                "Light moved ptr={:x} ref={:08X} center=({:.1f},{:.1f},{:.1f}) "
                                "built=({:.1f},{:.1f},{:.1f}) limit={:.1f}",
                                reinterpret_cast<std::uintptr_t>(light), entry.refFormID, entry.smoothedCenter.x,
                                entry.smoothedCenter.y, entry.smoothedCenter.z, entry.builtPosition.x,
                                entry.builtPosition.y, entry.builtPosition.z, entry.swingLimit);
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
            }

            if (entry.state == BuildState::Pending || entry.state == BuildState::Settling ||
                entry.state == BuildState::Failed) {
                const auto rebuildPos = entry.hasRebuildPosition
                                            ? entry.rebuildPosition
                                            : (entry.built ? entry.smoothedCenter : entry.position);
                candidates.push_back({light, entry.generation, entry.state, entry.lastDirtyFrame, entry.lastDirtyTime,
                                      entry.nextBuildAttempt, entry.refFormID, entry.position, rebuildPos});
            }
        });

        for (auto* light : skipped) {
            if (g_registry.Erase(light)) {
                g_renderQueue.Push(Manager::EventKind::Release, light);
            }
        }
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
            if (g_registry.RequestCollect(c.light, c.generation, c.rebuildPosition, job)) {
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
        auto& runtimeData = renderer->GetRuntimeData();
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

    void OnPostPostLoad() {
        Ini::LoadSettings();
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
        MCP::RegisterPage();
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
        MCP::RegisterPage();
        Events::EnsureSinkRegistered();
    }

}  // namespace Manager