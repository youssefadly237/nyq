# nyq

<!-- markdownlint-disable MD013 -->

named after Nyquist Theorem

A small daemon that monitors PipeWire audio sinks and MPRIS media players and
exposes their state over a Unix socket as newline-delimited JSON.

made for building status bars and other desktop widgets.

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
```

### Player commands

`NAME` is an optional partial match against the player name (e.g. `spotify`,
`brave`).

```bash
nyq player status      [NAME]
nyq player play-pause  [NAME]
nyq player play        [NAME]
nyq player pause       [NAME]
nyq player stop        [NAME]
nyq player position    [NAME]             # print position in seconds
nyq player seek        OFFSET [NAME]      # relative seek, seconds (+/-)
nyq player seek-abs    POSITION [NAME]    # absolute seek, seconds
nyq player volume      [LEVEL|+DELTA|-DELTA] [NAME]
nyq player loop        [None|Track|Playlist] [NAME]
nyq player shuffle     [on|off] [NAME]
nyq player open        URI [NAME]
nyq player metadata    [NAME] [KEY...]
nyq player vol-up      [NAME]
nyq player vol-down    [NAME]
nyq player next        [NAME]
nyq player prev        [NAME]
nyq player cycle-next          # switch active player forward
nyq player cycle-prev          # switch active player backward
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

Emitted when the focused player changes (via
`player-cycle-next`/`player-cycle-prev`, or when the focused player disconnects
and another exists).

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
