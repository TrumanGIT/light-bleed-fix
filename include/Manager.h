#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Features/PointLightOcclusion/CubeDepthMap.h"
#include "RE/B/BSLight.h"
#include "RE/N/NiLight.h"
#include "RE/N/NiPoint3.h"
#include "RE/N/NiSmartPointer.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "REL/Version.h"

namespace Manager {

    using Clock = std::chrono::steady_clock;

    inline REL::Version g_runtimeVersion{};

    inline std::int64_t NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
    }

    enum class BuildState : std::uint8_t { Pending, Settling, Collected, Built, Failed };
    enum class SwingSource : std::uint8_t { None, Ligh, Observed };

    struct Entry {
        RE::FormID refFormID{};
        RE::NiPoint3 position{};
        float radius{};
        RE::FormID lighFormID{};
        std::uint32_t cubeSlot{};
        std::uint64_t lastDirtyFrame{};
        float lastDirtyTime{};
        RE::FormID cellID{};
        std::int64_t firstSeen{};
        std::int64_t nextRefRetryMs{};
        bool built{};
        bool rebuildRequested{};
        bool driftDirty{};
        std::uint32_t missingFrames{};
        bool slotsExhaustedLogged{};
        RE::NiPoint3 builtPosition{};
        float builtRadius{};
        std::int64_t builtMs{};
        std::uint32_t shapes{};
        std::uint32_t tris{};
        std::int64_t nextBuildAttempt{};
        std::uint32_t generation{};
        BuildState state{BuildState::Pending};
        std::int64_t stateSince{};
        std::int64_t collectMs{};
        std::int64_t renderMs{};
        std::uint32_t collectTid{};
        std::uint32_t renderTid{};
        std::int64_t collectedAt{};
        bool collectStaleLogged{};
        bool hasSlot{};
        RE::NiPoint3 rebuildPosition{};
        bool hasRebuildPosition{};

        // flicker swing calibration
        float knownAmplitude{};
        float observedSwing{};
        float swingLimit{};
        SwingSource swingSource{SwingSource::None};
        RE::NiPoint3 smoothedCenter{};
        RE::NiPoint3 windowSum{};
        float maxSwingDistance{};
        float centerUpdateTime{};
        std::uint32_t windowCount{};
        std::int64_t measurementStartMs{};
        bool measurementArmed{};
        bool measurementActive{};
        bool measurementStarted{};
        bool wasDisabled{};
    };

    struct PendingJob {
        RE::NiPointer<RE::NiLight> keep{};
        Entry entry{};
        std::vector<CubeDepthMap::CollectedGeometry> shapes;
        std::int64_t collectMs{};
        std::uint32_t collectTid{};
        std::int64_t collectedAt{};
        float builtRadius{};
        std::uint32_t shapesCount{};
        std::uint32_t tris{};
        std::uint32_t skippedNotTri{};
        std::uint32_t skippedOutside{};
        std::uint32_t skippedNoRenderer{};
        std::uint32_t skippedSkinned{};
        std::uint32_t skippedAlpha{};
        std::uint32_t skippedTooManyIndices{};
        std::uint32_t skippedNoRawData{};
        std::uint32_t skippedSmall{};
        std::uint32_t halfPrec{};
        std::uint32_t degenerate{};
        std::uint32_t misplaced{};
        std::uint32_t nonfinite{};
        std::vector<CubeDepthMap::ShapeDebug> nearest{};
        bool collected{};
    };

    class Registry {
    public:
        bool Register(RE::NiLight* a_light, Entry&& a_entry);
        bool Upsert(RE::NiLight* a_light, Entry&& a_entry);
        bool Erase(RE::NiLight* a_light);
        bool Contains(RE::NiLight* a_light) const;
        bool Get(RE::NiLight* a_light, Entry& a_out) const;
        std::size_t Size() const;
        void Clear();
        RE::FormID CellID(RE::NiLight* a_light) const;
        bool MarkDirty(RE::NiLight* a_light);

        bool RequestCollect(RE::NiLight* a_light, std::uint32_t a_generation, const RE::NiPoint3& a_position,
                            PendingJob& a_job);
        bool MarkSettling(RE::NiLight* a_light, std::uint32_t a_generation);
        bool CompleteCollect(RE::NiLight* a_light, std::uint32_t a_generation, CubeDepthMap::CollectResult&& a_result,
                             std::uint32_t a_collectTid, const char** a_dropReason);
        bool TakeCollected(RE::NiLight* a_light, std::uint32_t a_generation, PendingJob& a_out,
                           const char** a_dropReason);
        bool MarkBuilt(RE::NiLight* a_light, std::uint32_t a_generation, const PendingJob& a_job,
                       const CubeDepthMap::RenderOutcome& a_outcome);
        bool Fail(RE::NiLight* a_light, std::uint32_t a_generation, std::int64_t a_retryMs, const char* a_dropReason);
        bool RequestRebuild(RE::NiLight* a_light);
        void DropPendingForLightLocked(RE::NiLight* a_light, const char* a_reason);
        void DropAllPendingLocked(const char* a_reason);
        void DropPendingForLight(RE::NiLight* a_light, const char* a_reason);
        void DropAllPending(const char* a_reason);

        template <class Fn>
        void ForEach(Fn&& a_fn) {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto& [light, entry] : entries) {
                a_fn(light, entry);
            }
        }

    private:
        mutable std::mutex mutex;
        std::unordered_map<RE::NiLight*, Entry> entries;
        std::unordered_map<RE::NiLight*, std::unordered_map<std::uint32_t, PendingJob>> pending;
        std::atomic<std::uint32_t> nextGeneration{1};
    };

    enum class EventKind {
        Add,
        Release,
        Rebuild,
    };

    struct QueueEvent {
        EventKind kind{};
        RE::NiLight* light{};
    };

    class Queue {
    public:
        void Push(EventKind a_kind, RE::NiLight* a_light);
        bool Pop(QueueEvent& a_event);
        std::size_t Size() const;

    private:
        mutable std::mutex mutex;
        std::deque<QueueEvent> events;
    };

    class CellState {
    public:
        void OnEnter(RE::FormID a_cellID, bool a_interior);
        void ForceNow(RE::FormID a_cellID, bool a_interior);
        void Reset();

        bool HasEntered() const;
        std::int64_t EnterMs() const;
        std::int64_t MsSinceEnter() const;
        RE::FormID CellID() const;
        bool IsInterior() const;

    private:
        std::atomic<std::int64_t> enterMs{0};
        std::atomic<RE::FormID> cellID{0};
        std::atomic<bool> interior{false};
        std::atomic<bool> hasEntered{false};
    };

    inline Registry g_registry;
    inline Queue g_renderQueue;
    inline CellState g_cellState;

    void OnPostPostLoad();
    void OnDataLoaded();
    void OnPreLoadGame();
    void OnLoadGame();

    bool InitSwing(Entry& a_entry);
    void OnRefDisabled(RE::TESObjectREFR* a_ref);
    void OnRefEnabled(RE::TESObjectREFR* a_ref);

    std::size_t CountWithin(const RE::NiPoint3& a_position, float a_radius);
    void MarkNearbyDirty(RE::TESObjectREFR* a_ref);
    const char* FormTypeName(RE::FormType a_type);

    struct RegistryEntry {
        RE::NiLight* light{};
        Entry entry{};
    };

    void Snapshot(std::vector<RegistryEntry>& a_out);
    bool GetEntry(RE::NiLight* a_light, Entry& a_out);
    std::unordered_set<RE::NiLight*> GetActiveLights();
    RE::FormID ResolveLightRef(RE::NiLight* a_light);
    void FrameTick();
    void OnGameFrame(float delta);
    bool SceneWorkAllowed();
    void RequestRebuild(RE::NiLight* a_light);
    void InstallPresentHook();
    void NoteMainThread();

    inline std::atomic<std::int32_t> g_mainThreadId{0};
    inline std::atomic<bool> g_failed{false};
    inline std::atomic<bool> g_featureEnabled{true};
    inline std::atomic<bool> g_bindEveryDraw{false};
    inline std::atomic<bool> g_debugCounters{false};
    inline std::atomic<int> g_debugView{0};
    inline std::atomic<RE::NiLight*> g_selectedLight{nullptr};
    inline std::atomic<bool> g_rebuildRequested{false};
    inline std::atomic<float> g_contrast{1.0f};
    inline std::atomic<float> g_settleSeconds{0.3f};
    inline std::atomic<float> g_softness{4.0f};
    inline std::atomic<float> g_minOccluderRadius{300.0f};
    inline std::atomic<std::uint64_t> g_uIFrames{0};
    inline CubeDepthMap g_cubeDepthMap;

}  // namespace Manager

namespace LightBleedFix = Manager;