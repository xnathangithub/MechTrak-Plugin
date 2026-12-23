#pragma comment(lib, "pluginsdk.lib")
#include "pch.h"
#include "MechTrak.h"
#include "AimDrill.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <random>
#include "bakkesmod/wrappers/GameEvent/TrainingEditorWrapper.h"

BAKKESMOD_PLUGIN(MechTrak, "MechTrak", plugin_version, PLUGINTYPE_FREEPLAY)

// ── Helpers ──────────────────────────────────────────────────────────────────
std::map<int, ShotStats>& MechTrak::ActiveShotStats() { return warmupActive ? warmupShotStats : shotStats; }
std::map<int, std::string>& MechTrak::ActiveShotTypes() { return warmupActive ? warmupShotTypes : shotTypes; }
const std::map<int, int>* MechTrak::ActiveShotCaps() {
    if (InDrillBlock()) return &drillCaps;
    return warmupActive ? nullptr : &shotCaps;
}

// Aim drill: AimDrill calls each ended shot a hit or a miss; record it in the drill session.
// The drill's shot stops counting at its cap (the app ends the drill there).
void MechTrak::OnDrillShot(bool hit)
{
    if (!InDrillBlock()) return;
    ShotStats& shot = warmupShotStats[warmupShotNumber];
    auto cap = drillCaps.find(warmupShotNumber);
    if (cap != drillCaps.end() && shot.attempts >= cap->second) return;

    shot.attempts++;
    if (hit) shot.goals++;
    shot.attemptHistory.push_back(hit);
    currentShotNumber = warmupShotNumber;
    NoteAttempt();

    EnqueueUpload(true);
    LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, true, ActiveShotCaps());
}

// ── Backend ───────────────────────────────────────────────────────────────────
// Hands the current session to the backend thread to upload (it keeps only the latest
// snapshot per session and retries if a send fails). skipActiveCheck: upload even though
// the session isn't marked active (timed plans, and the final upload when one ends).
void MechTrak::EnqueueUpload(bool skipActiveCheck)
{
    const std::string& sid = warmupActive ? warmupSessionId : sessionId;
    bool active = warmupActive ? !warmupSessionId.empty() : sessionActive;
    if (sid.empty() || (!skipActiveCheck && !active)) return;
    backend.UploadSnapshot(sid, Session::BuildSnapshot(sid, active, sessionStartTime, ActiveShotStats(), ActiveShotTypes()));
}

bool MechTrak::ApplyActiveSession(const nlohmann::json& session)
{
    if (!Session::ApplyActive(session, cvarManager, sessionId, sessionActive, shotStats, shotTypes, currentShotNumber, shotCaps))
        return false;
    // The plan's shot order, copied onto the session by the backend (missing on older backends)
    auto order = session.find("shot_order");
    shotOrder = (order != session.end() && order->is_string()) ? order->get<std::string>() : "";
    capRoundPending = -1;
    lastSeenPackRound = -1;   // AlignPackToShot sets the pack; following starts from there
    planShuffleDeck.clear();
    // Continuing a session whose first shot is already at its cap: start on the next one
    if (ShotIsCapped()) {
        int next = NextShotUnderCap(currentShotNumber);
        if (next > 0) currentShotNumber = next;
    }
    return true;
}

// ── Plugin lifecycle ──────────────────────────────────────────────────────────
void MechTrak::onLoad()
{
    std::filesystem::path cfgPath = gameWrapper->GetBakkesModPath() / "cfg" / "plugins.cfg";
    std::ifstream cfgIn(cfgPath);
    bool found = false;
    std::string line;
    if (cfgIn.is_open()) {
        while (std::getline(cfgIn, line))
            if (line.find("plugin load mechtrak") != std::string::npos) { found = true; break; }
        cfgIn.close();
    }
    if (!found) {
        std::ofstream out(cfgPath, std::ios::app);
        if (out.is_open()) { out << "\nplugin load mechtrak\n"; out.close(); }
    }

    cvarManager->log("Mech Trak plugin loaded!");
    Settings::CreateFile(cvarManager);
    Settings::RegisterCvars(cvarManager);
    ForceAutoShuffleOff();

    SetupRconCommands();

    currentShotNumber = 1;
    shotTypes[currentShotNumber] = "Unknown";
    shotStats[currentShotNumber] = ShotStats();
    roundActive = false;
    sessionId = Session::GenerateId();
    sessionStartTime = std::chrono::system_clock::now();

    // Start the background threads
    backend.Start(
        [this](std::function<void()> fn) { gameWrapper->Execute([fn](GameWrapper*) { fn(); }); },
        [this](const std::string& msg) { cvarManager->log(msg); },
        plugin_version);
    LiveData::Init();

    RegisterHooks();
    RegisterNotifiers();

    AimDrill::Register(cvarManager, gameWrapper);
    AimDrill::SetShotHandler([this](bool hit) { OnDrillShot(hit); });

    // The plugin token comes from the mechtrak_token cvar (written by the app), or the copy
    // cached on disk if the cvar is still empty
    cvarManager->getCvar("mechtrak_token").addOnValueChanged([this](std::string, CVarWrapper cvar) {
        std::string token = cvar.getStringValue();
        if (!token.empty()) backend.SetToken(token);
        });
    // After each heartbeat: load the running session if the plugin doesn't have it. That's
    // normally done by the app (mechtrak_load_session) and once at startup; this catches the
    // rest (e.g. a session started while the game was closed). The heartbeat reply says which
    // session is running, so the whole session is only fetched when it's one we don't have.
    // Older backends don't say: then fetch whenever no session is loaded, as before.
    backend.SetOnHeartbeat([this](bool known, const std::string& activeId) {
        if (gameWrapper->IsInOnlineGame()) return;
        bool loaded = sessionActive && !sessionId.empty();
        if (known ? (activeId.empty() || (loaded && activeId == sessionId)) : loaded) return;
        backend.FetchActiveSession([this, known](const nlohmann::json& session) {
            bool loadedNow = sessionActive && !sessionId.empty();
            if (!known && loadedNow) return;   // one was loaded meanwhile
            if (loadedNow && session.is_object() && session.value("session_id", std::string()) == sessionId) return;
            if (ApplyActiveSession(session)) { AlignPackToShot(); cvarManager->log("Heartbeat: session loaded: " + sessionId); }
            }, 1);
        });

    gameWrapper->SetTimeout([this](GameWrapper*) {
        std::string token = cvarManager->getCvar("mechtrak_token").getStringValue();
        if (token.empty()) token = Backend::ReadCachedToken();
        backend.SetToken(token);
        if (!token.empty()) {
            cvarManager->log("MechTrak: token ready (" + std::to_string(token.length()) + " chars)");
        }
        else {
            cvarManager->log("[MechTrak] WARNING: plugin token is empty at startup. Heartbeat will not authenticate. Open the MechTrak app to write your token, or run 'mechtrak_token \"<your_token>\"' in the F6 console.");
        }
        backend.FetchActiveSession([this](const nlohmann::json& session) {
            if (ApplyActiveSession(session)) { AlignPackToShot(); cvarManager->log("[MechTrak] Session loaded: " + sessionId); }
            });
        }, 2.0f);
}

