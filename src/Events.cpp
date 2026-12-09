#include "Events.h"

#include <atomic>
#include <cstdint>

#include "Manager.h"
#include "RE/B/BGSActorCellEvent.h"
#include "RE/B/BSTEvent.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESObjectCELL.h"

namespace {

class CellSink final : public RE::BSTEventSink<RE::BGSActorCellEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::BGSActorCellEvent* a_event, RE::BSTEventSource<RE::BGSActorCellEvent>*) override {
        if (a_event == nullptr) {
            return RE::BSEventNotifyControl::kContinue;
        }

        if (a_event->flags.underlying() == static_cast<std::uint32_t>(RE::BGSActorCellEvent::CellFlag::kLeave)) {
            return RE::BSEventNotifyControl::kContinue;
        }

        auto* cell = RE::TESObjectCELL::LookupByID<RE::TESObjectCELL>(a_event->cellID);
        const bool interior = cell != nullptr && cell->IsInteriorCell();
        Manager::g_cellState.OnEnter(a_event->cellID, interior);
        logger::info("cell enter cell={:08X} interior={} ms={}", a_event->cellID, interior, Manager::g_cellState.MsSinceEnter());
        return RE::BSEventNotifyControl::kContinue;
    }
};

CellSink g_cellSink;
std::atomic<bool> g_sinkRegistered{ false };

} // namespace

namespace Events {

bool EnsureSinkRegistered() {
    if (g_sinkRegistered.load()) {
        logger::info("cell sink already registered, skipping");
        return true;
    }

    auto* player = RE::PlayerCharacter::GetSingleton();
    if (player == nullptr) {
        logger::info("cell sink not registered: player singleton not available");
        return false;
    }

    auto* source = player->AsBGSActorCellEventSource();
    if (source == nullptr) {
        logger::info("cell sink not registered: event source not available");
        return false;
    }

    source->AddEventSink(&g_cellSink);
    g_sinkRegistered.store(true);
    logger::info("cell sink registered");
    return true;
}

} // namespace Events