# Apple Music Labs

A small window that adds speed, pitch and reverb controls to the Apple Music app for Windows, live, while a song plays.

- **Speed**: slow a song down or speed it up (0.70x to 1.30x), with the pitch following along, like slowed + reverb and nightcore edits. Slowed songs get some reverb automatically.
- **Room**: Off, Reverb or Extra. **Extra** is a big reverb, and **Reverb** is the same one turned down. Off adds no reverb at normal speed.
- It works on normal songs and on Dolby Atmos songs.

## Install

1. Install **Apple Music** from the Microsoft Store if you don't have it yet.
2. [**Download apple-music-labs.zip**](https://github.com/goofery2735/apple-music-labs/releases/latest/download/apple-music-labs.zip) and unzip it into a normal folder, not Program Files.
3. Double-click **SETUP.bat**. It installs .NET 10 if it's missing (Windows may ask for permission once), adds an **Apple Music Labs** desktop shortcut and starts the app. Running it again is safe.
4. Open Apple Music and play a song. The Labs window finds it by itself.

To update, close Apple Music and Labs, then do steps 2 and 3 again. To remove it, close both and delete the folder and the shortcut.

## Good to know

- Labs works by loading a small DLL into Apple Music while it runs. It doesn't change any of Apple Music's files, so closing Apple Music removes it. Some antivirus programs don't like this kind of loading and may warn about it.
- An Apple Music update can stop it from working until Labs is updated.
- This is an unofficial mod. It is not made or supported by Apple.

## Building

You need the .NET 10 SDK, plus the Zig compiler 0.17.0 (from ziglang.org) unpacked into `tools/zig/`.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

That builds everything into `build/out`. Add `-Install` to copy the result into `dist/` (close Apple Music and the loader first). `src/native/room_switch_test.cpp` and `spatial_speed_test.cpp` are offline tests of the sound code.

## Third-party code

In `src/native/third_party`, each with its own licence file: MinHook, FFTConvolver, AudioFFT, Signalsmith Stretch and Signalsmith Linear.