void MechTrak::SetupRconCommands()
{
    char* appdata = getenv("APPDATA");
    if (!appdata) {
        cvarManager->log("[MechTrak] ERROR: APPDATA environment variable is null — cannot write rcon_commands.cfg or create data directories. Plugin may not communicate with the app.");
    }
    else {
        std::filesystem::create_directories(std::string(appdata) + "\\bakkesmod\\bakkesmod\\data\\rl_best_stats");
        std::filesystem::create_directories(std::string(appdata) + "\\bakkesmod\\bakkesmod\\data\\mechtrak");

        std::string rconPath = std::string(appdata) + "\\bakkesmod\\bakkesmod\\data\\rcon_commands.cfg";
        std::vector<std::string> requiredCmds = {
            "mechtrak_warmup_start", "mechtrak_warmup_end",
            "mechtrak_warmup_reset", "mechtrak_pause", "mechtrak_resume",
            "mechtrak_load_session", "mechtrak_load_training", "stats_end_session",
            "sv_training_var_speed", "sv_training_var_rot", "sv_training_var_loc",
            "sv_training_var_loc_z", "sv_training_var_spin", "sv_training_var_car_loc",
            "sv_training_var_car_rot", "sv_training_player_velocity", "sv_training_enabled",
            "mechtrak_time_variance", "mechtrak_token",
            "bind", "unbind", "load_workshop",
            // sent over RCON by the app's controller / keyboard combos (Settings > Keybinds)
            "stats_key_next", "stats_key_prev", "mechtrak_flip_last"
        };
        std::ifstream rconIn(rconPath);
        if (!rconIn.is_open()) {
            cvarManager->log("[MechTrak] WARNING: rcon_commands.cfg could not be opened for reading at: " + rconPath + " — will attempt to create it.");
        }
        std::string rconContents((std::istreambuf_iterator<char>(rconIn)), std::istreambuf_iterator<char>());
        rconIn.close();
        std::ofstream rconOut(rconPath, std::ios::app);
        if (!rconOut.is_open()) {
            cvarManager->log("[MechTrak] ERROR: Cannot write to rcon_commands.cfg at: " + rconPath + " — RCON commands will not be registered. App commands (timed plans, session load) will fail silently.");
        }
        else {
            // Whole lines only ("bind" is part of "unbind")
            std::set<std::string> have;
            {
                std::istringstream lines(rconContents);
                std::string l;
                while (std::getline(lines, l)) {
                    l.erase(0, l.find_first_not_of(" \t\r"));
                    l.erase(l.find_last_not_of(" \t\r") + 1);
                    have.insert(l);
                }
            }
            if (!rconContents.empty() && rconContents.back() != '\n') rconOut << "\n";
            bool addedAny = false;
            for (const auto& cmd : requiredCmds) {
                if (!have.count(cmd)) {
                    rconOut << cmd << "\n";
                    addedAny = true;
                }
            }
            rconOut.close();
            if (addedAny) {
                cvarManager->log("[MechTrak] rcon_commands.cfg updated — refreshing RCON allowlist.");
                cvarManager->executeCommand("rcon_refresh_allowed");
            }
            else {
                cvarManager->log("[MechTrak] rcon_commands.cfg already contains all required commands.");
            }
        }
    }
}

void MechTrak::RegisterHooks()
{
    // ── Game hooks ────────────────────────────────────────────────────────────
    gameWrapper->HookEvent("Function TAGame.Ball_TA.Explode",
        std::bind(&MechTrak::OnBallExplode, this, std::placeholders::_1));
    gameWrapper->HookEvent("Function TAGame.Team_TA.EventScoreUpdated",
        std::bind(&MechTrak::OnGoalScored, this, std::placeholders::_1));
    // OnShotReset runs just before the game restarts the shot, OnRoundStarted just after
    gameWrapper->HookEvent("Function TAGame.GameEvent_TrainingEditor_TA.StartNewRound",
        std::bind(&MechTrak::OnShotReset, this, std::placeholders::_1));
    gameWrapper->HookEventPost("Function TAGame.GameEvent_TrainingEditor_TA.StartNewRound",
        std::bind(&MechTrak::OnRoundStarted, this, std::placeholders::_1));

    // Online game detection — updates heartbeat thread safely via atomic flag
    gameWrapper->HookEvent("Function GameEvent_Soccar_TA.Countdown.BeginState",
        [this](std::string) { backend.SetInOnlineGame(gameWrapper->IsInOnlineGame()); });
    gameWrapper->HookEvent("Function TAGame.GameEvent_TA.Destroyed",
        [this](std::string) { backend.SetInOnlineGame(false); });

    gameWrapper->HookEvent("Function TAGame.Ball_TA.OnCarTouch",
        [this](std::string) {
            if (!inReplay) {
                roundActive = true;
                justRecordedAttempt = false; // fresh shot starting
                movedForAttempt = false;     // and timed plans may move on again once it ends
            }
        });
    gameWrapper->HookEvent("Function GameEvent_Soccar_TA.ReplayPlayback.BeginState",
        [this](std::string) {
            inReplay = true;
            cvarManager->log("[MechTrak] Replay started — suppressing attempt tracking");
        });
    gameWrapper->HookEvent("Function GameEvent_Soccar_TA.ReplayPlayback.EndState",
        [this](std::string) {
            inReplay = false;
            cvarManager->log("[MechTrak] Replay ended — tracking resumed");
        });
    gameWrapper->HookEvent("Function TAGame.GameEvent_TrainingEditor_TA.OnInit",
        [this](std::string) {
            // New training pack loaded — game score resets to 0 so sync lastKnownScore
            lastKnownScore = 0;
            lastSeenPackRound = -1;
        });

    gameWrapper->RegisterDrawable([this](CanvasWrapper canvas) {
        // Push live data at ~10fps regardless of shot events
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastLivePush).count();
        if (elapsed >= 100 && (sessionActive || warmupActive)) {
            lastLivePush = now;
            auto& stats = warmupActive ? warmupShotStats : shotStats;
            auto& types = warmupActive ? warmupShotTypes : shotTypes;
            bool inTraining = gameWrapper->IsInCustomTraining() || InDrillBlock(); // show the session card
            LiveData::Push(stats, types, currentShotNumber, inTraining, ActiveShotCaps());
        }
        SyncShotToPackRound();
        AimDrill::OnDraw(canvas);
        });

}

