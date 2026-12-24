<p align="center">
  <img src="logo.jpg" alt="FrameCounter logo" width="480">
</p>

# FrameCounter

A tiny, open source in-game stats overlay for Windows. It shows your FPS and hardware usage in a thin strip in a corner of the screen:

```
144 FPS  CPU 32% 61°  GPU 87% 70°  VRAM 6.1G  RAM 11.2G
```

**[⬇ Download FrameCounter.zip](https://github.com/dri14maretti/FrameCounter/releases/latest/download/FrameCounter.zip)** (latest version, no installer)

You can also get the [bare .exe](https://github.com/dri14maretti/FrameCounter/releases/latest/download/FrameCounter.exe) or browse [all releases](https://github.com/dri14maretti/FrameCounter/releases).

- **Small:** a single exe of roughly 200 KB with nothing else to install.
- **Light on memory:** about 2.4 MB of RAM on average with every stat on ([details](#memory-use)).
- **Not injected:** FPS comes from Windows' own event tracing, so no code is loaded into your game.
- **Any GPU brand:** usage, temperature and VRAM are read from Windows, without an NVIDIA, AMD or Intel SDK.
- **Only reads what you show:** a stat you turn off is never sampled.
- **No network access:** the app has no networking code.

## Using it

You need 64-bit Windows 10 or 11.

1. Download the zip and extract it to a folder you can write to. Settings are saved next to the exe.
2. Run `FrameCounter.exe`. Windows asks for administrator permission, which is needed to count frames. If you decline, everything except FPS and CPU temperature still works.
3. Start your game in **borderless** or **windowed** mode. The overlay may not appear over exclusive fullscreen.

The exe is not code-signed, so SmartScreen may warn you the first time. If you trust the download, choose **More info > Run anyway**. You can compare it with `SHA256SUMS.txt` on the release page, or [build it yourself](#building-from-source).

### Controls

| Action | Result |
| --- | --- |
| Right-click the tray icon | Menu: settings, show or hide the overlay, exit |
| Double-click the tray icon | Open settings |
| Run `FrameCounter.exe` again | Open settings |
| Run `FrameCounter.exe /quit` | Close the running overlay |

In settings you choose which stats to show and which corner to use. Changes apply immediately.

### CPU temperature (optional, Intel only)

Windows has no API for the CPU's temperature sensor, so this stat needs a separate driver. Without it, the overlay shows `--`.

1. Install [PawnIO](https://github.com/namazso/PawnIO.Setup/releases/latest).
2. Download the [PawnIO modules](https://github.com/namazso/PawnIO.Modules/releases/latest) and copy `IntelMSR.bin` next to `FrameCounter.exe`.
3. Restart FrameCounter as administrator.

PawnIO is a separate project with its own license and is not included here.

### Memory use

| Setup | Memory in Task Manager | Total working set |
| --- | --- | --- |
| All stats on (default) | 2.4 MB | 17.9 MB |
| FPS off | 1.1 MB | 9.9 MB |

The total working set also counts Windows libraries that are shared with other programs. These are averages over two minutes of v0.1.0 on one Windows 11 PC, without the optional CPU temperature driver module. Usage stayed flat throughout. Your numbers may differ slightly.

### Troubleshooting

| Problem | Try |
| --- | --- |
| FPS shows `--` | Accept the administrator prompt, and make sure the game is the focused window. If you declined, untick and tick **FPS counter** in settings to be asked again. |
| The overlay is hidden behind the game | Switch the game to borderless mode. |
| CPU temperature shows `--` | Follow the steps above. AMD CPUs are not supported yet. |
| GPU stats show `--` | Update your graphics driver. Some GPUs, mostly integrated ones, do not report these values. |
| Something else | Turn on the log (below) and open an [issue](https://github.com/dri14maretti/FrameCounter/issues). |

To turn on the log, add this to `FrameCounter.ini` and restart the app. It writes `FrameCounter.log` next to the exe.

```ini
[Debug]
Log=1
```

To uninstall, exit from the tray menu and delete the folder.

## Building from source

You need:

- [Git](https://git-scm.com/)
- [Visual Studio or the Build Tools for Visual Studio](https://visualstudio.microsoft.com/downloads/) with the **Desktop development with C++** workload, which includes the compiler and the Windows SDK

```bat
git clone https://github.com/dri14maretti/FrameCounter.git
cd FrameCounter
.\build.bat
.\build\FrameCounter.exe
```

`build.bat` finds the compiler by itself, so any terminal works. It closes a running FrameCounter first, because Windows locks the exe while it runs.

## Making your own version

To keep your own copy, [fork the repository](https://github.com/dri14maretti/FrameCounter/fork) and clone your fork.

| File | Contents |
| --- | --- |
| `src/main.cpp` | The whole application |
| `src/app.rc`, `src/resource.h` | Settings screen layout and its control IDs |
| `src/app.manifest` | DPI awareness and app version |
| `src/app.ico` | Exe and tray icon |
| `build.bat` | Compiles everything into `build/` |
| `.github/workflows/build.yml` | Builds every push and publishes releases |

`main.cpp` is plain Win32 with no frameworks, split into commented sections:

1. **Settings** loads and saves `FrameCounter.ini`.
2. **Sampling** has one `Read...()` function per stat. RAM and CPU use normal Windows APIs, and GPU stats use the graphics kernel (`D3DKMT`) calls.
3. **FPS** listens for frame-present events through ETW, the technique [PresentMon](https://github.com/GameTechDev/PresentMon) uses, and counts those from the focused program.
4. **CPU temperature** talks to the optional PawnIO driver.
5. **Rendering** draws the text into a transparent, click-through window.
6. **Tray and settings screen.** The settings screen is a second, short-lived copy of the exe.

### Easy changes

The look and update rate are constants near the top of `main.cpp`: `kFontPt`, `kMarginDip`, `kBgAlpha`, `kPeriodMs` and `kFpsPeriodMs`. The font name is in `EnsureFont`.

### Adding a stat

1. Add a bit to `enum Stat`, then update `kStatCount`, `kAllStats` and the default of `g_enabled`.
2. Add a field to `Sample`, and one more `kNA` to the initial value in `Tick`.
3. Write a `Read...()` function that returns `kNA` when the value is unavailable, and call it from `ReadSample`.
4. Print it in `FormatText`.
5. Add a checkbox to `src/app.rc` with the ID `IDC_STAT0 +` the bit's index. IDs from `IDC_CORNER` (1010) up are taken, so move that one if you go past ten stats.

### Publishing a release

Push a version tag, and GitHub Actions builds the app and publishes the downloads. If you forked, enable Actions in your fork first and change the `dri14maretti` links in this README to your username.

```bat
git tag v0.2.0
git push origin v0.2.0
```

## Contributing

Issues and pull requests are welcome. Please keep the app small and dependency-free, make sure `build.bat` finishes without warnings, and say which Windows version, GPU and game you tested with. AMD CPU temperature support would be a great first contribution.

## License

[MIT](LICENSE)
