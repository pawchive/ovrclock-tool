# ovrclock

Per-game CPU, GPU and memory clocks for Switch 2 under kaiHEN.

- `plugin/`: `ovrclock.nso`, a kaiHEN plugin. It holds the clocks at each
  game's profile through `clkrst`, the way OunceSX2 boosts the CPU.
- `app/`: `ovrclock.nro`, the companion app for hbmenu. It shows the clocks
  and edits profiles through the plugin's IPC service.
- `common/ovrclock_ipc.h`: the protocol between the two.
- `probe/`: the read-only probe used to confirm `clkrst` on Switch 2.
- `research/`: undervolting research: a read-only `pcv` dumper and a script
  that looks for DVFS tables in it. See `research/README.md`.

## What the probe found

| Clock | Allowed range (from `clkrst`) | Seen at startup |
|---|---|---|
| CPU | 115.2 – 1702.4 MHz | 1100.8 MHz |
| GPU | 306.0 – 1389.75 MHz | 561.0 MHz |
| Memory | 204.0 – 3750.0 MHz | 2133.0 MHz |

The plugin only sets rates inside these ranges. It reads the ranges again at
every start, so it never sets a rate the system doesn't accept.

## Build

With ounce-devkit installed (`DEVKITPRO` set):

```sh
make -C plugin
make -C app
```

## Install

1. Copy `plugin/ovrclock.nso` to `sdmc:/kaihen/plugins/`.
2. Copy `app/ovrclock.nro` to `sdmc:/switch/`.
3. Restart kaiHEN.

## Use

- The app lists every installed game by name (through `ns:am2` and `set`,
  as local-update-tool uses them): recently played and profiled games first,
  then the rest. Names come from the system language, or English when the
  console font can't draw them.
- In the app: choose **Default** or a game, press A, set each clock for
  **Handheld** and **Docked** with Left/Right (Y copies handheld to docked),
  then press A to save. "system" leaves that clock alone.
- A game's own profile replaces Default completely. Default applies to every
  game without one. Nothing is changed while no game runs.
- The header shows the mode (docked/handheld), the SoC and board
  temperatures, and the temperature limit.
- On the list: Y turns ovrclock off or on; L/R change the temperature limit
  (off, or 60–95 °C).

hbmenu runs inside the game you held R on, so while the app is open, that
game's profile (or Default) is applied.

## Files on the SD card

- `sdmc:/ovrclock/config.ini`: settings. The app rewrites it; you can also
  edit it by hand and restart kaiHEN.

  ```ini
  [ovrclock]
  enabled = 1
  temp_limit = 80

  [default]
  handheld_cpu = 0
  handheld_gpu = 0
  handheld_mem = 0
  docked_cpu = 0
  docked_gpu = 0
  docked_mem = 0

  [game.04007EF01F8AE000]
  handheld_cpu = 1408
  handheld_gpu = 0
  handheld_mem = 0
  docked_cpu = 1408
  docked_gpu = 1007.25
  docked_mem = 3200
  ```

  Rates are in MHz; 0 leaves that clock to the system. A plain `cpu`, `gpu`
  or `mem` key sets both modes. `temp_limit` is in °C; 0 turns it off.
- `sdmc:/ovrclock/ovrclock.log`: game starts and stops, dock changes, every
  clock change, every time the system moves a clock that ovrclock holds, and
  every time the temperature limit kicks in or clears. Cleared when
  it passes 64 KiB at startup.
- `sdmc:/ovrclock/recent.txt`: the games the plugin has seen, listed first
  in the app.

## How it holds clocks

Every 500 ms the plugin checks the running game (`pm:dmnt`) and each clock.
If the system moved a clock that ovrclock holds (dock change, sleep, the
game's own performance setting), it remembers the system's new rate and sets
the profile's rate again. When no profile applies, the game closes, or the
plugin stops, it puts back the rate the system last chose.

Every 2 s it reads the temperatures and the mode, as Ultrahand's Switch 2
(`ounce`) branch does:

- **Temperatures:** `ts`, one session per read: device `0x41000002` for
  the SoC and `0x41000001` for the board.
- **Docked or handheld:** `apm` GetPerformanceMode (Boost = docked). `apm` is
  opened and closed for each check, never kept open: it's served by AM, which
  launches games, and Ultrahand found that holding a session kept games and
  homebrew from launching (its issue #350). If the mode can't be read, the
  handheld profile is used.
- **Temperature limit:** when the SoC reaches the limit (80 °C by default),
  every clock goes back to the system. Profiles come back once it's 5 °C
  below the limit.

The plugin looks up only `clkrst`, `pm:dmnt`, `ts` and `apm`; the app adds
`ldr:ro`, `ns:am2` and `set`. All are known to exist on Switch 2. Through kaiHEN's SM
proxy, a lookup of a service that doesn't exist stalls HEN and every program
until a reboot (kaiHEN `hen/source/sm_proxy.hpp`), which breaks hbmenu.

`app/source/title_name.c` is local-update-tool's NACP title decoder (MIT,
Copyright (c) 2026 Alex K); it handles Switch 2's compressed title format.
Building the app needs devkitPro's `switch-zlib`.

## Limits and safety

- **Heat and battery.** The temperature limit only reacts once the SoC is
  already hot, and 80 °C is a cautious guess, not a known Switch 2 figure.
  Rates above the docked clocks, especially GPU and memory near the top of
  the range in handheld, can drain the battery fast or crash games. Raise one
  clock at a time, and watch the temperatures in the app.
- **Clean stop needs a newer devkit.** ounce-devkit 20261115b's libkaihen
  has no `pluginServiceAcceptExit`. With it, HEN ends the plugin at once when
  you stop or restart it, without putting the system's clocks back (the
  system resets them at the next sleep, dock change or game start). The
  plugin uses the call automatically once it's built with a libkaihen that
  has it.
- Up to 128 profiles and 24 recent games.
