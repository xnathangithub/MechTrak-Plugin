#pragma once
#include "json.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

// Everything the plugin sends to or asks of the MechTrak backend goes through here, on one
// background thread, so the game thread never waits on the internet. The thread never
// touches the plugin's session data: the game thread hands it finished request bodies, and
// results come back to the game thread through `runOnGameThread`.
//
//   Uploads     one pending snapshot per session (a newer one replaces the older, since
//               each is the whole session); retried with backoff when the request fails
//               or the server errors; held until a token arrives on 401; dropped on other
//               4xx (refused for good, e.g. 409 session already ended).
//   Fetches     GET /api/sessions/active, retried a few times; the callback runs on the
//               game thread with the session (null when there isn't one).
//   Heartbeat   every 30 s (first after 5 s), skipped during online matches; afterwards
//               `onHeartbeat` runs on the game thread with what the reply said about the
//               user's running session (used to load it if the plugin doesn't have it).
//
// No BakkesMod types in here: the plugin passes in how to reach the game thread and how to
// log, which also lets this be tested on its own.
class Backend {
public:
    using Json = nlohmann::json;
    using SessionCallback = std::function<void(const Json& session)>;
    // known: the backend said which session is active (newer backends); activeSessionId is
    // that session's id, empty if none. known false: older backend, nothing said.
    using HeartbeatCallback = std::function<void(bool known, const std::string& activeSessionId)>;

    void Start(std::function<void(std::function<void()>)> runOnGameThread,
        std::function<void(const std::string&)> log, std::string pluginVersion);
    // Stops the thread. Pending uploads get one last quick try first. Call on the game thread.
    void Stop();

    // ── called on the game thread ──
    void SetToken(const std::string& token);
    void SetInOnlineGame(bool inOnline) { inOnlineGame = inOnline; }
    void SetOnHeartbeat(HeartbeatCallback onGameThread);
    void UploadSnapshot(const std::string& sessionId, std::string snapshotJson);
    void FetchActiveSession(SessionCallback onGameThread, int tries = 3);

    // The token is also cached on disk (by the mechtrak_token cvar's change handler), for
    // when the cvar is empty at startup.
    static std::string TokenCachePath();
    static std::string ReadCachedToken();

private:
    using Clock = std::chrono::steady_clock;
    struct PendingUpload {
        std::string body;
        unsigned long long version = 0;   // bumps each time a newer snapshot replaces it
        int failures = 0;
        bool waitingForToken = false;
        Clock::time_point due;
    };
    struct PendingFetch {
        SessionCallback onGameThread;
        int triesLeft = 1;
        Clock::time_point due;
    };

    void Loop();
    void SendUpload(std::unique_lock<std::mutex>& lock, const std::string& sessionId);
    void SendFetch(std::unique_lock<std::mutex>& lock, PendingFetch fetch);
    void SendHeartbeat(std::unique_lock<std::mutex>& lock);
    void FlushOnStop(std::unique_lock<std::mutex>& lock);
    void Post(std::function<void()> fn);   // run on the game thread, unless stopped by then
    void Log(const std::string& msg);

    std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;
    bool running = false;
    bool stopping = false;
    std::string token;
    std::string version;
    std::map<std::string, PendingUpload> uploads;
    std::deque<PendingFetch> fetches;
    unsigned long long nextVersion = 1;
    Clock::time_point nextHeartbeat;
    Clock::time_point startedAt;
    HeartbeatCallback onHeartbeat;
    std::atomic<bool> inOnlineGame{ false };
    std::function<void(std::function<void()>)> runOnGameThread;
    std::function<void(const std::string&)> log;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(false);
};
