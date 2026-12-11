#pragma once
#include <string>
namespace Ini {
    std::string IniPath();
    bool DebugSceneCrossCheckEnabled();
    void WriteIniString(const char* a_key, const char* a_value);
    void SaveIni();
    void LoadSettings();
}