# SmartShelf - Mini PC app

Kiosk app for the SmartShelf fruit-freshness station (Century pear and Brogdon avocado).
It runs on the shelf's Mini PC: three USB cameras, YOLO segmentation on OpenVINO,
an ESP32-S3 + SGP40 gas sensor, and a touch screen for customers. Each scan is sent to
our grading server and the result shows up on the SmartShelf website as a QR code.

Written in C++20 with Qt 6, OpenCV and the OpenVINO runtime.

## Folders

| Folder | What's in it |
|---|---|
| `src/` | app source |
| `assets/` | logo and icons (Qt resources) |
| `package/` | files that go next to the exe: config, YOLO model, object-check model, .bat launchers, ESP32 firmware |
| `release/SmartShelf/` | ready-to-run build for Windows x64 (exe + Qt / OpenCV / OpenVINO DLLs + models) |
| `tools/object_check/` | Python scripts that build the object-check model and photo bank |
| `docs/` | full guide (`GUIDE.md`) and screenshots |

Big files (models, DLLs, exe) are stored with Git LFS, so install it before cloning:

```powershell
git lfs install
git clone https://github.com/siraulongindibidwal/SMARTSHELF-REPOSITORY.git
```

## Running the build

1. Copy `release/SmartShelf` to the Mini PC, e.g. `C:\SmartShelf`.
2. Put `smartshelf_publish_token.txt` (ask the team, it's not in the repo) next to `SmartShelf.exe`.
3. Check `smartshelf_config.json`: camera numbers, `ESP32_SERIAL_PORT` (COM5 on our Mini PC).
4. Run `Start SmartShelf.bat`.

`READ ME FIRST.txt` in that folder has the step-by-step setup and troubleshooting.

Useful switches:

```
SmartShelf.exe --check-runtime     OpenVINO / CPU check
SmartShelf.exe --check-sensors     list COM ports, print 40 s of SGP40 readings
SmartShelf.exe --analyze img.png   run detection + LED-spot removal on one image
```

## Building from source

Needs Visual Studio 2026 Build Tools ("Desktop development with C++").

```powershell
.\build.ps1 -FetchDeps        # first time: downloads Qt, OpenCV, OpenVINO into C:\SmartShelfSDK
.\build.ps1                   # rebuild
```

Output goes to `build\Release\` with all the DLLs. Copy the `package\` files next to the exe
(or use `-AppFiles <folder>`). In VS Code, pick the `vs2026` preset, then Ctrl+Shift+B.

## How a scan works

1. The middle camera watches the tray. YOLO has to see an avocado or pear in the center
   zone for 1.5 s.
2. A CLIP-based object check makes sure it's a real avocado / pear (not a hand, phone,
   apple...).
3. The left and right cameras have to see the same fruit too (all-cameras check).
4. Countdown, then all three cameras capture. The fruit is cut out with the YOLO mask and
   small red spots from the SGP40's LED are painted out.
5. The three crops + the SGP40 ethanol reading are uploaded. The server grades them
   (PatchCore + MLR) as Fresh / Ripe / Overripe / Damaged, and the customer screen shows
   the result with a QR code.

Settings are all in `smartshelf_config.json` (each group has a `_help` note).
More detail in [docs/GUIDE.md](docs/GUIDE.md).
