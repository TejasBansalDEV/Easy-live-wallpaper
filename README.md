# Easy Live Wallpaper

A live wallpaper for Windows laptops that have nothing to spare. Made for a
2 GB RAM machine: one 120 KB exe, no installer, no browser engine, no .NET, no
video player running in the background.

## Use it

1. Download **[EasyLiveWallpaper-32bit.exe](https://github.com/TejasBansalDEV/Easy-live-wallpaper/raw/HEAD/download/EasyLiveWallpaper-32bit.exe)**. It runs on
   both 32-bit and 64-bit Windows, from Windows 7 on. There is also a
   [64-bit version](https://github.com/TejasBansalDEV/Easy-live-wallpaper/raw/HEAD/download/EasyLiveWallpaper-64bit.exe) for 64-bit Windows only.
2. Double-click it and choose a video, GIF or picture (or drop the file on the exe).
   It is converted once, for your screen, with a progress bar.
3. Everything else is in the tray icon next to the clock: live RAM/CPU reading,
   change wallpaper, quality, battery behaviour, pause, start with Windows, exit.
   Starting the exe again also opens the file chooser.

The exe is not code-signed, so Windows SmartScreen may warn the first time:
*More info > Run anyway*.

## Measured

By the automated test on real Windows desktops (builds 20348 and 26100, both
exe versions, 1024 x 768 screen):

| | RAM (working set) |
|---|---|
| Playing a video or the built-in scene | about 7.5 MB |
| Stopped (covered, locked, paused...) | under 1.5 MB |

RAM grows with the screen, because one uncompressed picture is kept: add about
1 MB for 1366 x 768 and 5 MB for 1920 x 1080. The tray menu shows the live
numbers on your own machine. The converter uses more, but only while its
progress bar is on screen.

## Why it is so light

Normal live wallpapers decode H.264 or run a web page all day. This one moves
all of that work to a one-time conversion in a separate process that exits
afterwards. What stays running only copies small blocks of pixels.

**Made cheap before it plays (once)**

1. Shrinks the video to your laptop's exact resolution. A 4K file is never touched again.
2. Lowers the frame rate to 10, 15 or 24 fps, and never above the source's own.
3. Finds the parts of the picture that did not change and stores nothing for them.
4. Ignores video compression noise, so "still" areas really are still.
5. Stores moving parts as "copy from over there", solid colours and gradients where possible.
6. Keeps the data rate capped, so an old hard disk is not kept busy.
7. Limits loops to 60 seconds.

**While playing**

8. No video decoder, GPU context, browser or audio is loaded.
9. One thread, one picture in memory and one 64 KB file buffer.
10. Only changed blocks are drawn.
11. Only the parts not hidden behind windows are drawn.
12. Halves its updates when less than 40% of the desktop shows, when the CPU is
    over 70% busy, or on battery; quarters them when several of these apply.
13. Watches its own cost and halves its updates if your CPU finds it hard.
14. Drops late frames instead of racing to catch up.
15. Lets Windows group its wake-ups with others, so the CPU sleeps longer.
16. Asks for efficiency mode, below-normal CPU priority and low memory priority.
17. File dialogs and converting run in a separate process, so their DLLs never
    stay in memory.

**It stops completely when**

18. windows cover 90% or more of the desktop (this includes full-screen games and videos)
19. the screen is locked
20. the display is off or dimmed, or the lid is closed
21. the laptop sleeps
22. nobody has touched mouse or keyboard for 5 minutes
23. a screensaver runs
24. battery saver is on, or the battery is at 20% or less
25. Windows reports that memory is low (its picture memory is released at once)
26. the CPU has been 90% busy for about 3 seconds
27. it is a remote desktop session, or another user is logged in in front
28. you press Pause

**When stopped**

29. Hands unused memory back to Windows immediately.
30. After 20 seconds it also frees the picture and closes the file.
31. When locked, asleep, paused or with the display off it has no timer at all;
    it is woken by Windows, not by checking.
32. A still picture is drawn once and then costs no CPU at all.
33. Optionally turns black instead of freezing (tray menu).

## Limits

- The wallpaper appears on the main screen only.
- After changing the screen resolution, pick a Quality again to refit the video.
- Windows 7 needs an Aero theme. "N" editions need Microsoft's Media Feature Pack for video.
- Video formats are the ones your Windows can decode; MP4 (H.264) always works.
- Conversion itself is real work: expect high CPU for several minutes on an old
  laptop, once per wallpaper.

## Build

    make          # Linux with mingw-w64; creates build/*.exe
    make test     # codec tests

`src/codec.c` is the format, `src/player.c` the resident, `src/watch.c` finds
what is visible, `src/convert.c` the one-time converter. GitHub Actions tests
each push on real Windows desktops (`tests/windows_test.ps1`).