void MechTrak::RegisterNotifiers()
{
    // ── Notifiers ─────────────────────────────────────────────────────────────
    cvarManager->registerNotifier("stats_current", [this](std::vector<std::string>) {
        if (shotStats.count(currentShotNumber)) {
            auto& s = shotStats[currentShotNumber];
            cvarManager->log("Shot " + std::to_string(currentShotNumber) + ": " +
                std::to_string(s.attempts) + " attempts, " + std::to_string(s.goals) + " goals");
        }
        }, "Shows current shot stats", PERMISSION_ALL);

    cvarManager->registerNotifier("stats_show", [this](std::vector<std::string>) {
        for (auto& [id, s] : shotStats) {
            float acc = s.attempts > 0 ? (float)s.goals / s.attempts * 100.f : 0.f;
            std::string typeName = shotTypes.count(id) ? shotTypes[id] : "??";
            cvarManager->log("Shot " + std::to_string(id) + " [" + typeName + "]: " +
                std::to_string(s.attempts) + " attempts, " + std::to_string(s.goals) +
                " goals (" + std::to_string((int)acc) + "%)");
        }
        }, "Shows all stats", PERMISSION_ALL);

    cvarManager->registerNotifier("stats_reset", [this](std::vector<std::string>) {
        shotStats.clear(); shotCaps.clear(); cappedNotified.clear(); lastAttemptShot = 0; currentShotNumber = 1; shotStats[currentShotNumber] = ShotStats();
        cvarManager->log("Stats reset!");
        }, "Reset all stats", PERMISSION_ALL);

    cvarManager->registerNotifier("stats_save", [this](std::vector<std::string>) {
        Session::SaveToFile(cvarManager, sessionId, sessionActive, sessionStartTime, shotStats, shotTypes);
        }, "Save stats", PERMISSION_ALL);

    cvarManager->registerNotifier("stats_upload", [this](std::vector<std::string>) {
        EnqueueUpload();
        }, "Upload session", PERMISSION_ALL);

    // Previous / next shot wrap around: previous on the first shot goes to the last,
    // next on the last shot goes back to the first. In order: the pack moves with it.
    cvarManager->registerNotifier("stats_key_prev", [this](std::vector<std::string>) {
        if (shotStats.empty()) return;
        auto it = shotStats.find(currentShotNumber);
        if (it == shotStats.end() || it == shotStats.begin()) currentShotNumber = shotStats.rbegin()->first;
        else currentShotNumber = std::prev(it)->first;
        if (FollowsPackOrder() && gameWrapper->IsInCustomTraining() && JumpToRound(RoundForShot(currentShotNumber))) lastSeenPackRound = RoundForShot(currentShotNumber);
        LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, gameWrapper->IsInCustomTraining(), ActiveShotCaps());
        }, "Previous shot", PERMISSION_ALL);

    cvarManager->registerNotifier("stats_key_next", [this](std::vector<std::string>) {
        if (shotStats.empty()) return;
        auto it = shotStats.find(currentShotNumber);
        if (it == shotStats.end() || std::next(it) == shotStats.end()) currentShotNumber = shotStats.begin()->first;
        else currentShotNumber = std::next(it)->first;
        if (FollowsPackOrder() && gameWrapper->IsInCustomTraining() && JumpToRound(RoundForShot(currentShotNumber))) lastSeenPackRound = RoundForShot(currentShotNumber);
        LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, gameWrapper->IsInCustomTraining(), ActiveShotCaps());
        }, "Next shot", PERMISSION_ALL);

    cvarManager->registerNotifier("mechtrak_flip_last", [this](std::vector<std::string>) {
        auto& stats = warmupActive ? warmupShotStats : shotStats;
        // the shot the last attempt was on (a shot cap may have moved us to the next one since)
        int shot = (lastAttemptShot > 0 && lastAttemptWarmup == warmupActive) ? lastAttemptShot : currentShotNumber;
        if (!stats.count(shot)) return;
        auto& s = stats[shot];
        if (s.attemptHistory.empty()) return;
        bool lastWasGoal = s.attemptHistory.back();
        if (lastWasGoal) {
            s.goals--;
            s.attemptHistory.back() = false;
            cvarManager->log("Corrected: goal -> miss");
        }
        else {
            s.goals++;
            s.attemptHistory.back() = true;
            cvarManager->log("Corrected: miss -> goal");
        }
        if (s.goals < 0) s.goals = 0;
        if (s.goals > s.attempts) s.goals = s.attempts;
        EnqueueUpload();
        LiveData::Push(stats, ActiveShotTypes(), currentShotNumber, gameWrapper->IsInCustomTraining(), ActiveShotCaps());
        }, "Flip last attempt goal/miss", PERMISSION_ALL);

    cvarManager->getCvar("mechtrak_key_flip_last").addOnValueChanged([this](std::string oldVal, CVarWrapper newCvar) {
        std::string newKey = newCvar.getStringValue();
        if (!oldVal.empty()) this->cvarManager->executeCommand("unbind " + oldVal);
        if (!newKey.empty()) this->cvarManager->executeCommand("bind " + newKey + " mechtrak_flip_last");
        });
    cvarManager->executeCommand("bind " + cvarManager->getCvar("mechtrak_key_flip_last").getStringValue() + " mechtrak_flip_last");

    cvarManager->registerNotifier("stats_end_session", [this](std::vector<std::string>) {
        sessionPaused = false;
        // Upload first with the session still active, then mark it inactive so OnGoalScored
        // ignores future events. Only if a session is actually loaded: otherwise this would
        // upload an empty session over the last one (its id is still set) and wipe it.
        if (sessionActive) EnqueueUpload(true /*skipActiveCheck*/);
        sessionActive = false;
        sessionId.clear();
        shotStats.clear();
        shotTypes.clear();
        shotCaps.clear();
        shotOrder.clear();
        capRoundPending = -1;
        timeVarMin = timeVarMax = 0;
        packRoundTime.clear();
        cappedNotified.clear();
        lastAttemptShot = 0;
        currentShotNumber = 1;
        cvarManager->log("Session ended.");
        }, "End session", PERMISSION_ALL);

    cvarManager->registerNotifier("mechtrak_pause", [this](std::vector<std::string>) {
        sessionPaused = true;
        cvarManager->log("[MechTrak] Training session paused — attempts will not be counted.");
        }, "Pause training session", PERMISSION_ALL);

    cvarManager->registerNotifier("mechtrak_resume", [this](std::vector<std::string>) {
        sessionPaused = false;
        cvarManager->log("[MechTrak] Training session resumed.");
        }, "Resume training session", PERMISSION_ALL);

    // mechtrak_time_variance <min>,<max>: each shot's time limit is the pack's plus a random
    // whole number of seconds in that range (training plan sessions, packs with a time limit).
    // 0,0 turns it off. Sent by the app with the plan's variance.
    cvarManager->registerNotifier("mechtrak_time_variance", [this](std::vector<std::string> params) {
        std::string arg;
        for (size_t i = 1; i < params.size(); i++) arg += params[i];
        int lo = 0, hi = 0;
        try {
            auto comma = arg.find(',');
            if (comma != std::string::npos) { lo = std::stoi(arg.substr(0, comma)); hi = std::stoi(arg.substr(comma + 1)); }
        } catch (...) { lo = hi = 0; }
        lo = (std::max)(-600, (std::min)(600, lo));
        hi = (std::max)(-600, (std::min)(600, hi));
        if (lo > hi) std::swap(lo, hi);
        timeVarMin = lo; timeVarMax = hi;
        packRoundTime.clear();
        cvarManager->log("[MechTrak] Shot time variance: " + std::to_string(lo) + " to " + std::to_string(hi) + " s");
        }, "Shot time limit variance in seconds: min,max", PERMISSION_ALL);

    // ── Warmup notifiers ──────────────────────────────────────────────────────
    // mechtrak_warmup_start <packCode>,<blockType>,<sessionId>,<blockName>[,<order>]
    // Sent by the launcher over RCON
    cvarManager->registerNotifier("mechtrak_warmup_start",
        [this](std::vector<std::string> args) {
            // BakkesMod splits by spaces, so rejoin everything after the command name
            std::string raw;
            for (size_t i = 1; i < args.size(); i++) {
                if (i > 1) raw += " ";
                raw += args[i];
            }
            auto split = [](const std::string& s, char delim) {
                std::vector<std::string> parts;
                std::stringstream ss(s);
                std::string item;
                while (std::getline(ss, item, delim)) parts.push_back(item);
                return parts;
                };
            auto parts = split(raw, ',');
            std::string packCode = (parts.size() > 0) ? parts[0] : "";
            std::string blockType = (parts.size() > 1) ? parts[1] : "free";
            std::string wSid = (parts.size() > 2) ? parts[2] : "";
            // Field 5 (optional) is the round order: "in_order" or "shuffle", optionally with
            // "@<seconds>" to move on a timer instead of after every attempt ("shuffle@30").
            // The block name is everything between the session id and that flag, so a name
            // with commas survives.
            std::string order;
            int advanceSeconds = 0;
            if (parts.size() > 4) {
                std::string flag = parts.back();
                size_t at = flag.find('@');
                std::string mode = flag.substr(0, at);
                if (mode == "in_order" || mode == "shuffle") {
                    if (at != std::string::npos) {
                        std::string secs = flag.substr(at + 1);
                        bool digits = !secs.empty() && secs.size() <= 4 && std::all_of(secs.begin(), secs.end(), ::isdigit);
                        if (digits) advanceSeconds = std::clamp(std::stoi(secs), 5, 600);
                    }
                    if (at == std::string::npos || advanceSeconds > 0) {
                        order = mode;
                        parts.pop_back();
                    }
                }
            }
            // drills may end with "cap=<shots>" (the drill's length); not part of the name
            int drillCap = 0;
            if (parts.size() > 4 && parts[1] == "drill" && parts.back().rfind("cap=", 0) == 0) {
                std::string n = parts.back().substr(4);
                if (!n.empty() && n.size() <= 4 && std::all_of(n.begin(), n.end(), ::isdigit)) drillCap = std::stoi(n);
                parts.pop_back();
            }
            std::string blockName;
            for (size_t i = 3; i < parts.size(); i++) {
                if (i > 3) blockName += ",";
                blockName += parts[i];
            }
            if (blockType.empty()) blockType = "free";

            // ── Input validation ──────────────────────────────────────────
            static const std::vector<std::string> VALID_BLOCK_TYPES = {
                "free", "mechanic", "goalie", "drill"
            };
            bool validType = std::find(VALID_BLOCK_TYPES.begin(), VALID_BLOCK_TYPES.end(), blockType) != VALID_BLOCK_TYPES.end();
            if (!validType) {
                cvarManager->log("[MechTrak] warmup_start rejected: unknown block type '" + blockType + "'");
                return;
            }
            if (wSid.empty()) {
                cvarManager->log("[MechTrak] warmup_start rejected: empty session ID");
                return;
            }
            if ((blockType == "mechanic" || blockType == "goalie") && packCode.empty()) {
                cvarManager->log("[MechTrak] warmup_start rejected: empty pack code for block type '" + blockType + "'");
                return;
            }
            // ─────────────────────────────────────────────────────────────

            warmupPackCode = packCode;
            warmupBlockType = blockType;
            warmupSessionId = wSid;

            warmupActive = true;

            // Clear stale attempt state from previous block or freeplay
            // so it doesn't bleed into this block's tracking
            roundActive = false;
            ballExploded = false;
            justRecordedAttempt = false;

            if (warmupBlockType == "mechanic") {
                warmupShotNumber++;
                warmupShotStats[warmupShotNumber] = ShotStats();
                warmupShotTypes[warmupShotNumber] = !blockName.empty() ? blockName : (!warmupPackCode.empty() ? warmupPackCode : "Warmup " + std::to_string(warmupShotNumber));
                currentShotNumber = warmupShotNumber;
                lastKnownScore = 0;  // reset so goals from previous block don't suppress new ones
                warmupOrder = order;
                warmupRound = 0;     // load_training starts the pack on its first round
                warmupShuffleDeck.clear();
                warmupShuffleDealt = false;
                pendingRoundTarget = -1;
                movedForAttempt = false;
                warmupAdvanceSeconds = advanceSeconds;
                warmupRoundSince = std::chrono::steady_clock::now();
                if (!order.empty()) cvarManager->log("[MechTrak] Block round order: " + order
                    + (advanceSeconds ? " (every " + std::to_string(advanceSeconds) + "s)" : " (every attempt)"));
                cvarManager->executeCommand("load_training " + warmupPackCode);
            }
            else if (warmupBlockType == "drill") { // a MechTrak workshop drill; the app has loaded the map
                warmupShotNumber++;
                warmupShotStats[warmupShotNumber] = ShotStats();
                warmupShotTypes[warmupShotNumber] = !blockName.empty() ? blockName : "Drill";
                currentShotNumber = warmupShotNumber;
                drillCaps.clear();
                if (drillCap > 0) drillCaps[warmupShotNumber] = drillCap;
                LiveData::Push(warmupShotStats, warmupShotTypes, currentShotNumber, true, ActiveShotCaps());
            }
            else if (warmupBlockType == "goalie") {
                if (!warmupPackCode.empty())
                    cvarManager->executeCommand("load_training " + warmupPackCode);
                LiveData::Push(warmupShotStats, warmupShotTypes, currentShotNumber, true);
            }
            else {
                // Free block
                gameWrapper->Execute([this](GameWrapper*) {
                    cvarManager->executeCommand("load_freeplay");
                    });
                LiveData::Push(warmupShotStats, warmupShotTypes, currentShotNumber, false);
            }

            int lockedSlot = warmupShotNumber;
            gameWrapper->SetTimeout([this, lockedSlot](GameWrapper*) {
                if (warmupActive) {
                    currentShotNumber = lockedSlot;
                }
                }, 1.5f);
        }, "Start warmup block", PERMISSION_ALL);

    // mechtrak_warmup_end
    cvarManager->registerNotifier("mechtrak_warmup_end",
        [this](std::vector<std::string>) {
            if (!warmupActive) return;
            // Must enqueue BEFORE clearing warmupActive, so EnqueueUpload
            // snapshots warmupShotStats (not shotStats)
            EnqueueUpload(true /*skipActiveCheck*/);
            warmupActive = false;
            // Reset warmupShotNumber and warmupBlockType so the shot tracking
            // guard (warmupShotNumber > 0 && blockType == mechanic) does NOT
            // pass after warmup ends — without this, shots fired in freeplay or
            // a training pack AFTER warmup end get tracked into shotStats as "Unknown"
            // and create ghost sessions.
            warmupShotNumber = 0;
            warmupBlockType = "";
            warmupOrder.clear();
            warmupShuffleDeck.clear();
            currentShotNumber = 1;
            cvarManager->log("[MechTrak] Warmup ended, uploading...");
            LiveData::Push(warmupShotStats, warmupShotTypes, 1, false);
        }, "End warmup block", PERMISSION_ALL);

    // mechtrak_warmup_reset
    // Enqueues upload of any in-progress block BEFORE clearing warmup state, so
    // starting a new routine never silently drops the last block's shots.
    // Only clears warmup maps — regular session shotStats/shotTypes are preserved.
    cvarManager->registerNotifier("mechtrak_warmup_reset",
        [this](std::vector<std::string>) {
            if (warmupActive && !warmupShotStats.empty()) {
                EnqueueUpload(true /*skipActiveCheck*/);
            }
            warmupActive = false;
            warmupShotNumber = 0;
            warmupPackCode = "";
            warmupBlockType = "";
            warmupSessionId = "";
            warmupShotStats.clear();
            warmupShotTypes.clear();
            // Restore currentShotNumber to shot 1 for the regular session context
            currentShotNumber = 1;
            // Reset score and attempt flags so warmup state doesn't bleed into training session
            lastKnownScore = 0;
            roundActive = false;
            ballExploded = false;
            justRecordedAttempt = false;
            cvarManager->log("[MechTrak] Warmup state reset");
        }, "Reset warmup state", PERMISSION_ALL);

    cvarManager->registerNotifier("mechtrak_load_session",
        [this](std::vector<std::string>) {
            // Reset to 0 first, then read actual current score if in a training pack
            lastKnownScore = 0;
            if (gameWrapper->IsInCustomTraining()) {
                auto server = gameWrapper->GetCurrentGameState();
                if (!server.IsNull()) {
                    auto teams = server.GetTeams();
                    if (teams.Count() > 0) {
                        auto team = teams.Get(0);
                        if (!team.IsNull()) {
                            lastKnownScore = team.GetScore();
                        }
                    }
                }
            }
            // The app also sends this after you edit a shot (counts or cap) in a running
            // session: reload from the server, and stay on the same shot if it's the same
            // session. The request runs on the backend thread; this continues when it answers.
            backend.FetchActiveSession([this](const nlohmann::json& session) {
                std::string prevSessionId = sessionId;
                int prevShot = currentShotNumber;
                ApplyActiveSession(session);
                if (sessionActive && sessionId == prevSessionId && shotStats.count(prevShot)) currentShotNumber = prevShot;
                AlignPackToShot();
                lastAttemptShot = 0;
                cappedNotified.clear();
                LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, gameWrapper->IsInCustomTraining(), ActiveShotCaps());
                if (sessionActive)
                    cvarManager->log("[MechTrak] Session loaded: " + sessionId);
                });
        }, "Load active session from backend", PERMISSION_ALL);

    // mechtrak_load_training <packCode>
    cvarManager->registerNotifier("mechtrak_load_training",
        [this](std::vector<std::string> args) {
            if (args.size() < 2) return;
            std::string packCode = args[1];
            gameWrapper->Execute([this, packCode](GameWrapper*) {
                cvarManager->executeCommand("load_training " + packCode);
                });
            cvarManager->log("[MechTrak] Loading training pack: " + packCode);
        }, "Load a custom training pack by code", PERMISSION_ALL);

    cvarManager->executeCommand("bind F8 stats_key_prev");
    cvarManager->executeCommand("bind F9 stats_key_next");

}

