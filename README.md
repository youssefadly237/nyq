# nyq

<!-- markdownlint-disable MD013 -->

named after Nyquist Theorem

> [!NOTE]
> Some changes, testing and review were AI-assisted.

One replacement for `playerctl`, `pw-cli`, `pw-mon` and friends: a small daemon
that monitors PipeWire audio sinks and MPRIS media players and exposes their
state over a Unix socket as newline-delimited JSON, with properly formatted
output for status bars and desktop widgets.

## Dependencies

- PipeWire
- libsystemd (sd-bus)
- cJSON
- pthread

## Building

```bash
make
```

## Usage

Start the daemon (keep it running in the background or as a systemd user
service):

```bash
nyq daemon
```

Listen for events:

```bash
nyq listen
nyq listen --type sink
nyq listen --type player
nyq listen --type player --player spotify
```

### Sink commands

```bash
nyq sink status
nyq sink vol-up
nyq sink vol-down
nyq sink mute
nyq sink next      # cycle to next sink
nyq sink prev      # cycle to previous sink
nyq sink set-default NAME   # set the default sink by name
nyq sink vol-set LEVEL      # set absolute level (0.0-1.0 or NN%)
```

### App commands

`NAME` matches an app's stream by its app/player name (e.g. `spotify`, `brave`,
`mpv`) and defaults to the focused app, resolved by the daemon. Sink and app
commands are applied by the daemon when it is running and fall back to direct
PipeWire one-shots otherwise; unnamed app/player verbs require the daemon.

```bash
nyq app volume                         # print the focused stream's volume/mute
nyq app volume 0.5                     # set absolute level
nyq app volume +0.05                   # relative
nyq app volume spotify 0.5             # explicit player
nyq app mute   [on|off|toggle]
nyq app move   [NAME] SINK             # move the stream to a sink by name
nyq app move   [NAME] --next|--prev    # cycle the stream to another sink
nyq app move   [NAME] --default        # move the stream to the default sink
nyq cycle-next|cycle-prev              # focus the next/previous app
nyq focus NAME                         # focus an app by name
```

### Player commands

Player commands accept selection options anywhere after `player`:

- `--player=LIST` - comma-separated names, ordered; `%any` matches the rest
- `--ignore-player=LIST` - exclude these players
- `--all-players` - act on every selected player instead of just the first

Without `--player`, the focused app's player (resolved by the daemon) is
preferred, then any other player.

`--format=TEMPLATE` replaces the JSON output with a rendered line. Variables are
the fields of the command's JSON output (metadata keys for `metadata`), with the
functions `lc`, `uc`, `duration` (seconds to `m:ss`), `trunc(value, n)` and
`default(value, fallback)`. `keys()` prints the variable names available for the
current command and player:

```bash
nyq player status --format '{{ status }}: {{ artist }} - {{ title }}'
nyq player metadata --format '{{ album }} - {{ duration(length) }}'
nyq player metadata --format '{{ keys() }}'
```

```bash
nyq player list
nyq player status
nyq player status --player=spotify
nyq player play-pause
nyq player play-pause --ignore-player=chromium
nyq player play-pause --player=vlc,%any
nyq player play        # also: pause, stop
nyq player next        # also: prev
nyq player position
nyq player seek        OFFSET      # relative seek, seconds (+/-)
nyq player seek-abs    POSITION    # absolute seek, seconds
nyq player volume      [LEVEL|+DELTA|-DELTA]
nyq player vol-up      # also: vol-down
nyq player loop        [None|Track|Playlist]
nyq player shuffle     [on|off]
nyq player open        URI
nyq player metadata    [KEY...]
```

## Event format

All events are JSON objects terminated by a newline. Events are broadcast to all
connected `listen` clients whenever state changes.

### Sink events

**Sink added/removed:**

```json
{ "type": "sink", "name": "alsa_output.pci-0000_06_00.6.analog-stereo", "nick": "ALC257 Analog", "event": "added", "default": true }
{ "type": "sink", "name": "alsa_output.pci-0000_06_00.6.analog-stereo", "nick": "ALC257 Analog", "event": "removed" }
```

Emitted when a PipeWire audio sink appears or disappears. `nick` is optional
(omitted when the node has no nick).

**Sink volume/mute update:**

```json
{
  "type": "sink",
  "name": "alsa_output.pci-0000_06_00.6.analog-stereo",
  "nick": "ALC257 Analog",
  "level": 0.75,
  "muted": false,
  "icon": "\uf028",
  "default": true
}
```

Emitted when volume or mute changes. `level` is perceptual (cubic root of
linear), range `0.0-1.0`.

**Sink default switch:**

```json
{ "type": "sink-switch", "name": "alsa_output.pci-0000_06_00.6.analog-stereo" }
```

Emitted when the default sink changes (via `sink-next`/`sink-prev` or PipeWire
metadata).

**Sink list (sink-status):**

```json
{
  "type": "sink-list",
  "sinks": [
    {
      "name": "snapcast",
      "level": 1,
      "muted": false,
      "icon": "\uf028",
      "default": false
    },
    {
      "name": "alsa_output...",
      "nick": "ALC257 Analog",
      "level": 0.75,
      "muted": false,
      "icon": "\uf028",
      "default": true
    }
  ]
}
```

One-shot response to `nyq sink-status`.

### Player events

**Player added/updated:**

```json
{
  "type": "player",
  "name": "spotify",
  "title": "Scatterbrain",
  "artist": "Emei",
  "status": "Playing",
  "volume": 1.0,
  "loop": "None",
  "shuffle": false,
  "rate": 1.0,
  "can-control": true,
  "can-play": true,
  "can-pause": true,
  "can-next": true,
  "can-prev": true,
  "can-seek": true
}
```

Emitted when a player appears, or when its metadata/status/volume changes.
`loop`, `shuffle`, `rate` and the `can-*` capabilities come from the MPRIS
Player interface; `muted` is included when a PipeWire stream is matched.

**Player removed:**

```json
{
  "type": "player",
  "name": "spotify",
  "title": "",
  "artist": "",
  "status": "Stopped",
  "volume": 0.0
}
```

Emitted when an MPRIS player disconnects.

**Player focus switch:**

```json
{ "type": "player-switch", "name": "spotify" }
```

Emitted when the focused player changes (via `cycle-next`/`cycle-prev`/`focus`,
or when the focused player disconnects and another exists).

**Player list (player-status):**

```json
{
  "type": "player-list",
  "players": [
    {
      "name": "spotify",
      "title": "Scatterbrain",
      "artist": "Emei",
      "status": "Playing",
      "volume": 1.0,
      "focused": true
    }
  ]
}
```

One-shot response to `nyq player-status`.

### Stream events

```json
{ "type": "stream", "name": "spotify", "event": "added" }
{ "type": "stream", "name": "spotify", "event": "removed" }
```

Emitted when a PipeWire audio stream (e.g. a playing application) appears or
disappears. May also include `"title"` and `"artist"` when the stream is matched
to an MPRIS player.

## Known issues

- Spotify exposes `Volume` via MPRIS but reports a low value instead of true
  mute. Muted audio shows `"level":0.0` rather than `"muted":true`.
- Brave/Chromium browsers expose one MPRIS interface for the whole browser.
  Multiple tabs map to the same player name, so per-tab title/artist is
  impossible.
