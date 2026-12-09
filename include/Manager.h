#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "RE/B/BSLight.h"
#include "RE/N/NiLight.h"
#include "RE/N/NiPoint3.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESObjectLIGH.h"
#include "REL/Version.h"

namespace Manager {

using Clock = std::chrono::steady_clock;

inline REL::Version g_runtimeVersion{};

inline std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

struct Entry {
    RE::FormID refFormID{};
    RE::NiPoint3 position{};
    float radius{};
    std::uint32_t cubeSlot{};
    bool dirty{};
    std::int64_t dirtyTimestamp{};
    RE::FormID cellID{};
    std::int64_t firstSeen{};
    bool backstopLogged{};
    bool built{};
};

class Registry {
public:
    bool Register(RE::NiLight* a_light, Entry&& a_entry);
    bool Upsert(RE::NiLight* a_light, Entry&& a_entry);
    bool Erase(RE::NiLight* a_light);
    bool Contains(RE::NiLight* a_light) const;
    std::size_t Size() const;
    void Clear();
    RE::FormID CellID(RE::NiLight* a_light) const;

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
};

enum class EventKind {
    Add,
    Remove,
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
    bool Loaded1s() const;
    void MarkLoaded1s();

private:
    std::atomic<std::int64_t> enterMs{0};
    std::atomic<RE::FormID> cellID{0};
    std::atomic<bool> interior{false};
    std::atomic<bool> hasEntered{false};
    std::atomic<bool> loaded1sLogged{false};
};

inline Registry g_registry;
inline Queue g_queue;
inline CellState g_cellState;

void Start();
void Stop();

void OnPostPostLoad();
void OnDataLoaded();
void OnPreLoadGame();
void OnLoadGame();
void Tick();

std::size_t CountWithin(const RE::NiPoint3& a_position, float a_radius);
void MarkNearbyDirty(const RE::TESObjectREFR* a_ref, bool a_static);
const char* FormTypeName(RE::FormType a_type);

} // namespace Manager