void MechTrak::onUnload()
{
    backend.Stop();   // gives any unsent upload one last quick try
    LiveData::Shutdown();
    cvarManager->log("Mech Trak plugin unloaded!");
}

// ── Game event handlers ───────────────────────────────────────────────────────
void MechTrak::OnBallExplode(std::string)
{
    if (!gameWrapper->IsInCustomTraining()) return;
    if (warmupShotNumber > 0) { if (warmupBlockType != "mechanic") return; }
    else { if (!sessionActive) return; }
    if (sessionPaused && !warmupActive) return;
    if (inReplay) return;
    auto server = gameWrapper->GetCurrentGameState();
    if (server.IsNull()) return;
    ballExploded = true;
}

void MechTrak::OnShotReset(std::string)
{
    if (!gameWrapper->IsInCustomTraining()) return;
    if (warmupShotNumber > 0) { if (warmupBlockType != "mechanic") return; }
    else { if (!sessionActive) return; }

    // Skip counting when training session is paused
    if (sessionPaused && !warmupActive) return;

    auto server = gameWrapper->GetCurrentGameState();
    if (server.IsNull()) return;

    // Snapshot flags now then defer miss decision by one tick —
    // RL event order is BallExplode → StartNewRound → EventScoreUpdated,
    // so OnGoalScored hasn't fired yet when OnShotReset runs on a goal.
    // The deferred callback checks justRecordedAttempt after OnGoalScored has set it.
    // If justRecordedAttempt is already true (manual reset after goal), skip entirely.
    if (justRecordedAttempt) {
        // The restart after a goal (the replay finished, or reset was pressed): the goal is
        // already counted, but timed plans still move on for it, once
        if (!movedForAttempt) { movedForAttempt = true; AdvanceWarmupRound(); ShufflePackRound(); }
        // In order training plan: the goal capped the shot and MechTrak moved on, so this
        // restart takes the game to that shot's round too
        if (capRoundPending >= 0) { QueueRound(capRoundPending); capRoundPending = -1; }
        roundActive = false;
        ballExploded = false;
        // Still upload after a goal so session data stays current in the DB
        EnqueueUpload(warmupActive);
        LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, gameWrapper->IsInCustomTraining(), ActiveShotCaps());
        return;
    }

    bool wasRoundActive = roundActive;
    bool wasBallExploded = ballExploded;
    roundActive = false;
    ballExploded = false;
    justRecordedAttempt = false;

    // An attempt just ended (a miss, or a goal if this restart comes before the score
    // update): timed plans set to In order / Shuffle pick the next round now, before the
    // game's restart runs, so the restart lands straight on it. movedForAttempt stops the
    // restart after a goal from moving again for the same attempt.
    if ((wasRoundActive || wasBallExploded) && !movedForAttempt) { movedForAttempt = true; AdvanceWarmupRound(); ShufflePackRound(); }

    // In order training plan: if the attempt that just ended (counted just below) caps the
    // shot, MechTrak moves to the next shot then, so point this restart at its round now.
    // (A goal is normally counted before this, and handled in the branch above instead.)
    if ((wasRoundActive || wasBallExploded) && FollowsPackOrder() && !ShotIsCapped()) {
        auto cap = shotCaps.find(currentShotNumber);
        if (cap != shotCaps.end() && cap->second > 0 && shotStats[currentShotNumber].attempts + 1 >= cap->second) {
            int next = NextShotUnderCap(currentShotNumber);
            if (next > 0) QueueRound(RoundForShot(next));
        }
    }

    attemptPending = true;
    gameWrapper->SetTimeout([this, wasRoundActive, wasBallExploded](GameWrapper*) {
        attemptPending = false;
        if ((wasRoundActive || wasBallExploded) && !justRecordedAttempt && ShotIsCapped()) {
            NotifyCapped();
        }
        else if ((wasRoundActive || wasBallExploded) && !justRecordedAttempt) {
            auto& stats = ActiveShotStats();
            if (!stats.count(currentShotNumber)) stats[currentShotNumber] = ShotStats();
            stats[currentShotNumber].attempts++;
            stats[currentShotNumber].attemptHistory.push_back(false);
            NoteAttempt();
            CheckShotCap();
        }
        EnqueueUpload(warmupActive);
        LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, gameWrapper->IsInCustomTraining(), ActiveShotCaps());
        }, 0.0f);
}

