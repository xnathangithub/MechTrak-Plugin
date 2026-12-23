#include "pch.h"
#include "Settings.h"
#include "Backend.h"
#include <fstream>
#include <filesystem>

void Settings::CreateFile(std::shared_ptr<CVarManagerWrapper> cvarManager)
{
    char* appdata = getenv("APPDATA");
    if (!appdata) return;
    std::string settingsPath = std::string(appdata) +
        "\\bakkesmod\\bakkesmod\\plugins\\settings\\MechTrak.set";
    std::ofstream settingsFile(settingsPath, std::ios::trunc);
    if (!settingsFile.is_open()) {
        cvarManager->log("Failed to create settings file");
        return;
    }
    settingsFile << "MECH TRAK - mechtrak.xyz|APP DOWNLOAD REQUIRED\n";
    settingsFile.close();
    cvarManager->log("Settings file created!");
}

void Settings::RegisterCvars(std::shared_ptr<CVarManagerWrapper> cvarManager)
{
    cvarManager->registerCvar("mechtrak_key_flip_last", "F7", "Key to flip last attempt goal/miss");
    // Not saved to BakkesMod's config.cfg (last argument): a saved copy could bring back
    // another account's token after switching accounts. The app sends it over RCON and
    // writes data/mechtrak/mechtrak_token.json on every sign-in.
    cvarManager->registerCvar("mechtrak_token", "", "Plugin authentication token", true, false, 0, false, 0, false);

    // When the token cvar changes, cache it on disk (read back at startup if the cvar is empty)
    cvarManager->getCvar("mechtrak_token").addOnValueChanged(
        [cvarManager](std::string oldVal, CVarWrapper cvar) {
            std::string token = cvar.getStringValue();
            if (token.empty() || token == oldVal) return;
            std::string cacheFile = Backend::TokenCachePath();
            if (!cacheFile.empty()) {
                std::ofstream f(cacheFile);
                if (f.is_open()) {
                    f << "{\"token\":\"" << token << "\"}";
                    f.close();
                    cvarManager->log("MechTrak token saved, length: " + std::to_string(token.length()));
                }
            }
        });
}