#include "PCH.h"

#include "MCP.h"
#include "Manager.h"
#include "SKSEMenuFramework.h"

#include <cstdio>
#include <format>
#include <vector>

namespace {

    void __stdcall DrawLightBleedPage() {
        if (!SKSEMenuFramework::IsInstalled()) {
            ImGuiMCP::Text("SKSEMenuFramework is not installed");
            return;
        }

        bool enabled = Manager::g_featureEnabled.load();
        if (ImGuiMCP::Checkbox("Enable Light Bleed Fix", &enabled)) {
            Manager::g_featureEnabled.store(enabled);
            Manager::WriteIniString("Enabled", enabled ? "1" : "0");
        }

        bool bindEveryDraw = Manager::g_bindEveryDraw.load();
        if (ImGuiMCP::Checkbox("Bind SRVs every draw (BindEveryDraw)", &bindEveryDraw)) {
            Manager::g_bindEveryDraw.store(bindEveryDraw);
            Manager::WriteIniString("BindEveryDraw", bindEveryDraw ? "1" : "0");
        }

        bool debugCounters = Manager::g_debugCounters.load();
        if (ImGuiMCP::Checkbox("Debug counters (DebugCounters)", &debugCounters)) {
            Manager::g_debugCounters.store(debugCounters);
            Manager::WriteIniString("DebugCounters", debugCounters ? "1" : "0");
        }
        int debugView = Manager::g_debugView.load();
        static const char* debugViewItems[] = {"0 normal",      "1 unmatched=0",  "2 matched=0",
                                               "3 radius test", "4 stored=1 tap", "5 dist=1 tap"};
        if (ImGuiMCP::Combo("Debug view (DebugView)", &debugView, debugViewItems, 6)) {
            Manager::g_debugView.store(debugView);
            char debugViewIni[16];
            std::snprintf(debugViewIni, sizeof(debugViewIni), "%d", debugView);
            Manager::WriteIniString("DebugView", debugViewIni);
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
            Manager::WriteIniString("Softness", softnessIni);
        }

        float minOccluderRadius = Manager::g_minOccluderRadius.load();
        if (ImGuiMCP::SliderFloat("Min occluder radius", &minOccluderRadius, 0.0f, 1000.0f, "%.1f")) {
            Manager::g_minOccluderRadius.store(minOccluderRadius);
            char minOccluderIni[32];
            std::snprintf(minOccluderIni, sizeof(minOccluderIni), "%.1f", minOccluderRadius);
            Manager::WriteIniString("MinOccluderRadius", minOccluderIni);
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
            Manager::SaveIni();
            ImGuiMCP::Text("Saved");
        }

        Manager::g_uIFrames.fetch_add(1);
    }

}  // namespace

namespace MCP {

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

}  // namespace MCP