void MechTrak::OnGoalScored(std::string)
{
    if (!gameWrapper->IsInCustomTraining()) return;
    if (warmupShotNumber > 0) { if (warmupBlockType != "mechanic") return; }
    else { if (!sessionActive) return; }
    if (sessionPaused && !warmupActive) return;

    auto server = gameWrapper->GetCurrentGameState();
    if (server.IsNull()) return;
    auto teams = server.GetTeams();
    if (teams.Count() == 0) return;
    auto team = teams.Get(0);
    if (team.IsNull()) return;

    int currentScore = team.GetScore();
    if (currentScore <= lastKnownScore) { lastKnownScore = currentScore; return; }
    lastKnownScore = currentScore;

    if (ShotIsCapped()) {
        // shot already has its cap of attempts: don't count it (and don't let the
        // reset that follows count a miss either)
        justRecordedAttempt = true;
        ballExploded = false;
        NotifyCapped();
        return;
    }

    auto& stats = ActiveShotStats();
    if (!stats.count(currentShotNumber)) stats[currentShotNumber] = ShotStats();
    auto& s = stats[currentShotNumber];
    s.attempts++;
    s.attemptHistory.push_back(true);
    s.goals++;
    justRecordedAttempt = true;
    ballExploded = false;
    NoteAttempt();
    CheckShotCap();
}

