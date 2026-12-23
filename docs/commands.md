# Commands and settings

## Keys

Set each time the plugin loads:

| Key | Action |
|---|---|
| F7 | Flip the last attempt between goal and miss |
| F8 | Previous shot |
| F9 | Next shot |

## Console commands

Type these in the BakkesMod console (F6):

| Command | What it does |
|---|---|
| `stats_show` | Print the stats of every shot |
| `stats_current` | Print the stats of the current shot |
| `stats_key_prev` / `stats_key_next` | Go to the previous or next shot |
| `mechtrak_flip_last` | Flip the last attempt between goal and miss |
| `stats_upload` | Upload the session now |
| `stats_save` | Save the session to a file in BakkesMod's `data/rl_best_stats` folder |
| `stats_reset` | Clear the current stats |

## Commands the launcher sends

Sent over BakkesMod's RCON:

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

## Settings (cvars)

| Setting | Default | What it is |
|---|---|---|
| `mechtrak_key_flip_last` | `F7` | The key that flips the last attempt |
| `mechtrak_token` | empty | The plugin token, sent by the launcher |
