# **ovrclock-tool**

Per-game CPU, GPU and memory clocks for Switch 2 under kaiHEN.

<img src="screenshot.jpg" alt="Screenshot" width="800">

- `plugin/` – `ovrclock.nso`. Holds the clocks for each game’s profile through `clkrst`.
- `app/` – `ovrclock.nro`. Companion homebrew that shows current clocks and lets you edit profiles.
- `common/ovrclock_ipc.h` – IPC protocol between the two.

### Build

```sh
make -C plugin
make -C app
```

(Requires ounce-devkit with `DEVKITPRO` set.)

### Install

1. Copy `plugin/ovrclock.nso` → `sdmc:/kaihen/plugins/`
2. Copy `app/ovrclock.nro` → `sdmc:/switch/`
3. Restart your Switch 2 (or have a newer kaiHEN with hot reloading and reload kaiHEN)
