# IslandTimer — minimal ActivityKit + WidgetKit Dynamic Island fixture

45-minute Live Activity test app for the Nezha iOS 16.7.16 port.

## What it proves

| Layer | Proof |
| --- | --- |
| ActivityKit client | App requests one local Live Activity (`pushType: nil`) |
| WidgetKit | Extension embeds an `ActivityConfiguration(for: TimerAttributes.self)` |
| Dynamic Island | `compactLeading` / `compactTrailing` / `minimal` + 3 expanded regions |
| Timer | 45:00 countdown is rendered by `Text(timerInterval:)`, not 1 Hz app updates |
| Lifecycle | start / pause / resume / +5 min / end, all logged to `Library/Logs/IslandTimer.log` |

## Build (macOS only)

```bash
brew install xcodegen
./scripts/build_unsigned_ipa.sh
```

Produces `artifacts/build/IslandTimer-unsigned.ipa`, ad-hoc signs the nested
`.appex` first, then the app, and runs `scripts/inspect_ipa.py`.

The repo host is Windows and has no `swiftc` / `xcodebuild`; the only build
gate is a macOS machine or a macOS CI runner. See
`ci/islandtimer-macos.yml.in` (inactive template; copy to
`.github/workflows/` only with explicit approval).

## Host-side check (runs here)

```bash
python apps/islandtimer/scripts/accept_static.py
```

## Install on the Nezha volume

Use the existing `nezha_appinst` path (LSApplicationWorkspace install), not a
manual bundle copy: a third-party app needs a data container + LaunchServices
registration. The widget extension must be registered by `pkd`/`pluginkit`; that
is the one unproven link in the acceptance matrix.

## Device acceptance

See `docs/ISLAND_ACTIVITYKIT_2026-12-01.md` §6. Preconditions: boot with the
canonical NSB (subtype 2556, `system aperture ENABLED`), app installed,
`chronod` running. Nothing in this app boots, flashes, or writes the volume.