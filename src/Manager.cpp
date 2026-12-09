#include "Manager.h"

#include <Windows.h>
#include <thread>

#include "Events.h"
#include "Hooks.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESObjectCELL.h"

namespace Manager {
namespace {

std::atomic<bool> g_running{ false };
std::thread g_worker;

} // namespace

bool Registry::Register(RE::NiLight* a_light, Entry&& a_entry) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    return entries.emplace(a_light, std::move(a_entry)).second;
}

bool Registry::Erase(RE::NiLight* a_light) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    return entries.erase(a_light) != 0;
}

bool Registry::Contains(RE::NiLight* a_light) const {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    return entries.find(a_light) != entries.end();
}

std::size_t Registry::Size() const {
    std::lock_guard<std::mutex> lock(mutex);
    return entries.size();
}

void Registry::Clear() {
    std::lock_guard<std::mutex> lock(mutex);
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
            logger::info("queue add ptr={:x} registered={}",
                reinterpret_cast<std::uintptr_t>(event.light),
                event.light != nullptr && g_registry.Contains(event.light));
        } else if (event.kind == EventKind::Remove) {
            logger::info("queue remove ptr={:x} registered={}",
                reinterpret_cast<std::uintptr_t>(event.light),
                event.light != nullptr && g_registry.Contains(event.light));
        } else {
            logger::info("queue rebuild marked");
        }
    }

    if (g_cellState.HasEntered() && !g_cellState.Loaded1s()) {
        const auto now = NowMs();
        const auto age = now - g_cellState.EnterMs();
        if (age >= 1000) {
            g_cellState.MarkLoaded1s();
            logger::info("cell loaded after 1 s cell={:08X} interior={} msSinceEnter={}",
                g_cellState.CellID(), g_cellState.IsInterior(), age);
        }
    }

    const auto cutoff = NowMs() - 3000;
    g_registry.ForEach([](RE::NiLight* a_light, Entry& a_entry) {
        if (!a_entry.built && a_entry.firstSeen <= cutoff && !a_entry.backstopLogged) {
            a_entry.backstopLogged = true;
            logger::info("registered light not built after 3 s ptr={:x} ref={:08X} cell={:08X} firstSeen={} ageMs={}",
                reinterpret_cast<std::uintptr_t>(a_light),
                a_entry.refFormID,
                a_entry.cellID,
                a_entry.firstSeen,
                NowMs() - a_entry.firstSeen);
        }
    });
}

void OnPostPostLoad() {
    if (!Hooks::Install()) {
        logger::error("hook installation failed");
    }
    Events::EnsureSinkRegistered();
    Start();
    logger::info("post-post-load: hooks and stage1 worker ready");
}

void OnDataLoaded() {
    Events::EnsureSinkRegistered();
}

void OnPreLoadGame() {
    g_registry.Clear();
    g_cellState.Reset();
    logger::info("pre-load: registry and cell state cleared");
}

void OnLoadGame() {
    g_registry.Clear();
    g_cellState.Reset();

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
    Events::EnsureSinkRegistered();
}

} // namespace Manager