bool MechTrak::ShotIsCapped()
{
    if (warmupActive || warmupShotNumber > 0 || !sessionActive) return false;
    auto cap = shotCaps.find(currentShotNumber);
    if (cap == shotCaps.end() || cap->second <= 0) return false;
    return shotStats[currentShotNumber].attempts >= cap->second;
}

void MechTrak::NotifyCapped()
{
    if (cappedNotified.count(currentShotNumber)) return;
    cappedNotified.insert(currentShotNumber);
    cvarManager->log("[MechTrak] Shot " + std::to_string(currentShotNumber) + " is at its cap, attempts not counted");
    Notify("Shot " + std::to_string(currentShotNumber) + " reached its cap, so attempts aren't counted. Raise the cap in MechTrak > Sessions to keep going.", 5.0f);
}

void MechTrak::NoteAttempt()
{
    lastAttemptShot = currentShotNumber;
    lastAttemptWarmup = warmupActive;
}

// Timed plans, mechanic blocks set to "in_order" or "shuffle": called from OnShotReset once
// per attempt (miss then reset, goal then replay, goal then reset), which is just BEFORE
// the game's own StartNewRound runs. It moves
// the game's active round forward (IncrementRound) to the next round we want, so the game's
// restart starts that round directly: one restart, no flash of the old spawn, and no extra
// restart to trigger a second move. OnRoundStarted then checks the right round started.
// On a timer it only moves once the round's time is up, so a shot is never cut off.
// The plugin keeps its own position (warmupRound) rather than trusting the game's.
// Shuffle plays every round once, in random order, before any round repeats, and never
// gives the same round twice in a row across passes.
void MechTrak::AdvanceWarmupRound()
{
    if (!warmupActive || warmupBlockType != "mechanic") return;
    if (warmupOrder != "in_order" && warmupOrder != "shuffle") return;
    if (warmupAdvanceSeconds > 0) {
        auto onRound = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - warmupRoundSince).count();
        if (onRound < warmupAdvanceSeconds) return;
    }
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull()) return;
    TrainingEditorWrapper training(server.memory_address);
    int total = training.GetTotalRounds();
    if (total <= 1) return;

    int target;
    if (warmupOrder == "in_order") {
        target = (warmupRound + 1) % total;
    } else {
        if (warmupShuffleDeck.empty()) {
            // First pass: the pack already started on round 1, so deal the rest.
            // Later passes: deal every round, and keep the one just played out of
            // the first draw (draws come off the back) so it can't repeat immediately.
            bool firstPass = !warmupShuffleDealt;
            warmupShuffleDealt = true;
            for (int r = 0; r < total; r++) if (!(firstPass && r == 0)) warmupShuffleDeck.push_back(r);
            static std::mt19937 rng{ std::random_device{}() };
            std::shuffle(warmupShuffleDeck.begin(), warmupShuffleDeck.end(), rng);
            if (warmupShuffleDeck.size() > 1 && warmupShuffleDeck.back() == warmupRound)
                std::swap(warmupShuffleDeck.back(), warmupShuffleDeck.front());
        }
        target = warmupShuffleDeck.back();
        warmupShuffleDeck.pop_back();
    }
    warmupRound = target;
    warmupRoundSince = std::chrono::steady_clock::now();

    StepToRound(training, target);
    pendingRoundTarget = target;
}

// After the game's StartNewRound: if AdvanceWarmupRound set up a round for this restart,
// make sure it's the one that started (if the game moved on by itself as well, put it right,
// which costs one extra restart), then re-read the score in case changing rounds reset it
// (OnGoalScored compares against it).
void MechTrak::OnRoundStarted(std::string)
{
    ApplyTimeVariance();
    if (pendingRoundTarget < 0) {
        // In order session loaded before its pack was open: now the pack has started, put it
        // on the current shot's round
        if (capRoundPending >= 0 && FollowsPackOrder() && gameWrapper->IsInCustomTraining()) {
            int round = RoundForShot(capRoundPending + 1);
            capRoundPending = -1;
            if (ActivePackRound() != round) JumpToRound(round);
        }
        return;
    }
    int target = pendingRoundTarget;
    pendingRoundTarget = -1;   // cleared first: JumpToRound below restarts the round again
    if (!(warmupActive || FollowsPackOrder() || ShufflesPack()) || !gameWrapper->IsInCustomTraining()) return;
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull()) return;
    TrainingEditorWrapper training(server.memory_address);
    int total = training.GetTotalRounds();
    int now = training.GetActiveRoundNumber();
    if (now != target) JumpToRound(target);
    auto teams = server.GetTeams();
    if (teams.Count() > 0 && !teams.Get(0).IsNull()) lastKnownScore = teams.Get(0).GetScore();
    cvarManager->log("[MechTrak] " + (warmupActive ? warmupOrder : shotOrder) + ": now on round " + std::to_string(target + 1) + " of " + std::to_string(total)
        + (now == target ? "" : " (game started round " + std::to_string(now + 1) + ", corrected)"));
}

