# audiopass — low-latency "Listen to this device" replacement

Plays any input device (e.g. the Elgato 4K60 Pro MK.2) on any output device.
It doesn't rely on Windows' "Listen to this device" feature. Turn that off for
the capture card, or you'll hear the audio twice.

## Download

Get the `.zip` from the [latest release](../../releases/latest) and extract it to its own
folder (audiopass saves its settings and log next to itself), then run `audiopass.exe`.
There's nothing to install. Windows 10 or 11.

Browsers sometimes delete a downloaded `.exe` they haven't seen often, which is why the zip
is there. The first time you run it, Windows may show "Windows protected your PC". That
means the program is new and not signed, not that anything harmful was found: click
**More info**, then **Run anyway**.

## Use

Run `audiopass.exe`. A small window opens:

- **Status line**: Playing, with the estimated latency and dropout count, or what
  it's waiting for.
- **Input**: the capture card (picked automatically the first time).
- **Output**: **Default playback device** follows whatever Windows uses right now. Switch
  between headphones and speakers in Windows and audiopass moves with it. You can also
  pick one fixed device.
- **Mode**:
  - **Smooth** (default) keeps more spare audio so the card's uneven timing never runs
    it dry. About 7 ms more delay (~47 ms here).
  - **Lowest latency** runs as tight as it can (~40 ms here) and learns from any
    dropouts. Use it if you want every millisecond and can live with an occasional blip.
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

`audiopass.log` next to the exe records starts, device changes and reconnects. For each
dropout it records what caused it: the card's longest gap between packets, and how
late the output woke up. When a session ends it adds a summary line.

### It tunes itself

audiopass learns two small buffers for each input-and-output pair and mode and keeps them in
`audiopass-tuning.ini`:

- **Safety margin**: spare input audio kept for the moment just before the card's next
  packet arrives.
- **Output extra**: audio queued in the output device beyond one period.

| | Smooth | Lowest latency |
|---|---|---|
| Safety margin: start and floor | 8 ms | 2 ms, floor 1.5 ms |
| Output extra: start and floor | 4 ms, floor 3 ms | 3 ms, floor 1 ms |
| Raised after a dropout | 2 ms | 1 ms |

Each comes back down 0.5 ms after 10 minutes without trouble, never below its floor.
Each mode learns separately. Latency settles at what your hardware
actually needs, and switching devices doesn't start the learning over. Delete the file
to reset it.

If audio does break up, it fades out and back in over 2 ms instead of clicking. When
the card delivers a burst of queued audio, audiopass skips back to live with a 2 ms
crossfade.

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
| `--margin <ms or auto>` | spare audio kept at the worst moment. Auto (default) learns it per device pair |
| `--taps 32` | shorter resampler: about 0.3 ms less delay, slightly softer top end (default 64) |
| `--gain <dB>` | volume, e.g. `--gain -6` |
| `--period default` | don't request the driver's minimum engine period |
| `--mode <smooth or low>` | Smooth (default) or Lowest latency, as in the window |
| `--quiet` | no status line (console) |

## How it keeps latency low

- WASAPI, event-driven (no polling). Both audio threads run at "Pro Audio"
  priority, at its highest level.
- Asks for the smallest engine period the driver allows. Your current devices
  all report a 10 ms minimum, so 10 ms is what you get.
- Only one output period plus a learned 1–3 ms is queued in the output device, not
  Windows' full ~22 ms buffer.
- The capture card and the output have separate clocks. The program doesn't
  drop or repeat samples to make up the difference. It adjusts the playback rate
  very slightly (64-tap windowed-sinc resampler, usually under 100 ppm). It
  steers the *lowest* buffer level toward the safety margin, so uneven packet
  delivery from the card doesn't cause dropouts.

Measured here: 35–47 ms estimated end to end (capture 10 + buffer 12–22 + filter 0.7 +
output 11–13). Most of the range comes from the capture card. Some sessions it delivers
a 10 ms packet every 10 ms. Others it delivers two at once every 20 ms, and then the
buffer has to hold about 10 ms more. CPU use is about 0.3 % of one core and RAM about
12 MB.

## Build

MSYS2 MinGW64, from Git Bash or the MSYS2 shell:

```
sh build.sh
```

It builds `audiopass-cli.exe`, uses it to draw `audiopass.ico` if that's missing, then
builds `audiopass.exe` with the icon, version info and manifest from `audiopass.rc`.
Plain C++ and Win32: no frameworks, a ~0.5 MB exe.
