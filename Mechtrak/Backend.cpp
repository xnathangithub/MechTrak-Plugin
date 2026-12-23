#include "pch.h"
#include "Backend.h"
#include "Http.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
// (std::min) / (std::max) in parentheses: windows.h (via pch.h) defines min and max macros

namespace {
    using namespace std::chrono_literals;

    const auto FIRST_HEARTBEAT = 5s;
    const auto HEARTBEAT_EVERY = 30s;
    const auto FETCH_RETRY_AFTER = 2s;
    // A slow backend (Railway waking up) can take a while, but nothing waits on these
    const HttpTimeouts NORMAL{ 3000, 3000, 5000, 8000 };
    const HttpTimeouts HEARTBEAT{ 3000, 3000, 3000, 3000 };
    // Last try at shutdown: kept short so closing the game isn't held up
    const HttpTimeouts ON_STOP{ 1500, 1500, 2000, 2000 };

    std::chrono::seconds RetryDelay(int failures) {
        static const int steps[] = { 2, 5, 10, 30 };
        return std::chrono::seconds(steps[(std::min)(failures, 4) - 1]);
    }
    // Worth trying again: no response at all, rate limited, or the server erroring
    bool Retryable(int status) { return status == 0 || status == 429 || status >= 500; }
}

void Backend::Start(std::function<void(std::function<void()>)> runOnGame,
    std::function<void(const std::string&)> logFn, std::string pluginVersion)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (running) return;
    runOnGameThread = std::move(runOnGame);
    log = std::move(logFn);
    version = std::move(pluginVersion);
    startedAt = Clock::now();
    nextHeartbeat = startedAt + FIRST_HEARTBEAT;
    *alive = true;
    running = true;
    stopping = false;
    thread = std::thread(&Backend::Loop, this);
}

void Backend::Stop()
{
    *alive = false;   // nothing posted from here on reaches the game thread
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!running) return;
        stopping = true;
    }
    wake.notify_all();
    if (thread.joinable()) thread.join();
    std::lock_guard<std::mutex> lock(mutex);
    running = false;
}

void Backend::SetToken(const std::string& newToken)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (newToken == token) return;
        token = newToken;
        // Heartbeat with the new token right away (e.g. after switching accounts), so the
        // app sees this account's plugin within seconds instead of up to 30. Not before the
        // usual first heartbeat, though (the token is also set at startup).
        nextHeartbeat = (std::min)(nextHeartbeat, (std::max)(startedAt + FIRST_HEARTBEAT, Clock::now()));
        // Uploads refused for lack of a token can go now
        for (auto& [id, upload] : uploads) {
            if (upload.waitingForToken) { upload.waitingForToken = false; upload.due = Clock::now(); }
        }
    }
    wake.notify_all();
}

void Backend::SetOnHeartbeat(HeartbeatCallback onGameThread)
{
    std::lock_guard<std::mutex> lock(mutex);
    onHeartbeat = std::move(onGameThread);
}

void Backend::UploadSnapshot(const std::string& sessionId, std::string snapshotJson)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto& upload = uploads[sessionId];
        upload.body = std::move(snapshotJson);
        upload.version = nextVersion++;
        // Send right away, unless it's backing off after failures (then the newer snapshot
        // just goes out at the next retry instead of the older one)
        if (upload.failures == 0) upload.due = Clock::now();
    }
    wake.notify_all();
}

void Backend::FetchActiveSession(SessionCallback onGameThread, int tries)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        fetches.push_back({ std::move(onGameThread), (std::max)(tries, 1), Clock::now() });
    }
    wake.notify_all();
}

// ── background thread ─────────────────────────────────────────────────────────
// One request per pass, then everything is looked at again, so new work and the clock
// are always re-checked between requests. The lock is released for every request.
void Backend::Loop()
{
    std::unique_lock<std::mutex> lock(mutex);
    while (!stopping) {
        auto now = Clock::now();

        auto fetch = std::find_if(fetches.begin(), fetches.end(), [&](const PendingFetch& f) { return f.due <= now; });
        if (fetch != fetches.end()) {
            PendingFetch f = std::move(*fetch);
            fetches.erase(fetch);
            SendFetch(lock, std::move(f));
            continue;
        }

        auto upload = std::find_if(uploads.begin(), uploads.end(), [&](const auto& u) {
            return !u.second.waitingForToken && u.second.due <= now; });
        if (upload != uploads.end()) {
            SendUpload(lock, upload->first);
            continue;
        }

        if (now >= nextHeartbeat) {
            nextHeartbeat = now + HEARTBEAT_EVERY;
            SendHeartbeat(lock);
            continue;
        }

        // Nothing due: sleep until the next thing is, or until new work arrives
        auto next = nextHeartbeat;
        for (const auto& f : fetches) next = (std::min)(next, f.due);
        for (const auto& [id, u] : uploads) if (!u.waitingForToken) next = (std::min)(next, u.due);
        wake.wait_until(lock, next);
    }
    FlushOnStop(lock);
}

