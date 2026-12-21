# Installing Homeworld: Unbound PC VR (Windows)

You need a Windows 10 or 11 PC that runs SteamVR, a SteamVR-compatible headset
and controllers, and your own copy of Homeworld (or the free demo files).

## 1. Set up SteamVR

1. Install **SteamVR** from Steam and connect your headset to the PC:
   - **Steam Frame:** connect it to the PC as a PC VR headset.
   - **Quest:** use Steam Link (or Quest Link / Air Link, then start SteamVR).
   - **Index, Vive, WMR:** as usual for SteamVR.
2. Make SteamVR the **OpenXR runtime**: in SteamVR's settings find the OpenXR
   option (on older versions it's under the *Developer* tab) and choose
   *Set SteamVR as OpenXR runtime*. If another app (Oculus, Virtual Desktop,
   WMR) holds the runtime, the game won't find your headset.

## 2. Get the build

1. Go to [Releases](../../releases) and download the latest
   `Homeworld-Unbound-PCVR-<version>.zip`.
2. Extract it to a folder of your own, for example
   `C:\Games\Homeworld-PCVR`. Avoid `Program Files` (the game writes its log
   next to the exe).

## 3. Add the game data

The build contains no game data — copy it from your own copy of Homeworld.

**Full campaign** (from the *Homeworld Remastered Collection* on Steam):

1. Open `...\steamapps\common\Homeworld\Homeworld1Classic\Data`
   (in Steam: right-click Homeworld Remastered → *Manage* → *Browse local
   files*, then `Homeworld1Classic\Data`).
2. Copy these three files into your game folder, next to `homeworld.exe`:
   - `homeworld.big`
   - `HW_Music.wxd`
   - `HW_Comp.vce`
3. For the movies between missions, also copy the whole **`Movies`** folder,
   so your game folder has `Movies\00_01.bik` … `Movies\16_17.bik`.

**Demo campaign** (free): download the
[Gardens of Kadesh demo files](https://gitlab.com/gardens-of-kadesh/demo-assets)
(the *Code* button → *zip*), copy everything inside its `assets` folder into
your game folder and run `homeworld-demo.exe`.
Don't mix the two: remove the demo files (especially `Update.big`) before
playing the full game.

Your folder should look like this:

```
Homeworld-PCVR\
  homeworld.exe          homeworld-demo.exe
  homeworld.big          HW_Music.wxd          HW_Comp.vce
  Movies\                HD\                   licenses\
  SDL2.dll  libopenxr_loader.dll  avcodec-61.dll ... (and the rest of the zip)
```

## 4. Play

1. Start SteamVR and put the headset on.
2. Double-click `homeworld.exe` (full game) or `homeworld-demo.exe` (demo).
3. In the headset, the tablet on your left hand has a **Help** tab listing
   every control with your controller's actual buttons.

## Updating

Extract the new version's zip over the same folder. Your game data files
stay where they are.

## Changing buttons

SteamVR → *Settings* → *Controllers* → *Manage Controller Bindings* → choose
**Homeworld** → *Custom* → *Edit this binding*. Every command is listed by
what it does. The in-game Help tab updates to match within a few seconds.

## Troubleshooting

- **The game opens flat on the monitor instead of in the headset:** OpenXR
  couldn't start. Check SteamVR is running and is the OpenXR runtime (step 1).
- **The game closes at once or reports missing data:** the data files
  aren't next to `homeworld.exe`, or demo and full-game files are mixed.
- **No movies between missions:** the `Movies` folder is missing or not
  directly inside the game folder.
- **Anything else:** the game writes `homeworld-log.txt` next to the exe on
  every run (and `crash-report.txt` if it crashes). Open an
  [issue](../../issues) and attach them, with your headset and controllers.
