# Track Editor

Draw a track in the launcher, in a phone's browser or in the Android app, press **Transfer**, and race it in GT6 under
Arcade > Single Race > User-Created Tracks.

> **Early version.** The editor needs two things this repository can't include: the scenery maps and GT6LocalServer.
> Both come from files you get yourself (below). A launcher step that makes the maps for you is planned.

## What you need

| What | Where it goes | Notes |
| --- | --- | --- |
| **GT6LocalServer** (by Nenkai, MIT licence) | a `server\` folder next to `GT6.exe`, or choose it on the launcher's Track Editor page | The game talks to it on this PC only (127.0.0.1). Nothing goes beyond this PC. |
| **Scenery maps** `scenery_deathvalley.json`, `scenery_eifel.json`, `scenery_eifel_flat.json`, `scenery_andalusia.json` | the `editor\` folder | Made by `tools\extract_scenery.py` from the scenery files of your own copy of Polyphony's GT6 Track Path Editor app (its coursemaker `.xml`, `_heightmap_mobile.bin` and `_rail_def.xml` files). |

```
python tools\extract_scenery.py "<folder with the app's scenery files>"
```

## Use it

1. Launcher > **Track Editor** > turn on **Use GT6LocalServer**.
2. **Open Track Editor**. Draw, then press **Transfer**.
3. **Play**, then Arcade > Single Race > User-Created Tracks.

**Long courses** (same page) lets every map take up to 33 km. Without it some long or winding tracks crash while loading,
so the editor refuses them.

## The Android app

`GT6TrackEditor.apk` is attached to the release. It's the same editor page in an app, with its own drawn art and nothing of
Polyphony's in it. It's signed with a debug key, so Android asks before installing it.

On the PC, in the editor's track list: the spanner (Options) > Use on Your Phone > **Show QR Codes**, and scan the code with
the app. Only then does the launcher also listen on this PC's home-network address (port 8088). Windows may ask about the
firewall: allow **Private networks** only. The phone talks only to the launcher, never to the game or GT6LocalServer.
The app copies its maps from the PC the first time. Transfer needs the PC.

## Known limits

- Custom tracks run at about 42 to 48 fps, against 57 to 60 on the game's own tracks.
- The app has been tested in the Android emulator only, not yet on a real phone or across a real network.
- OpenGL hasn't been tried with custom tracks.

## Where the code is

| Part | Files |
| --- | --- |
| Editor page | `editor\index.html`, `editor\tedgen.js` |
| Launcher | `launcher\editor_host.inc` (web server on 127.0.0.1:8088), `launcher\webview2.inc`, Track Editor page in `gt6_launcher.cpp` |
| Game | `runtime\hle\local_server.cpp`, `sys_net.cpp`, `cellFs.cpp` (only with `local_server=1`, TCP to 127.0.0.1 only), `runtime\core\rail_open.cpp` |
| Patches to the translated code | `tools\patch_course_tree.py`, `patch_rail_walls.py`, `patch_rail_open.py` (listed in `tools\patches.txt`) |
| Course files | `tools\ted.py` reads and writes `.ted` |
