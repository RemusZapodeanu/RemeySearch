<p align="center"><img src="assets/icon.png" width="128" alt="Searchy icon"></p>

# Searchy

**Windows Search is broken and I don't like it, so I made my own.**

It often didn't find what I was looking for, and when my CPU was busy its panel opened empty and wouldn't load. Searchy is what I wanted instead: press **Alt+Space** (or **Alt+Enter**), a translucent bar slides in at the top of the screen, and you just type.

Blazing-fast, ultra-lightweight, native C++ / Win32. One ~462 KB exe, no runtime, no installer.

**[Download the latest release](https://github.com/RemusZapodeanu/Searchy/releases/latest)**

## What you get

- **Its own index.** It lists the files and folders on your fixed drives itself and keeps the list in memory, so it does not depend on the Windows Search service.
- **Holds up under load.** With all 32 threads of the CPU at 100%, my test searches among ~970,000 files and folders still took about 10 ms (searches usually take 8-40 ms).
- **Apps, files, folders, images, Windows settings and quick sums** in one list, with real icons and a preview for pictures.
- **Ranking that makes sense.** How well the name matches, how recently it changed, how close to the top of the drive it is and what you open often. Romanian and most common accents are ignored; apps also answer to initials (`vsc`) and forgive a typo.
- **Smooth.** A translucent black bar with its own frosted glass and a quick slide-in.
- **Taskbar too.** Over a full-screen game or video the taskbar comes up with the bar, as it does with Start.
- **Light.** About 40-50 MB of private memory while idle, some 30 MB of it the index (more for a moment when it rescans the drives), and no CPU use to speak of while it waits.
- **100% local.** No web results, no ads, no telemetry, no account.

Figures measured on the author's PC (Ryzen 9 9950X); yours will vary. The 10 ms is the search itself, not the time the bar takes to appear.

## Keys

| Key | What it does |
| --- | --- |
| Alt+Space or Alt+Enter | open or close the bar |
| Up, Down, Tab | move through the results |
| Enter | open (for a sum, copy the answer) |
| Ctrl+Enter, or right click and **Deschide locația** | show it in its folder (a Steam game opens its game folder) |
| Shift+Enter | run as administrator (opens normally when the item cannot) |
| Ctrl+C | copy the selected path |
| Esc, or a click outside | close |

## What it does not do

- It searches **names**, not what is inside files.
- It shows the 7 best matches, with no scrolling: type more to narrow it down.
- The right-click menu has one entry, **Deschide locația**. Settings, Store apps and web links have no folder to show.
- No network shares or USB sticks. External USB hard drives and SSDs count as fixed drives, so they are indexed, and you may have to quit Searchy before Windows lets you eject one.
- It does not look inside the Windows folder (or `Windows.old`), the Recycle Bin and other system folders, `node_modules`, `.git`, `__pycache__`, any folder named `Recovery`, or the caches in AppData.
- Windows settings come from a built-in list of the common ones, not every page.
- In sums a comma is a decimal point, not a thousands separator.
- It takes Alt+Space and Alt+Enter for itself and you cannot change them, so other programs stop getting them (the window menu, a new line in an Excel cell, Explorer's Properties, full screen in terminals, games and some players).
- The background blur is a picture taken as the bar opens, so it does not move.
- The interface is in Romanian.

## Install

Windows 11, 64-bit. Put `Searchy.exe` in a folder you will keep and run it. The first start reads your drives (about 15 seconds on the author's PC); later starts load the saved list almost at once.

To start it with Windows, right click the tray icon and tick **Pornește cu Windows**, or use `Searchy.exe --install` (`--uninstall` undoes it). The list and your launch history stay in `%LOCALAPPDATA%\Searchy`.

The exe is not code-signed, so SmartScreen may warn on the first run.

## Build

Needs the Visual Studio C++ tools and a Windows SDK.

```
build.cmd
```

Part of [RemeyTools](https://github.com/RemusZapodeanu/RemeyTools), together with [QuickSnap](https://github.com/RemusZapodeanu/QuickSnap) and [Vitals](https://github.com/RemusZapodeanu/Vitals).

made by Remey
