#include "pch.h"
#include "Session.h"
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>

std::string Session::GenerateId()
{
    auto now = std::chrono::system_clock::now();
    auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();
    return "session_" + std::to_string(timestamp);
}

std::string Session::BuildSnapshot(
    const std::string& sessionId,
    bool sessionActive,
    std::chrono::system_clock::time_point sessionStartTime,
    const std::map<int, ShotStats>& shotStats,
    const std::map<int, std::string>& shotTypes)
{
    json sessionData;
    sessionData["sessionId"] = sessionId;
    // The backend ignores status and the times below (it uses its own clock) but older
    // backends still read them, so they stay in the format.
    sessionData["status"] = sessionActive ? "active" : "completed";

    char timeBuffer[100];
    auto startTime_t = std::chrono::system_clock::to_time_t(sessionStartTime);
    std::strftime(timeBuffer, sizeof(timeBuffer), "%Y-%m-%dT%H:%M:%S", std::localtime(&startTime_t));
    sessionData["startTime"] = timeBuffer;

    auto now = std::chrono::system_clock::now();
    auto now_t = std::chrono::system_clock::to_time_t(now);
    std::strftime(timeBuffer, sizeof(timeBuffer), "%Y-%m-%dT%H:%M:%S", std::localtime(&now_t));
    sessionData["lastUpdated"] = timeBuffer;
    sessionData["durationMinutes"] = std::chrono::duration_cast<std::chrono::minutes>(now - sessionStartTime).count();

    int totalAttempts = 0, totalGoals = 0;
    for (const auto& [num, stats] : shotStats) {
        totalAttempts += stats.attempts;
        totalGoals += stats.goals;
    }
    sessionData["totalAttempts"] = totalAttempts;
    sessionData["totalGoals"] = totalGoals;
    sessionData["totalAccuracy"] = totalAttempts > 0 ? (float)totalGoals / totalAttempts * 100.0f : 0.0f;

    json shotsData = json::object();
    for (const auto& [shotNum, stats] : shotStats) {
        json shotData;
        shotData["attempts"] = stats.attempts;
        shotData["goals"] = stats.goals;
        shotData["attemptHistory"] = stats.attemptHistory;
        auto type = shotTypes.find(shotNum);
        shotData["shotType"] = type != shotTypes.end() ? type->second : "Unknown";
        shotData["accuracy"] = stats.attempts > 0 ? (float)stats.goals / stats.attempts * 100.0f : 0.0f;
        shotsData[std::to_string(shotNum)] = shotData;
    }
    sessionData["shots"] = shotsData;
    sessionData["totalShots"] = shotStats.size();
    return sessionData.dump();
}

void Session::SaveToFile(
    std::shared_ptr<CVarManagerWrapper> cvarManager,
    const std::string& sessionId,
    bool sessionActive,
    std::chrono::system_clock::time_point sessionStartTime,
    const std::map<int, ShotStats>& shotStats,
    const std::map<int, std::string>& shotTypes)
{
    char* appdata = std::getenv("APPDATA");
    if (!appdata) return;
    std::string folderPath = std::string(appdata) + "\\bakkesmod\\bakkesmod\\data\\rl_best_stats";
    try { std::filesystem::create_directories(folderPath); } catch (...) {}

    std::ofstream file(folderPath + "\\session_" + sessionId + ".json");
    if (!file.is_open()) { cvarManager->log("Error: could not write the session file"); return; }
    file << json::parse(BuildSnapshot(sessionId, sessionActive, sessionStartTime, shotStats, shotTypes)).dump(2);
    cvarManager->log("Session saved to " + folderPath);
}

bool Session::ApplyActive(
    const json& session,
    std::shared_ptr<CVarManagerWrapper> cvarManager,
    std::string& sessionId,
    bool& sessionActive,
    std::map<int, ShotStats>& shotStats,
    std::map<int, std::string>& shotTypes,
    int& currentShotNumber,
    std::map<int, int>& shotCaps)
{
    if (!session.is_object()) return false;
    // Read everything first, so a malformed session leaves the current state untouched
    std::map<int, ShotStats> stats;
    std::map<int, std::string> types;
    std::map<int, int> caps;
    std::string id;
    try {
        id = session.at("session_id").get<std::string>();
        for (auto& [shotNumStr, shotData] : session.at("shots_data").items()) {
            int shotNum = std::stoi(shotNumStr);
            ShotStats s;
            s.attempts = shotData.value("attempts", 0);
            s.goals = shotData.value("goals", 0);
            if (shotData.contains("attemptHistory") && shotData["attemptHistory"].is_array())
                for (bool result : shotData["attemptHistory"]) s.attemptHistory.push_back(result);
            stats[shotNum] = s;
            types[shotNum] = shotData.value("shotType", std::string("Unknown"));
            // Shot cap from the plan: move on to the next shot after this many attempts
            if (shotData.contains("cap") && shotData["cap"].is_number_integer() && shotData["cap"].get<int>() > 0)
                caps[shotNum] = shotData["cap"].get<int>();
        }
    } catch (const std::exception& e) {
        cvarManager->log("Error reading session: " + std::string(e.what()));
        return false;
    }

    sessionId = id;
    sessionActive = true;
    shotStats = std::move(stats);
    shotTypes = std::move(types);
    shotCaps = std::move(caps);
    if (!shotStats.empty()) currentShotNumber = shotStats.begin()->first;
    cvarManager->log("Loaded " + std::to_string(shotStats.size()) + " shots");
    return true;
}