// Makes `target` (0-based) the pack's active round with IncrementRound, the call that works
// in normal pack play (tested in game, Nov 2026: SwitchToRoundNumber is a pack-editor call
// that swaps the shot but leaves the round counter and the car behind, and NextRound /
// PrevRound do nothing outside the editor). It steps one round at a time and checks the
// round after each step rather than counting steps ahead: with Rocket League's own Shuffle
// on, IncrementRound goes to a random round, so a counted number of steps lands anywhere.
// Gives up after a generous number of tries. Returns whether it got there.
bool MechTrak::StepToRound(TrainingEditorWrapper& training, int target)
{
    int total = training.GetTotalRounds();
    if (total <= 0 || target < 0 || target >= total) return false;
    for (int i = 0; i < total * 8 + 16 && training.GetActiveRoundNumber() != target; i++)
        training.IncrementRound(1);
    return training.GetActiveRoundNumber() == target;
}

// Changes the training round to `target` (0-based) in normal pack play, then StartNewRound
// so the car and ball spawn for it.
bool MechTrak::JumpToRound(int target)
{
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull()) return false;
    TrainingEditorWrapper training(server.memory_address);
    if (!StepToRound(training, target)) return false;
    training.StartNewRound();
    return true;
}

int MechTrak::NextShotUnderCap(int from)
{
    auto underCap = [this](int shot) {
        auto c = shotCaps.find(shot);
        return c == shotCaps.end() || c->second <= 0 || shotStats[shot].attempts < c->second;
    };
    auto it = shotStats.find(from);
    if (it == shotStats.end()) return 0;
    for (size_t i = 1; i < shotStats.size(); i++) {
        ++it;
        if (it == shotStats.end()) it = shotStats.begin();
        if (underCap(it->first)) return it->first;
    }
    return 0;
}

bool MechTrak::FollowsPackOrder()
{
    return sessionActive && !warmupActive && warmupShotNumber == 0 && shotOrder == "in_order";
}

bool MechTrak::ShufflesPack()
{
    return sessionActive && !warmupActive && warmupShotNumber == 0 && shotOrder == "shuffle";
}

int MechTrak::PackRoundCount()
{
    if (!gameWrapper->IsInCustomTraining()) return -1;
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull()) return -1;
    TrainingEditorWrapper training(server.memory_address);
    return training.GetTotalRounds();
}

// Plan shot 1 is round 0, and shots past the pack's last round start again from round 0.
// With no pack open, the unwrapped round (shot - 1).
int MechTrak::RoundForShot(int shot)
{
    int total = PackRoundCount();
    if (shot < 1) return -1;
    return total > 0 ? (shot - 1) % total : shot - 1;
}

// Shuffle training plans: called from OnShotReset once per attempt (like AdvanceWarmupRound,
// just before the game's own restart), it sets a random round for that restart. MechTrak
// stays on the same plan shot, so every round of the pack counts towards it; shot caps
// still move MechTrak to the next shot. Each pass deals every round once in random order,
// and the round just played is never dealt next.
void MechTrak::ShufflePackRound()
{
    if (!ShufflesPack() || !gameWrapper->IsInCustomTraining()) return;
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull()) return;
    TrainingEditorWrapper training(server.memory_address);
    int total = training.GetTotalRounds();
    if (total <= 1) return;
    int now = training.GetActiveRoundNumber();
    // a different pack (fewer rounds) since the deck was dealt: deal again
    for (int r : planShuffleDeck) if (r >= total) { planShuffleDeck.clear(); break; }
    if (planShuffleDeck.empty()) {
        for (int r = 0; r < total; r++) if (r != now) planShuffleDeck.push_back(r);
        static std::mt19937 rng{ std::random_device{}() };
        std::shuffle(planShuffleDeck.begin(), planShuffleDeck.end(), rng);
        planShuffleDeck.push_back(now);                       // the one just played goes last
        std::swap(planShuffleDeck.front(), planShuffleDeck.back());   // ...dealt from the back, so it's dealt last
    }
    int target = planShuffleDeck.back();
    planShuffleDeck.pop_back();
    if (target == now && !planShuffleDeck.empty()) { int t = planShuffleDeck.back(); planShuffleDeck.pop_back(); planShuffleDeck.insert(planShuffleDeck.begin(), target); target = t; }
    StepToRound(training, target);
    pendingRoundTarget = target;
    cvarManager->log("[MechTrak] shuffle: next round " + std::to_string(target + 1) + " of " + std::to_string(total));
}

int MechTrak::ActivePackRound()
{
    if (!gameWrapper->IsInCustomTraining()) return -1;
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull()) return -1;
    TrainingEditorWrapper training(server.memory_address);
    return training.GetActiveRoundNumber();
}

void MechTrak::ApplyTimeVariance()
{
    if (!timeVarMin && !timeVarMax) return;
    if (!sessionActive || warmupActive || !gameWrapper->IsInCustomTraining()) return;
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull() || server.GetbUnlimitedTime()) return;
    TrainingEditorWrapper training(server.memory_address);
    int round = training.GetActiveRoundNumber();
    // The pack's own limit for this round, remembered the first time it's seen, so the change
    // never builds on an earlier one (whether or not the game resets the clock each restart)
    auto known = packRoundTime.find(round);
    float base = known != packRoundTime.end() ? known->second : server.GetGameTimeRemaining();
    if (base <= 0) return;
    if (known == packRoundTime.end()) packRoundTime[round] = base;
    static std::mt19937 rng{ std::random_device{}() };
    int extra = std::uniform_int_distribution<int>(timeVarMin, timeVarMax)(rng);
    float limit = (std::max)(1.0f, base + extra);
    server.SetGameTimeRemaining(limit);
    cvarManager->log("[MechTrak] Shot time: " + std::to_string((int)limit) + " s (pack " + std::to_string((int)base)
        + (extra >= 0 ? " +" : " ") + std::to_string(extra) + ")");
}

void MechTrak::AlignPackToShot()
{
    capRoundPending = -1;
    if (!FollowsPackOrder()) return;
    int round = ActivePackRound();
    // pack not open yet: remember the shot (as shot - 1); OnRoundStarted wraps it once it is
    if (round < 0) { if (currentShotNumber > 1) capRoundPending = currentShotNumber - 1; return; }
    int target = RoundForShot(currentShotNumber);
    if (round != target) JumpToRound(target);
}

