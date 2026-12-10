#include "logger.h"
#include "Manager.h"
#include <SKSE/Interfaces.h>

SKSEPluginInfo(
    PluginName("LightBleedFix")
    PluginVersion(REL::Version{ 0, 1, 0, 0 })
    UsesAddressLibrary()
    UsesNoStructs()
);

void OnMessage(SKSE::MessagingInterface::Message* a_message) {
    switch (a_message->type) {
    case SKSE::MessagingInterface::kPostPostLoad:
        Manager::OnPostPostLoad();
        break;
    case SKSE::MessagingInterface::kDataLoaded:
        Manager::OnDataLoaded();
        break;
    case SKSE::MessagingInterface::kPreLoadGame:
        Manager::OnPreLoadGame();
        break;
    case SKSE::MessagingInterface::kNewGame:
    case SKSE::MessagingInterface::kPostLoadGame:
        Manager::OnLoadGame();
        break;
    default:
        break;
    }
}

SKSEPluginLoad(const SKSE::LoadInterface *skse) {

    SetupLog();
    logger::info("Plugin loaded");
    SKSE::Init(skse);
    Manager::g_runtimeVersion = skse->RuntimeVersion();
    logger::info("runtime version={}", Manager::g_runtimeVersion.string("."));
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    return true;
}
