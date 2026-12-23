#pragma once
#include "bakkesmod/plugin/bakkesmodplugin.h"
#include "bakkesmod/wrappers/GameEvent/TrainingEditorWrapper.h"
#include "version.h"
#include "ShotStats.h"
#include "Livedata.h"
#include "Session.h"
#include "Backend.h"
#include "Settings.h"
#include <map>
#include <string>
#include <chrono>
#include <iterator>
#include <set>
#include <vector>

constexpr auto plugin_version = stringify(VERSION_MAJOR) "." stringify(VERSION_MINOR) "." stringify(VERSION_PATCH) "." stringify(VERSION_BUILD);

// No in-game window or HUD: the MechTrak overlay and app show everything
class MechTrak : public BakkesMod::Plugin::BakkesModPlugin
{
private:
    std::map<int, ShotStats> shotStats;
    std::map<int, std::string> shotTypes;
    std::map<int, int> shotCaps;      // training plan shot caps: shot number -> attempts limit
    std::string shotOrder;            // "in_order": plan shot N is pack round N (wrapping when the plan has more
                                      // shots than the pack). "shuffle": a random round after every attempt,
                                      // MechTrak stays on the same shot. "": the player moves the pack.
    std::vector<int> planShuffleDeck; // shuffle: rounds still to deal in this pass
    int capRoundPending = -1;         // in_order: round to move the game to at the next restart (-1 = none)
    int timeVarMin = 0, timeVarMax = 0;   // shot time limit variance in seconds (mechtrak_time_variance)
    std::map<int, float> packRoundTime;   // each round's own time limit, as first seen
    int currentShotNumber = 1;
    // Where the last attempt was recorded, so "flip last attempt" still fixes it after
    // a shot cap has moved currentShotNumber on to the next shot
    int  lastAttemptShot = 0;
    bool lastAttemptWarmup = false;
    std::set<int> cappedNotified;   // shots we've already shown the "cap reached" message for
    int lastSeenPackRound = -1;     // In order: the pack round last seen, to notice the player changing it
    bool attemptPending = false;    // an attempt is being recorded (OnShotReset -> next tick)

    std::chrono::steady_clock::time_point lastLivePush;
    int lastKnownScore = 0;
    bool roundActive = false;
    bool justRecordedAttempt = false;
    bool ballExploded = false;  // ball exploded this round — used by OnShotReset to record miss
    bool inReplay = false;

    std::string sessionId;
    std::chrono::system_clock::time_point sessionStartTime;
    bool sessionActive = false;
    bool sessionPaused = false;

    // Warmup state
    bool warmupActive = false;
    int warmupShotNumber = 0;
    std::string warmupPackCode;
    std::string warmupBlockType;
    std::string warmupSessionId;
    std::map<int, int> drillCaps;        // aim drill: the drill shot's cap of attempts (cap=N in warmup_start), for the overlay
    // Mechanic blocks of timed plans: how the plugin moves through the pack's rounds
    // after each attempt. "in_order", "shuffle", or "" (leave it to the player).
    std::string warmupOrder;
    int warmupRound = 0;                 // round the plugin last put the player on (0-based)
    std::vector<int> warmupShuffleDeck;  // shuffle: rounds still to play this pass
    bool warmupShuffleDealt = false;     // shuffle: false until the first pass is dealt
    int pendingRoundTarget = -1;         // round AdvanceWarmupRound set up for the restart that's running (-1 = none)
    bool movedForAttempt = false;        // already picked the next round for the attempt that just ended
    int warmupAdvanceSeconds = 0;        // 0 = move after every attempt; else seconds per round
    std::chrono::steady_clock::time_point warmupRoundSince;  // when the current round began
    std::map<int, ShotStats>   warmupShotStats;
    std::map<int, std::string> warmupShotTypes;

    // All requests to the MechTrak backend (uploads, loading sessions, heartbeat) run on
    // its own thread; results come back to the game thread
    Backend backend;

    void EnqueueUpload(bool skipActiveCheck = false);   // send the current session to the backend
    bool ApplyActiveSession(const nlohmann::json& session);   // load a session from GET /api/sessions/active

    // Returns the correct shot maps for the current mode
    std::map<int, ShotStats>& ActiveShotStats();
    std::map<int, std::string>& ActiveShotTypes();
    const std::map<int, int>* ActiveShotCaps();   // nullptr during warmups (a drill's cap during drills)
    bool InDrillBlock() const { return warmupActive && warmupBlockType == "drill"; }   // an aim drill run is in progress
    void OnDrillShot(bool hit);   // AimDrill ended a shot: record it in the drill session

    void OnBallExplode(std::string eventName);
    void OnGoalScored(std::string eventName);
    void OnShotReset(std::string eventName);
    void NoteAttempt();       // call right after recording an attempt
    void AdvanceWarmupRound(); // timed plans: pick the next round, just before the game restarts the shot
    void OnRoundStarted(std::string);  // after StartNewRound: confirm the round we picked is the one that started
    bool JumpToRound(int target);  // change the training round (0-based) in normal pack play
    static bool StepToRound(TrainingEditorWrapper& training, int target);   // make `target` the active round
    void SyncShotToPackRound();   // In order: the player changed the pack's round, so follow it
    void Notify(const std::string& text, float seconds);   // message on the overlay, else a game toast
    void ForceAutoShuffleOff();   // BakkesMod's sv_training_autoshuffle, kept at 0
    void CheckShotCap();      // after an attempt: move on if the current shot hit its cap
    int NextShotUnderCap(int from);   // the next shot after `from` that's still under its cap (wrapping), 0 if none
    bool FollowsPackOrder();  // training plan set to In order: plan shot N = the pack's round N
    bool ShufflesPack();      // training plan set to Shuffle: a random round after every attempt
    void ShufflePackRound();  // Shuffle: set the next random round for the restart that's about to run
    int PackRoundCount();     // rounds in the open pack, -1 if not in a pack
    int RoundForShot(int shot);   // In order: the pack round (0-based) for plan shot `shot`, wrapping
    int ActivePackRound();    // the game's current pack round (0-based), -1 if not in a pack
    void QueueRound(int round);   // set the game's round for the restart that's about to run
    void AlignPackToShot();   // after a session loads: put the game on the current shot's round (In order)
    void ApplyTimeVariance(); // round start: the pack's time limit plus a random number of seconds in range
    bool ShotIsCapped();      // current training shot has reached its cap: attempts aren't counted
    void NotifyCapped();      // message (once per shot) that attempts on a capped shot don't count

    // onLoad helpers
    void SetupRconCommands();
    void RegisterHooks();
    void RegisterNotifiers();

public:
    void onLoad()   override;
    void onUnload() override;
};