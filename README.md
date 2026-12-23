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

After each touch, the plugin simulates the ball's flight (gravity, drag and bounces with spin) in steps of 1/120 second until it reaches the backboard. If any part of the ball overlaps the target, it's a hit.

## How it talks to the launcher and the server

```
MechTrak Launcher  --- commands (RCON) ----------->  Plugin
MechTrak Launcher  <-- live data (HTTP, this PC) --  Plugin
MechTrak server    <-- sessions (HTTPS) ---------->  Plugin
```

- **Commands** come from the launcher through BakkesMod's RCON.
- **Live data** goes to the launcher's overlay about 10 times a second and never leaves your PC.
- **Sessions** are uploaded after each shot, and a heartbeat is sent every 30 seconds except during online matches.
- **The game never waits for the internet.** Requests run on a background thread, and session data is only touched on the game thread.
- **Failed uploads are retried** after 2, 5, 10 and then every 30 seconds. Each upload is the whole session, so only the newest one is kept.
- **Sign-in uses a limited plugin token**, never your password. A plain text copy is kept in BakkesMod's `data/mechtrak/mechtrak_token.json`, so don't share that file.

## Keys

| Key | Action |
|---|---|
| F7 | Flip the last attempt between goal and miss |
| F8 / F9 | Previous / next shot |

Type `stats_show` in the BakkesMod console (F6) to print your stats. Every command and setting is listed in [docs/commands.md](docs/commands.md).

## Source layout

All the code is in `Mechtrak/`:

| File | What it does |
|---|---|
| `MechTrak.cpp` | Game hooks, commands, attempt counting, moving the pack |
| `AimDrill.cpp` | Aim drill: flight prediction, hit or miss |
| `Backend.cpp` | Background thread for the server: uploads, retries, heartbeat |
| `Livedata.cpp` | Background thread that sends live data to the launcher |
| `Session.cpp` | Turns a session into JSON and back |

`json.hpp` is [nlohmann/json](https://github.com/nlohmann/json), a third-party library (MIT license).

## Building

You need Windows, Visual Studio 2022 with the **Desktop development with C++** workload, and [BakkesMod](https://bakkesmod.com/), which includes the SDK.

1. Close Rocket League.
2. Open `MechTrak.sln`.
3. If BakkesMod isn't in its default folder, set `BakkesModPath` in `Mechtrak/BakkesMod.props`.
4. Build `Release | x64`.

Each build raises the build number in `version.h` and **replaces the plugin installed in BakkesMod**.

## Limitations

- Attempts are only counted during a session started from the launcher, in custom training or the aim drill.
- On the first attempt of a session, a goal can occasionally be recorded without its attempt.
- While loaded, the plugin keeps BakkesMod's own auto shuffle off, because it would break In order plans.
- There are no automated tests. Changes are tested by hand in the game.

## Disclaimer

MechTrak is an independent project and is not affiliated with, endorsed by, or sponsored by Psyonix or Epic Games. Rocket League is a trademark of its owner. Thanks to [BakkesMod](https://bakkesmod.com/) for the SDK.
