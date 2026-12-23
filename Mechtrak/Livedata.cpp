#include "pch.h"
#include "Livedata.h"
#include <winhttp.h>
#include <string>
#include <sstream>
#include <iomanip>
#include <chrono>

#pragma comment(lib, "winhttp.lib")

// ── Static member definitions ─────────────────────────────────────────────────
std::mutex              LiveData::s_mutex;
std::condition_variable LiveData::s_cv;
std::thread             LiveData::s_thread;
std::atomic<bool>       LiveData::s_running{ false };
bool                    LiveData::s_pending{ false };
std::string             LiveData::s_pendingJson;
std::mutex              LiveData::s_noticeMutex;
std::string             LiveData::s_notice;
int                     LiveData::s_noticeId{ 0 };
std::atomic<long long>  LiveData::s_overlayOnUntil{ 0 };

static long long SteadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// JSON string contents: quotes, backslashes and control characters escaped
static std::string JsonEscape(const std::string& in)
{
    std::string out;
    for (unsigned char c : in) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c < 0x20) out += ' ';
        else out += (char)c;
    }
    return out;
}

bool LiveData::OverlayShowing() { return SteadyMs() < s_overlayOnUntil.load(); }

bool LiveData::Notify(const std::string& text)
{
    if (!OverlayShowing()) return false;
    std::lock_guard<std::mutex> lock(s_noticeMutex);
    s_notice = text;
    s_noticeId++;
    return true;
}

// ── Lifecycle ─────────────────────────────────────────────────────────────────
void LiveData::Init()
{
    s_running = true;
    s_thread = std::thread(&LiveData::WorkerLoop);
}

void LiveData::Shutdown()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_running = false;
    }
    s_cv.notify_one();
    if (s_thread.joinable()) s_thread.join();
}

// ── Worker thread — sends latest snapshot, discards stale ones ───────────────
void LiveData::WorkerLoop()
{
    while (s_running) {
        std::string json;
        {
            std::unique_lock<std::mutex> lock(s_mutex);
            s_cv.wait(lock, [] { return s_pending || !s_running.load(); });
            if (!s_running) break;
            json = std::move(s_pendingJson);
            s_pending = false;
        }
        PostToTauri(json);
    }
}

