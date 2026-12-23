#pragma once
#include "bakkesmod/plugin/bakkesmodplugin.h"
#include "json.hpp"
#include "ShotStats.h"
#include <map>
#include <string>
#include <chrono>

using json = nlohmann::json;

// Session data in the shapes the backend uses. No networking here: Backend sends and
// fetches, on its own thread.
class Session {
public:
    static std::string GenerateId();

    // The whole session as POST /api/sessions takes it (the plugin's snapshot format).
    static std::string BuildSnapshot(
        const std::string& sessionId,
        bool sessionActive,
        std::chrono::system_clock::time_point sessionStartTime,
        const std::map<int, ShotStats>& shotStats,
        const std::map<int, std::string>& shotTypes
    );

    // Writes the snapshot to bakkesmod/data/rl_best_stats (the stats_save command).
    static void SaveToFile(
        std::shared_ptr<CVarManagerWrapper> cvarManager,
        const std::string& sessionId,
        bool sessionActive,
        std::chrono::system_clock::time_point sessionStartTime,
        const std::map<int, ShotStats>& shotStats,
        const std::map<int, std::string>& shotTypes
    );

    // Loads a session object from GET /api/sessions/active into the plugin's state, moving
    // to its first shot. Returns false (and changes nothing) if it can't be read.
    static bool ApplyActive(
        const json& session,
        std::shared_ptr<CVarManagerWrapper> cvarManager,
        std::string& sessionId,
        bool& sessionActive,
        std::map<int, ShotStats>& shotStats,
        std::map<int, std::string>& shotTypes,
        int& currentShotNumber,
        std::map<int, int>& shotCaps   // attempts limit per shot (missing = no cap)
    );
};