void Backend::SendUpload(std::unique_lock<std::mutex>& lock, const std::string& sessionId)
{
    const auto& pending = uploads.at(sessionId);
    std::string body = pending.body;
    unsigned long long sentVersion = pending.version;
    std::string tok = token;

    lock.unlock();
    HttpResult r = HttpRequest(L"POST", L"/api/sessions", body, tok, version, NORMAL);
    lock.lock();

    auto it = uploads.find(sessionId);
    if (it == uploads.end()) return;
    auto& upload = it->second;
    bool newerWaiting = upload.version != sentVersion;   // a newer snapshot came in meanwhile

    if (r.status >= 200 && r.status < 300) {
        Log("Session uploaded successfully!");
        if (newerWaiting) { upload.failures = 0; upload.due = Clock::now(); }
        else uploads.erase(it);
    } else if (r.status == 401) {
        Log("[MechTrak] Upload not signed in (401): waiting for the plugin token");
        upload.waitingForToken = true;
        upload.failures = 0;
    } else if (Retryable(r.status)) {
        upload.failures++;
        upload.due = Clock::now() + RetryDelay(upload.failures);
        Log("[MechTrak] Upload failed (" + (r.status ? std::to_string(r.status) : std::string("no response"))
            + "), retrying in " + std::to_string(RetryDelay(upload.failures).count()) + "s");
    } else {
        // Refused for good (e.g. 409: the session ended a while ago). A newer snapshot is
        // still worth a try; otherwise drop it.
        Log("Upload failed: " + std::to_string(r.status) + " " + r.body.substr(0, 200));
        if (newerWaiting) { upload.failures = 0; upload.due = Clock::now(); }
        else uploads.erase(it);
    }
}

void Backend::SendFetch(std::unique_lock<std::mutex>& lock, PendingFetch fetch)
{
    std::string tok = token;
    lock.unlock();
    HttpResult r = HttpRequest(L"GET", L"/api/sessions/active", "", tok, version, NORMAL);
    lock.lock();

    if (r.status == 200) {
        Json session;   // null if there's no active session
        try {
            Json response = Json::parse(r.body);
            if (response.value("success", false) && response.contains("session")) session = response["session"];
        } catch (const std::exception& e) {
            Log(std::string("Error parsing session: ") + e.what());
            return;
        }
        auto cb = std::move(fetch.onGameThread);
        Post([cb, session]() { cb(session); });
    } else if (Retryable(r.status) && fetch.triesLeft > 1) {
        fetch.triesLeft--;
        fetch.due = Clock::now() + FETCH_RETRY_AFTER;
        fetches.push_back(std::move(fetch));
    } else {
        Log("[MechTrak] Couldn't load the active session ("
            + (r.status ? std::to_string(r.status) : std::string("no response")) + ")");
    }
}

void Backend::SendHeartbeat(std::unique_lock<std::mutex>& lock)
{
    if (inOnlineGame.load()) return;   // not needed during online matches
    std::string tok = token;
    auto then = onHeartbeat;
    lock.unlock();
    HttpResult r = HttpRequest(L"POST", L"/api/heartbeat", "{}", tok, version, HEARTBEAT);
    lock.lock();
    if (!then) return;
    // Which session the backend says is running (newer backends send active_session_id)
    bool known = false;
    std::string activeId;
    if (r.status == 200) {
        try {
            Json reply = Json::parse(r.body);
            auto it = reply.find("active_session_id");
            if (it != reply.end()) {
                known = true;
                if (it->is_string()) activeId = it->get<std::string>();
            }
        } catch (...) {}
    }
    Post([then, known, activeId]() { then(known, activeId); });
}

void Backend::FlushOnStop(std::unique_lock<std::mutex>& lock)
{
    std::string tok = token;
    std::map<std::string, PendingUpload> left;
    left.swap(uploads);
    lock.unlock();
    for (const auto& [id, upload] : left) {
        if (!tok.empty()) HttpRequest(L"POST", L"/api/sessions", upload.body, tok, version, ON_STOP);
    }
    lock.lock();
}

void Backend::Post(std::function<void()> fn)
{
    if (!runOnGameThread) return;
    auto stillAlive = alive;
    runOnGameThread([stillAlive, fn]() { if (*stillAlive) fn(); });
}

void Backend::Log(const std::string& msg)
{
    auto logFn = log;
    if (logFn) Post([logFn, msg]() { logFn(msg); });
}

// ── token cache file ──────────────────────────────────────────────────────────
std::string Backend::TokenCachePath()
{
    char* appdata = std::getenv("APPDATA");
    if (!appdata) return "";
    std::string folder = std::string(appdata) + "\\bakkesmod\\bakkesmod\\data\\mechtrak";
    try { std::filesystem::create_directories(folder); } catch (...) {}
    return folder + "\\mechtrak_token.json";
}

std::string Backend::ReadCachedToken()
{
    std::string path = TokenCachePath();
    if (path.empty()) return "";
    std::ifstream f(path);
    if (!f.is_open()) return "";
    try {
        Json j = Json::parse(f);
        if (j.contains("token") && j["token"].is_string()) return j["token"].get<std::string>();
    } catch (...) {}
    return "";
}
