#include "PCH.h"

#include "Ini.h"

#include <Windows.h>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "Manager.h"

namespace Ini {

    std::string IniPath() {
        char path[MAX_PATH]{};
        HMODULE module{};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCSTR>(&Manager::NowMs), &module)) {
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

}  // namespace Ini