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
    const auto call = g_presentCalls.fetch_add(1) + 1;
    if (call <= 3) {
        logger::info("[LBF] Present call={} thread={}", call, tid);
    }

    if (Manager::g_mainThreadId.load() != 0 && tid != g_mainThreadId.load()) {
        if (!g_presentThreadBad.exchange(true)) {
            logger::error("[LBF] Present thread {} != main thread {}; disabling scene work", tid,
                Manager::g_mainThreadId.load());
        }
        Manager::g_failed.store(true);
        return g_presentOriginal != nullptr ? g_presentOriginal(a_swapChain, a_sync, a_flags) : S_OK;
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

bool Registry::Register(RE::NiLight* a_light, Entry&& a_entry) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    return entries.emplace(a_light, std::move(a_entry)).second;
}

bool Registry::Upsert(RE::NiLight* a_light, Entry&& a_entry) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        entries.emplace(a_light, std::move(a_entry));
        return false;
    }
    logger::info("replaced stale entry ptr={:x} oldRef={:08X} newRef={:08X}",
        reinterpret_cast<std::uintptr_t>(a_light),
        it->second.refFormID,
        a_entry.refFormID);
    it->second = std::move(a_entry);
    return true;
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

bool Registry::Update(RE::NiLight* a_light, const Entry& a_entry) {
    if (a_light == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(a_light);
    if (it == entries.end()) {
        return false;
    }
    if (it->second.firstSeen != a_entry.firstSeen || it->second.refFormID != a_entry.refFormID) {
        return false;
    }
    it->second = a_entry;
    return true;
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
        if (!a_entry.built && a_entry.firstSeen <= cutoff && !a_entry.backstopLogged) {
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

bool UpdateBuilt(RE::NiLight* a_light, const Entry& a_entry) {
    return g_registry.Update(a_light, a_entry);
}

bool BuildOne() {
    RE::NiPointer<RE::NiLight> keep;
    Entry entry;
    bool found = false;
    const auto now = NowMs();

    g_registry.ForEach([&](RE::NiLight* a_light, const Entry& a_entry) {
        if (found) return;
        if (a_entry.built || now < a_entry.nextBuildAttempt) return;
        const bool eligible = (g_cellState.Loaded1s() && a_entry.cellID == g_cellState.CellID()) ||
            (now - a_entry.firstSeen >= 3000);
        if (!eligible) return;
        keep.reset(a_light);
        entry = a_entry;
        found = true;
    });

    if (!found) return false;

    const auto result = g_cubeDepthMap.BuildLight(keep.get(), entry);
    if (!result.success) {
        Entry failed = entry;
        failed.nextBuildAttempt = NowMs() + 1000;
        g_registry.Update(keep.get(), failed);
        return false;
    }

    Entry done = entry;
    done.built = true;
    done.rebuildRequested = false;
    done.cubeSlot = result.slot;
    done.builtPosition = keep.get()->world.translate;
    done.builtRadius = result.builtRadius;
    done.builtMs = result.ms;
    done.shapes = result.shapes;
    done.tris = result.tris;
    done.nextBuildAttempt = 0;

    if (!g_registry.Update(keep.get(), done)) {
        g_cubeDepthMap.ReleaseSlot(keep.get());
        return false;
    }

    logger::info("cube built ptr={:x} ref={:08X} slot={} pos=({},{},{}) radius={} shapesCollected={} "
        "skipped(notTri={} outside={} noRenderer={} skinned={} alpha={} tooManyIndices={} noRawData={}) "
        "halfPrec={} tris={} ms={}",
        reinterpret_cast<std::uintptr_t>(keep.get()), done.refFormID, result.slot,
        done.builtPosition.x, done.builtPosition.y, done.builtPosition.z, result.builtRadius,
        result.shapes, result.skippedNotTri, result.skippedOutside, result.skippedNoRenderer,
        result.skippedSkinned, result.skippedAlpha, result.skippedTooManyIndices,
        result.skippedNoRawData, result.halfPrec, result.tris, result.ms);
    return true;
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
        if (event.kind == EventKind::Remove) {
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
    g_registry.ForEach([a_light](RE::NiLight* light, Entry& entry) {
        if (light != a_light) return;
        entry.built = false;
        entry.rebuildRequested = true;
        entry.nextBuildAttempt = 0;
    });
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

    using AddSectionItemFn = SKSEMenuFramework::Model::AddSectionItemFunction;
    auto add = SKSEMenuFramework::Model::Internal::GetFunction<AddSectionItemFn>("AddSectionItem");
    if (add == nullptr) return;

    std::string path = std::string(SKSEMenuFramework::Model::Internal::key) + "/Light Bleed Fix";
    add(path.c_str(), &DrawLightBleedPage);
    registered = true;
    logger::info("[LBF] Light Bleed Fix page registered path={}", path);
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