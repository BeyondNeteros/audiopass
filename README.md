# audiopass — low-latency "Listen to this device" replacement

Plays any input device (e.g. the Elgato 4K60 Pro MK.2) on any output device.
It doesn't rely on Windows' "Listen to this device" feature. Turn that off for
the capture card, or you'll hear the audio twice.

## Download

Get `audiopass.exe` from the [latest release](../../releases/latest). It's a single file
with nothing to install: put it in its own folder (it saves its settings and log next to
itself) and run it. Windows 10 or 11.

## Use

Run `audiopass.exe`. A small window opens:

- **Status line**: Playing, with the estimated latency and dropout count, or what
  it's waiting for.
- **Input**: the capture card (picked automatically the first time).
- **Output**: **Default playback device** follows whatever Windows uses right now. Switch
  between headphones and speakers in Windows and audiopass moves with it. You can also
  pick one fixed device.
- **Start with Windows**.

Choices are saved to `audiopass.ini` next to the exe.

**Closing the window keeps it playing** in the notification area (tray). Click the
tray icon to open the window again; right-click it for **Pause** and **Exit**. The icon
shows the state:

- green with sound waves: playing
- amber: waiting for a device or reconnecting
- grey: paused
- red: a device couldn't be opened (for example, another app holds it in exclusive mode)

Starting `audiopass.exe` again while it runs just brings its window back. If a device is
unplugged or the card restarts, it reconnects on its own as soon as the device returns.

The window follows Windows' light or dark mode, and scales with display settings.

### Start with Windows

audiopass lists itself under **Task Manager > Startup apps** (and Settings > Apps >
Startup) as "audiopass", switched **off** at first. Turn it on there or with the
checkbox. Both change the same setting. At sign-in it starts straight to the tray with no
window. If you move the folder, the entry follows the next time you run it from the new
place.

### Log

`audiopass.log` next to the exe records starts, device changes, reconnects and each
dropout.

## Console version

`audiopass-cli.exe` is the same engine in a console window, handy for diagnosing problems.
Only one copy of audiopass, window or console, plays at a time.

```
audiopass-cli.exe            first run: pick input + output, saved to audiopass.ini
audiopass-cli.exe --setup    pick devices again
audiopass-cli.exe --list     show devices, formats and engine periods
```

Stop with Ctrl+C. The status line shows estimated latency, the buffer, the
worst-case headroom, the clock correction and the dropout count.

Options (both programs; add `--save` in the console to make them the new defaults):

| option | meaning |
|---|---|
| `--in <n or name>` / `--out <n or name or default>` | device by number from `--list`, part of its name, or `default` |
| `--margin <ms or auto>` | spare audio kept at the worst moment. Auto starts at 2 ms and adds 1 ms after each dropout |
| `--taps 32` | shorter resampler: about 0.3 ms less delay, slightly softer top end (default 64) |
| `--gain <dB>` | volume, e.g. `--gain -6` |
| `--period default` | don't request the driver's minimum engine period |
| `--quiet` | no status line (console) |

## How it keeps latency low

- WASAPI, event-driven (no polling). Both audio threads run at "Pro Audio" priority.
- Asks for the smallest engine period the driver allows. Your current devices
  all report a 10 ms minimum, so 10 ms is what you get.
- Only one output period (+3 ms) is queued in the output device, not Windows'
  full ~22 ms buffer.
- The capture card and the output have separate clocks. The program doesn't
  drop or repeat samples to make up the difference. It adjusts the playback rate
  very slightly (64-tap windowed-sinc resampler, usually under 100 ppm). It
  steers the *lowest* buffer level toward the safety margin, so uneven packet
  delivery from the card doesn't cause dropouts.

Measured here: about 35 ms estimated end to end (capture 10 + buffer ~12 + filter
0.7 + output 13). CPU use is about 0.3 % of one core and RAM about 12 MB.

## Build

MSYS2 MinGW64, from Git Bash or the MSYS2 shell:

```
sh build.sh
```

It builds `audiopass-cli.exe`, uses it to draw `audiopass.ico` if that's missing, then
builds `audiopass.exe` with the icon, version info and manifest from `audiopass.rc`.
Plain C++ and Win32: no frameworks, a ~0.5 MB exe.