// ── JSON builder ──────────────────────────────────────────────────────────────
std::string LiveData::BuildJson(
    std::map<int, ShotStats>& shotStats,
    std::map<int, std::string>& shotTypes,
    int currentShotNumber,
    bool isInTraining,
    const std::map<int, int>* shotCaps)
{
    int shotAttempts = 0, shotGoals = 0;
    std::string recent;   // last 10 results for the current shot, oldest first: '1' goal, '0' miss
    int totalAttempts = 0, totalGoals = 0;

    for (auto& [num, s] : shotStats) {
        totalAttempts += s.attempts;
        totalGoals += s.goals;
        if (num == currentShotNumber) {
            shotAttempts = s.attempts;
            shotGoals = s.goals;
            size_t start = s.attemptHistory.size() > 10 ? s.attemptHistory.size() - 10 : 0;
            for (size_t i = start; i < s.attemptHistory.size(); i++)
                recent += s.attemptHistory[i] ? '1' : '0';
        }
    }

    // Position of the current shot in the plan (1-based) and how many shots it has
    int shotIndex = 0, shotCount = (int)shotTypes.size();
    {
        int i = 0;
        for (auto& [num, name] : shotTypes) {
            i++;
            if (num == currentShotNumber) { shotIndex = i; break; }
        }
    }

    int shotCap = 0;
    if (shotCaps) {
        auto it = shotCaps->find(currentShotNumber);
        if (it != shotCaps->end() && it->second > 0) shotCap = it->second;
    }

    float sessionAccuracy = shotAttempts > 0
        ? (float)shotGoals / shotAttempts * 100.0f : 0.0f;

    // Get shot name, escape quotes for JSON safety
    std::string shotName = "Unknown";
    if (shotTypes.count(currentShotNumber)) {
        shotName = shotTypes[currentShotNumber];
    }
    std::string escapedName = JsonEscape(shotName);
    std::string notice;
    int noticeId;
    {
        std::lock_guard<std::mutex> lock(s_noticeMutex);
        notice = JsonEscape(s_notice);
        noticeId = s_noticeId;
    }

    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2);
    // The controller and car fields are always zero (the plugin doesn't read inputs), but the
    // launcher's parser requires them, so they stay in the message
    ss << "{"
        << "\"throttle\":0.0,"
        << "\"steer\":0.0,"
        << "\"pitch\":0.0,"
        << "\"yaw\":0.0,"
        << "\"roll\":0.0,"
        << "\"jump\":false,"
        << "\"boost\":false,"
        << "\"handbrake\":false,"
        << "\"dodge_forward\":0.0,"
        << "\"dodge_right\":0.0,"
        << "\"boost_amount\":0.0,"
        << "\"speed\":0.0,"
        << "\"is_on_ground\":false,"
        << "\"has_flip\":false,"
        << "\"is_supersonic\":false,"
        << "\"is_in_training\":" << (isInTraining ? "true" : "false") << ","
        << "\"current_shot\":" << currentShotNumber << ","
        << "\"shot_name\":\"" << escapedName << "\","
        << "\"shot_attempts\":" << shotAttempts << ","
        << "\"shot_goals\":" << shotGoals << ","
        << "\"session_accuracy\":" << sessionAccuracy << ","
        << "\"shot_cap\":" << shotCap << ","
        << "\"shot_index\":" << shotIndex << ","
        << "\"shot_count\":" << shotCount << ","
        << "\"session_attempts\":" << totalAttempts << ","
        << "\"session_goals\":" << totalGoals << ","
        << "\"recent\":\"" << recent << "\","
        << "\"notice\":\"" << notice << "\","
        << "\"notice_id\":" << noticeId
        << "}";

    return ss.str();
}

// ── HTTP POST to Tauri listener ───────────────────────────────────────────────
void LiveData::PostToTauri(const std::string& body)
{
    HINTERNET hSession = WinHttpOpen(
        L"MechTrak/1.0",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return;

    // Aggressive timeouts — fail fast if Tauri isn't running
    WinHttpSetTimeouts(hSession, 50, 50, 50, 50);

    HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", 9003, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return; }

    // Plain HTTP to localhost — no WINHTTP_FLAG_SECURE
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"POST", L"/live",
        NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return;
    }

    WinHttpAddRequestHeaders(hRequest,
        L"Content-Type: application/json\r\n",
        -1, WINHTTP_ADDREQ_FLAG_ADD);

    BOOL ok = WinHttpSendRequest(
        hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        (LPVOID)body.c_str(), (DWORD)body.size(),
        (DWORD)body.size(), 0);

    // The app answers "1" when its overlay is open: messages then go there instead of game toasts
    if (ok && WinHttpReceiveResponse(hRequest, NULL)) {
        char buf[8] = {};
        DWORD read = 0;
        if (WinHttpReadData(hRequest, buf, sizeof(buf) - 1, &read) && read > 0 && buf[0] == '1')
            s_overlayOnUntil = SteadyMs() + 3000;
        else
            s_overlayOnUntil = 0;
    }
    else s_overlayOnUntil = 0;

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
}

// ── Public API ────────────────────────────────────────────────────────────────
void LiveData::Push(
    std::map<int, ShotStats>& shotStats,
    std::map<int, std::string>& shotTypes,
    int currentShotNumber,
    bool isInTraining,
    const std::map<int, int>* shotCaps)
{
    std::string json = BuildJson(shotStats, shotTypes, currentShotNumber, isInTraining, shotCaps);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_pendingJson = std::move(json); // overwrite — latest always wins
        s_pending = true;
    }
    s_cv.notify_one();
}