// Like AdvanceWarmupRound: called just before the game's own restart, it moves the active
// round forward (IncrementRound) so that restart starts `round` directly; OnRoundStarted then
// checks it. Nothing happens if the pack has fewer rounds than that (the plan has more shots
// than the pack), or the game is already on it.
void MechTrak::QueueRound(int round)
{
    if (!gameWrapper->IsInCustomTraining()) return;
    ServerWrapper server = gameWrapper->GetGameEventAsServer();
    if (server.IsNull()) return;
    TrainingEditorWrapper training(server.memory_address);
    int total = training.GetTotalRounds();
    if (round < 0 || total <= 0) return;
    round %= total;   // In order plans with more shots than the pack go round again
    if (training.GetActiveRoundNumber() == round) return;
    StepToRound(training, round);
    pendingRoundTarget = round;
    cvarManager->log("[MechTrak] " + shotOrder + ": moving the pack to round " + std::to_string(round + 1));
}

// Shot caps (training plans only): once the current shot has as many attempts as its
// cap, move to the next shot that's still under its cap (wrapping around), and say so
// with a toast. When every capped shot is done and nothing uncapped is left, stay put.
void MechTrak::CheckShotCap()
{
    if (warmupActive || warmupShotNumber > 0 || !sessionActive) return;
    auto cap = shotCaps.find(currentShotNumber);
    if (cap == shotCaps.end() || cap->second <= 0) return;
    if (shotStats[currentShotNumber].attempts < cap->second) return;

    int next = NextShotUnderCap(currentShotNumber);
    if (next > 0) {
        int done = currentShotNumber;
        currentShotNumber = next;
        std::string name = shotTypes.count(currentShotNumber) ? shotTypes[currentShotNumber] : "Shot " + std::to_string(currentShotNumber);
        cvarManager->log("[MechTrak] Shot " + std::to_string(done) + " reached its cap (" + std::to_string(cap->second) + "), next: shot " + std::to_string(currentShotNumber));
        Notify("Shot " + std::to_string(done) + " done. Next: " + name, 4.0f);
        // In order: the game goes to that shot's round at the next restart, unless it's
        // already there (a miss already set it up just before the restart)
        if (FollowsPackOrder()) {
            int round = ActivePackRound();
            int want = RoundForShot(currentShotNumber);
            capRoundPending = (round >= 0 && round != want) ? want : -1;
        }
        return;
    }
    cvarManager->log("[MechTrak] Every shot has reached its cap");
    cappedNotified.insert(currentShotNumber);   // this toast already explains it
    Notify("Every shot has reached its cap. Nice work! Raise a cap in MechTrak > Sessions to keep training.", 5.0f);
}

// In order training plans: when the player changes the pack's round themselves (Rocket
// League's next / previous shot), MechTrak follows: round N is plan shot N+1, and when the
// plan has more shots than the pack, the shots after the last round start again from round 1
// (3 rounds, 6 shots: shot 4 is round 1, shot 5 round 2, shot 6 round 3). Such a round has
// more than one shot, so the move picks: one round forward is the next shot, one round back
// the previous one (if they're on that round), anything else the shot on that round in the
// same pass through the pack as the current shot. Runs every frame; only acts when the round
// has changed since it last looked, so MechTrak's own moves (which set the round to the
// current shot's) never fight it, and it waits while MechTrak is in the middle of moving the
// pack or recording an attempt. A round with no plan shot (the pack has more rounds than the
// plan) is left alone. A shot that's already at its cap is followed, but its attempts aren't
// counted (NotifyCapped says so).
void MechTrak::SyncShotToPackRound()
{
    if (!FollowsPackOrder() || !gameWrapper->IsInCustomTraining()) { lastSeenPackRound = -1; return; }
    if (pendingRoundTarget >= 0 || capRoundPending >= 0 || attemptPending) return;
    int round = ActivePackRound();
    if (round < 0 || round == lastSeenPackRound) return;
    bool first = lastSeenPackRound < 0;
    int prevRound = lastSeenPackRound;
    lastSeenPackRound = round;
    if (first || round == RoundForShot(currentShotNumber)) return;
    int total = PackRoundCount();
    if (total <= 0) return;
    int shot = -1;
    if (round == (prevRound + 1) % total && shotStats.count(currentShotNumber + 1) && RoundForShot(currentShotNumber + 1) == round)
        shot = currentShotNumber + 1;
    else if (round == (prevRound - 1 + total) % total && shotStats.count(currentShotNumber - 1) && RoundForShot(currentShotNumber - 1) == round)
        shot = currentShotNumber - 1;
    else {
        int pass = (currentShotNumber - 1) / total;
        if (shotStats.count(pass * total + round + 1)) shot = pass * total + round + 1;
        else if (shotStats.count(round + 1)) shot = round + 1;
    }
    if (shot < 0 || shot == currentShotNumber) return;
    currentShotNumber = shot;
    roundActive = false;
    ballExploded = false;
    std::string name = shotTypes.count(shot) ? shotTypes[shot] : "Shot " + std::to_string(shot);
    cvarManager->log("[MechTrak] in_order: the pack is on round " + std::to_string(round + 1) + ", following it to shot " + std::to_string(shot));
    if (ShotIsCapped()) {
        cappedNotified.insert(shot);
        Notify("Shot " + std::to_string(shot) + " (" + name + ") is already done, so attempts here aren't counted.", 4.0f);
    }
    LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, true, ActiveShotCaps());
}

// Messages for the player go on the MechTrak overlay when it's open (the overlay shows
// them over the session card), otherwise they're a game toast
void MechTrak::Notify(const std::string& text, float seconds)
{
    if (LiveData::Notify(text)) {
        LiveData::Push(ActiveShotStats(), ActiveShotTypes(), currentShotNumber, gameWrapper->IsInCustomTraining(), ActiveShotCaps());
        return;
    }
    gameWrapper->Toast("MechTrak", text, "default", seconds);
}

// BakkesMod's auto shuffle reorders a pack's shots when it loads, which breaks plans that
// follow the pack's order, so it's kept off: set now (before any pack is opened) and put
// back to 0 whenever anything turns it on (BakkesMod's config loading, the F2 menu).
void MechTrak::ForceAutoShuffleOff()
{
    CVarWrapper shuffle = cvarManager->getCvar("sv_training_autoshuffle");
    if (!shuffle) { cvarManager->log("[MechTrak] sv_training_autoshuffle not found"); return; }
    if (shuffle.getBoolValue()) shuffle.setValue(0);
    shuffle.addOnValueChanged([this](std::string, CVarWrapper cvar) {
        if (cvar.getBoolValue()) {
            cvarManager->log("[MechTrak] BakkesMod auto shuffle turned on, turning it back off");
            gameWrapper->Execute([this](GameWrapper*) { cvarManager->executeCommand("sv_training_autoshuffle 0"); });
        }
        });
}
