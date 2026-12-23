#pragma once
#include "bakkesmod/plugin/bakkesmodplugin.h"
#include "ShotStats.h"
#include <map>
#include <string>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>

class LiveData {
public:
    // Call once on plugin load to start the background sender thread.
    static void Init();
    // Call on plugin unload to stop the background thread cleanly.
    static void Shutdown();

    // Enqueues the latest stats snapshot for sending to Tauri (localhost:9003/live).
    // Called at ~10fps from RegisterDrawable and on every shot event.
    // Latest snapshot always wins - if a previous one hasn't sent yet it's overwritten.
    static void Push(
        std::map<int, ShotStats>& shotStats,
        std::map<int, std::string>& shotTypes,
        int currentShotNumber,
        bool isInTraining,
        const std::map<int, int>* shotCaps = nullptr   // per-shot caps (sessions only)
    );

    // A message for the player ("Shot 2 done. Next: ..."). Shown on the MechTrak overlay when
    // it's open (the app says so in its reply to each update), else as a game toast.
    // Returns false when it should be a game toast instead.
    static bool Notify(const std::string& text);
    static bool OverlayShowing();   // the app's last reply said its overlay is open

private:
    static void WorkerLoop();
    static std::string BuildJson(std::map<int, ShotStats>& shotStats,
        std::map<int, std::string>& shotTypes,
        int currentShotNumber, bool isInTraining,
        const std::map<int, int>* shotCaps);
    static void PostToTauri(const std::string& body);

    static std::mutex         s_mutex;
    static std::condition_variable s_cv;
    static std::thread        s_thread;
    static std::atomic<bool>  s_running;
    static bool               s_pending;
    static std::string        s_pendingJson;
    static std::mutex         s_noticeMutex;
    static std::string        s_notice;       // the latest message (sent with every update)
    static int                s_noticeId;     // changes with each message, so the overlay shows it once
    static std::atomic<long long> s_overlayOnUntil;   // steady_clock ms: overlay counted as open until then
};