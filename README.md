# MechTrak BakkesMod Plugin

The in-game half of MechTrak, a training tracker for Rocket League. While you play a custom training pack, this [BakkesMod](https://bakkesmod.com/) plugin counts every attempt and goal by itself and sends the results to the [MechTrak Launcher](https://github.com/xnathangithub/MechTrak-Launcher) and the MechTrak server.

Written in C++20 with the BakkesMod SDK. Windows only.

> **Just want to use MechTrak?** You don't need this repo. The launcher downloads, installs and updates the plugin for you. This repo is for reading or building the code.

## What it does in game

- **Counts attempts and goals** for each shot from game events. You don't press anything.
- **Follows your training plan.** It loads the session you started in the launcher and tracks each shot of the plan separately.
- **Shot caps.** When a shot reaches its attempt limit, the plugin moves on to the next shot that still has attempts left. Extra attempts on a finished shot aren't counted.
- **Moves the training pack for you**, depending on the plan's shot order:
  - *In order*: shot 1 is the pack's round 1, shot 2 is round 2, and so on, starting again from round 1 when the plan has more shots than the pack. If you change rounds yourself, the plugin follows you.
  - *Shuffle*: a random round after every attempt. Every round is played once before any repeats.
  - *Manual*: you change rounds yourself.
- **Timed plans.** Runs blocks of freeplay, goalie or mechanic training. Mechanic blocks count attempts, and can change rounds after each attempt or on a timer.
- **Shot time variance.** Adds or removes a random number of seconds from each round's time limit.
- **Aim drill.** On MechTrak's own aim map, it predicts the ball's flight and calls the shot a hit or a miss 0.05 seconds after you touch it.
- **Messages**, such as "Shot 2 done", on the MechTrak overlay when it is open, or as a normal game popup when it isn't.

The plugin has no window or HUD of its own. The launcher and its overlay show everything.

## How attempts and goals are detected

The plugin listens to game events through BakkesMod's hooks:

| Game event | What the plugin does |
|---|---|
| The car touches the ball | Marks the round as played |
| The ball explodes | Marks the round as finished |
| The team score goes up | Records an attempt **and** a goal |
| A new round starts | Records a miss, if the round was played or finished and no goal was recorded |
| A goal replay starts or ends | Ignores ball events while the replay plays |

Resetting a round without touching the ball doesn't count as an attempt.

One detail matters here. On a goal, the game can start the next round *before* it updates the score. So the plugin waits one tick before it records a miss, which gives the goal time to arrive. Without that wait, one goal could be counted as a miss and a goal.

### Aim drill

`AimDrill.cpp` only runs in freeplay on a map whose name starts with `mechtrakaimdrill`. After each touch it simulates the ball's flight (gravity, drag, speed limit, and bounces with spin) in steps of 1/120 second, until the ball reaches the backboard. If any part of the ball overlaps the target, it's a hit. The path is drawn on screen, then the ball is moved to the map's hit or miss zone so the map drops the next one.

The map ships with the launcher. Its positions and object names are constants at the top of `AimDrill.cpp`, so the map and the plugin have to change together.

## How it talks to the launcher and the server

```
MechTrak Launcher  --- commands (RCON) ----------->  Plugin
MechTrak Launcher  <-- live data (HTTP, this PC) --  Plugin
MechTrak server    <-- sessions (HTTPS) ---------->  Plugin
```

**Launcher to plugin.** The launcher sends console commands through BakkesMod's RCON. BakkesMod ignores RCON commands that aren't on its allowed list, so the plugin adds the ones MechTrak needs to `rcon_commands.cfg` when it loads.

**Plugin to launcher.** While a session is running, the current shot and its numbers go to `http://127.0.0.1:9003/live` about 10 times a second. This never leaves your PC. The launcher's reply says whether the overlay is open, which decides where messages are shown.

**Plugin to server.** All requests use HTTPS:

| Request | When |
|---|---|
| `POST /api/sessions` | After each shot, and when a session ends. Sends the whole session. |
| `GET /api/sessions/active` | At startup, when the launcher asks, or when a heartbeat reports a session the plugin doesn't have |
| `POST /api/heartbeat` | Every 30 seconds, except during online matches |

- **The game never waits for the internet.** Requests run on a background thread, and results are handed back to the game thread. Session data is only touched on the game thread.
- **Failed uploads are retried** after 2, 5, 10 and then every 30 seconds. Each upload is the whole session, so only the newest one is kept. Uploads that haven't been sent get one last try when the plugin unloads.
- **Sign-in uses a plugin token**, never your password or login token. The launcher sends it in the `mechtrak_token` setting. The plugin keeps a plain text copy in BakkesMod's `data/mechtrak/mechtrak_token.json` for the next start, so don't share that file.

The server address is set in `Mechtrak/Config.cpp`.

## Keys and commands

Default keys, set each time the plugin loads:

| Key | Action |
|---|---|
| F7 | Flip the last attempt between goal and miss |
| F8 | Previous shot |
| F9 | Next shot |

Commands for the BakkesMod console (F6):

| Command | What it does |
|---|---|
| `stats_show` | Print the stats of every shot |
| `stats_current` | Print the stats of the current shot |
| `stats_key_prev` / `stats_key_next` | Go to the previous or next shot |
| `mechtrak_flip_last` | Flip the last attempt between goal and miss |
| `stats_upload` | Upload the session now |
| `stats_save` | Save the session to a file in BakkesMod's `data/rl_best_stats` folder |
| `stats_reset` | Clear the current stats |

Commands the launcher sends:

| Command | What it does |
|---|---|
| `mechtrak_load_session` | Load the running session from the server |
| `stats_end_session` | Upload the session one last time and unload it |
| `mechtrak_pause` / `mechtrak_resume` | Stop or continue counting attempts |
| `mechtrak_load_training <code>` | Open a training pack |
| `mechtrak_time_variance <min>,<max>` | Set the shot time variance in seconds (`0,0` turns it off) |
| `mechtrak_warmup_start <pack>,<type>,<session>,<name>[,<order>]` | Start a timed plan block or a drill |
| `mechtrak_warmup_end` | Upload and end the block |
| `mechtrak_warmup_reset` | Upload anything left, then clear the timed plan |

`<type>` is `free`, `mechanic`, `goalie` or `drill`. `<order>` is `in_order` or `shuffle`. Add `@<seconds>` (5 to 600) to change rounds on a timer, for example `shuffle@45`. Drills take `cap=<shots>` instead.

Settings (cvars):

| Setting | Default | What it is |
|---|---|---|
| `mechtrak_key_flip_last` | `F7` | The key that flips the last attempt |
| `mechtrak_token` | empty | The plugin token, sent by the launcher |

## Source layout

```
MechTrak.sln
Mechtrak/
  MechTrak.cpp/.h       The plugin: startup, game hooks, commands, attempt counting, pack rounds
  AimDrill.cpp/.h       Aim drill: flight prediction, hit or miss, resetting the ball
  Session.cpp/.h        Turns a session into JSON and back
  Backend.cpp/.h        Background thread for the server: uploads, retries, heartbeat
  Http.cpp/.h           Small HTTPS helper (WinHTTP)
  Livedata.cpp/.h       Background thread that sends live data to the launcher
  Settings.cpp/.h       Settings (cvars)
  Config.cpp/.h         Server address
  ShotStats.h           Attempts, goals and history of one shot
  version.h             Plugin version
  update_version.ps1    Raises the build number (runs before each build)
  BakkesMod.props       Where to find the BakkesMod SDK
  json.hpp              nlohmann/json, a third-party library (MIT license)
```

## Building

You need:

- Windows
- Visual Studio 2022 with the **Desktop development with C++** workload
- [BakkesMod](https://bakkesmod.com/), which includes the SDK

Steps:

1. Close Rocket League. The build replaces the installed plugin, and that fails while the game is using it.
2. Open `MechTrak.sln`.
3. If BakkesMod isn't in its default folder (`%APPDATA%\bakkesmod\bakkesmod`), set `BakkesModPath` in `Mechtrak/BakkesMod.props`.
4. Build `Release | x64`. It is the only configuration.

Every build also does this:

- adds 1 to `VERSION_BUILD` in `version.h`
- runs BakkesMod's `bakkesmod-patch.exe` on the DLL
- copies `MechTrak.dll` and `MechTrak.pdb` into `%APPDATA%\bakkesmod\bakkesmod\plugins`, replacing the installed plugin

## Good to know

- Attempts are only counted in custom training and in the aim drill, not in normal freeplay or matches.
- Without a session started from the launcher, nothing is counted.
- When it loads, the plugin sets F7, F8 and F9 and adds itself to BakkesMod's `plugins.cfg`. While it is loaded it keeps BakkesMod's own auto shuffle off, because that would break In order plans.
- On the first attempt of a session, a goal can occasionally be recorded without its attempt.
- There are no automated tests. Changes are tested by hand in the game.

## Disclaimer

MechTrak is an independent project and is not affiliated with, endorsed by, or sponsored by Psyonix or Epic Games. Rocket League is a trademark of its owner. Thanks to [BakkesMod](https://bakkesmod.com/) for the SDK.
