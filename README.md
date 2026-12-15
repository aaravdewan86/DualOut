# DualOut

A small Windows system-tray utility that mirrors the system audio to **2 to 6 playback devices**
at once. It is a single native executable (about 300 KB) written in C++17 against Win32 and WASAPI,
with no third-party libraries, no runtime to install and no driver.

## Features

- Mirror system audio to 2–6 playback devices.
- Volume per output.
- Delay per output, -500 to +500 ms in 5 ms steps, to line speakers up with each other.
  Double-click a delay slider to reset it to `0 ms`.
- Mutes the Windows default device while mirroring, unless you pick it as an output, and restores
  it when you stop or exit.
- Reconnects when a speaker disappears and comes back.
- **Start with Windows** (per-user, no administrator rights), starting hidden in the tray.
- Recent stream events in the popup, so a dropout can be traced after the fact.

## Requirements

Windows 10 or 11, x64. Where process loopback is not available (older Windows 10 builds), DualOut
falls back to ordinary loopback capture of the default device; that path has had little testing.

## Using it

1. Put `DualOut.exe` in a folder you can write to (not `Program Files`) and run it.
2. Left-click the tray icon, choose how many outputs you want and pick a device for each.
3. Press **Start**. Right-click the tray icon for the menu, including **Exit**.

Things that behave differently from what you might expect:

- **The default device as an output** is played by Windows itself. DualOut cannot change its volume
  or delay it, and other outputs cannot be moved ahead of it.
- **Delays are relative.** A speaker can only be delayed, so the output with the lowest setting plays
  first and the others wait for the difference.
- **Volume keys** still control the muted default device and may unmute it. Use DualOut's sliders.
- **Settings** are saved in `config.ini` next to the exe. Move the two together.

## Known limitation: two Bluetooth speakers

Windows' classic Bluetooth (A2DP) stack typically permits only one active stereo stream per radio
(it depends on the Bluetooth hardware and driver). On such a PC the second Bluetooth speaker is
refused; DualOut tries twice, shows *"Windows limits simultaneous Bluetooth audio streams"* and keeps
the other outputs playing.

DualOut works best pairing **one** Bluetooth speaker with wired, AUX, USB, HDMI or built-in speakers,
rather than two classic Bluetooth speakers.

## How it works

- **WASAPI loopback capture.** Process loopback records the system mix without DualOut's own output,
  before the default device's mute, so there is no feedback and no "dummy" device is needed.
- **Per-endpoint format conversion.** Each output is opened in its own `GetMixFormat` format;
  captured audio is resampled and converted to it, with a small drift correction to keep separate
  device clocks together.
- **Gap silence on its own thread.** When a new sound starts, loopback capture can stall for around
  100 ms, long enough to empty the output queues and shift their delays. A dedicated thread feeds
  timed silence to all outputs meanwhile, so they stay aligned.
- **Isolated streams.** Each output renders on its own thread; a failing device is retried without
  disturbing the others.

## Building

Install [Build Tools for Visual Studio 2022](https://visualstudio.microsoft.com/downloads/) (or
Visual Studio) with the **Desktop development with C++** workload, then run:

```bat
build.bat
```

The result is `build\DualOut.exe`, with the C runtime linked statically. `build.bat` finds the
compiler itself, so a developer command prompt is not needed.

With CMake instead:

```bat
cmake -B out -A x64
cmake --build out --config Release
```

The executable is not code-signed, so Windows SmartScreen may warn about a downloaded copy.

## Diagnostics

`DualOut.exe --selftest=0,1` streams to the first two devices in the list for 12 seconds and writes a
report, including the device list, to `%TEMP%\DualOut-selftest.txt`. It plays the current system audio
on those devices and mutes the default device while it runs, so close DualOut first. The report
contains your device names; check it before sharing it.

## License

[MIT](LICENSE)
