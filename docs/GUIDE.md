# SmartShelf C++ Port: Complete Guide

*Version: SmartShelf 2.0.0 (C++). Ported from `SmartShelf.py` 2.0.0 on 16 Nov 2026; calibration and customer screens added 17 Nov 2026.*

---

## 1. Summary

The SmartShelf kiosk app has been ported from Python to **C++20 with Qt 6**. It is now a single native Windows application that:

- reads three USB cameras (OpenCV),
- runs YOLO segmentation on the CPU with the **OpenVINO C++ runtime** (PyTorch, TorchVision and ultralytics are no longer needed),
- reads the SGP40/MQ sensors from the ESP32 over USB serial (Qt Serial Port),
- saves each capture batch to disk and uploads it to the existing **Modal** backend (Qt Network),
- has two screens, both styled like the SmartShelf website:
  - a **calibration screen** for staff, with live cameras, a system check, thresholds and maintenance buttons;
  - a full-screen **customer mode** that guides the customer one step at a time and ends with a QR code to their result.

The Modal autoencoder/MLR backend stays in Python and needs no changes.

### Current status

| Item | Status |
|---|---|
| Source code | Done. About 2,000 lines in `smartshelf-cpp/src/`. |
| Build system | Done. `CMakeLists.txt` and `build.ps1`. |
| Compiled | Done, 16 Nov 2026. MSVC 14.51 (VS 2026), Qt 6.8.3, OpenCV 4.12.0, OpenVINO 2025.2. No errors or warnings. `--check-runtime` passes (OpenVINO finds CPU and GPU), and `--check-sensors` runs. |
| Tested on the laptop | Done, 17 Nov 2026. The YOLO26m-seg export (`best.xml`) loads, its AVOCADO/PEAR labels match, and the webcam preview runs. All nine customer screens were checked with screenshots, and the QR codes decode to the right `/live` pages. |
| Tested on the mini PC | **Not yet.** A real fruit scan through customer mode, the three cameras, the SGP40 and an upload need the station hardware. |
| Code review | Done. An independent read-through found no compile errors. Its runtime fixes are applied: GET connect timeout, shutdown with threads still running, a hung serial port, DTR/RTS on open, camera read exceptions, redirects on `/info`. |

---

## 2. Project layout

```
smartshelf-cpp/
├── CMakeLists.txt        build definition (Qt6, OpenCV, OpenVINO)
├── CMakePresets.json     SDK paths, used by VS Code and the CMake command line
├── build.ps1             downloads SDKs (optional) and builds
├── README.md             short readme
├── SMARTSHELF_CPP_GUIDE.md   this guide
├── .vscode/              build tasks, F5 debugging, recommended extensions
├── assets/               logo and website QR codes, compiled into the exe (assets.qrc)
├── docs/                 screenshots for this guide
└── src/
    ├── main.cpp          startup, single-instance lock, fatal-error dialog, --check modes, shutdown
    ├── common.h/.cpp     config loading, logging, error log, atomic JSON, publish token
    ├── camera.h/.cpp     one capture thread per camera
    ├── gas_monitor.h/.cpp  SGP40 / MQ serial reader, auto-detect, sensor states
    ├── detector.h/.cpp   OpenVINO YOLO-seg inference, NMS, masks, select_fruit, soft_crop
    ├── http.h/.cpp       blocking HTTP with connect/read timeouts
    ├── upload_worker.h/.cpp  on-disk upload queue to Modal, retries, backoff
    ├── scanner.h/.cpp    presence gate, automatic/manual capture, batch saving
    ├── main_window.h/.cpp  calibration screen; switches to and from customer mode
    ├── customer_view.h/.cpp  customer mode: the step-by-step screens
    └── theme.h           website colours and fonts
```

---

## 3. Building

### Prerequisites

- Windows 10/11 x64.
- **Visual Studio 2026 Build Tools** with "Desktop development with C++". These are already on the development PC, and include MSVC 14.51, CMake and Ninja.
- Python, only so that `build.ps1 -FetchDeps` can install `aqtinstall` to download Qt.

### SDKs (downloaded by `-FetchDeps`, about 750 MB, into `C:\SmartShelfSDK`, a short path because the archives exceed Windows' 260-character path limit)

| SDK | Version | Source |
|---|---|---|
| Qt (msvc2022_64 + qtserialport) | 6.8.3 | Official Qt mirrors via `aqtinstall` |
| OpenCV | 4.12.0 | github.com/opencv/opencv releases |
| OpenVINO runtime | 2025.2 | storage.openvinotoolkit.org |

### Commands (PowerShell, inside `smartshelf-cpp`)

```powershell
# First time: download SDKs and build
.\build.ps1 -FetchDeps

# Rebuild later
.\build.ps1

# Use SDKs you already have
.\build.ps1 -QtDir C:\Qt\6.8.3\msvc2022_64 -OpenCVDir C:\opencv -OpenVINODir C:\openvino

# Also copy the model, config and token beside the exe
.\build.ps1 -AppFiles C:\path\to\current\SmartShelf
```

If PowerShell blocks the script, run:
`powershell -ExecutionPolicy Bypass -File .\build.ps1 -FetchDeps`

**Output:** `build\Release\SmartShelf.exe`, with every Qt, OpenCV and OpenVINO DLL copied beside it. When the build finishes, the script runs `SmartShelf.exe --check-runtime`.

The OpenCV Windows pack predates VS 2026, so `build.ps1` passes `-DOpenCV_RUNTIME=vc16` to use its VS 2019+ binaries, which are ABI-compatible.

If the OpenVINO download link has moved, open the OpenVINO package page, copy the current Windows "Archive" zip link and pass it with `-OpenVINOUrl "<link>"`.

### Building in VS Code

Open the `smartshelf-cpp` folder in VS Code and install the two recommended extensions, **C/C++** and **CMake Tools**. When CMake Tools asks for a preset, choose **vs2026**. After that:

| Action | How |
|---|---|
| Build | **Ctrl+Shift+B** |
| Run | Terminal → Run Task → **SmartShelf: Run** |
| Debug with breakpoints | **F5**. Release builds include a `.pdb`, so breakpoints work. |
| Check OpenVINO / sensors | Run Task → **SmartShelf: Check runtime** or **Check sensors** |
| Clean | Run Task → **SmartShelf: Clean** |
| New PC without SDKs | Run Task → **SmartShelf: Download SDKs + full build (first time)** |

While debugging, the debugger reports every C++ exception at the moment it is thrown, even ones the app catches. For example, "Model folder missing" shows up as `std::runtime_error` in the Debug Console. That is expected.

---

## 4. Deploying to the mini PC

**Easiest: `SmartShelf_MiniPC.zip`.** It holds everything ready to run: the app, the Visual C++ runtime, the YOLO26m model, a Mini PC config (uploads on, cameras named left/middle/right), the publish token, and double-click launchers (`Start SmartShelf.bat`, `Check sensors.bat`, `Check runtime.bat`, and `Enable`/`Disable start on boot.bat`). Unzip it to a short path such as `C:\SmartShelf` and follow `READ ME FIRST.txt`. **It contains the publish token, so share it only with people you trust.**

To assemble it by hand instead, copy the whole `build\Release\` folder. Then put these files **next to `SmartShelf.exe`**. They are the same files the Python app used:

| File / folder | Purpose |
|---|---|
| `smartshelf_best_openvino_model\` | The ultralytics OpenVINO export (`*.xml`, `*.bin`, `metadata.yaml`). Class names come from `metadata.yaml`. |
| `smartshelf_config.json` | Settings (section 5). |
| `smartshelf_publish_token.txt` | First line is the device publish token. You can use the `SMARTSHELF_PUBLISH_TOKEN` environment variable instead. |

The app creates these folders beside the exe:

| Folder / file | Contents |
|---|---|
| `captures\` (or `LOCAL_SAVE_DIRECTORY`) | One folder per batch, plus `capture_log.csv` |
| `logs\smartshelf.log` | Rotating log, 2 MB × 5 files |
| `errors\smartshelf_error.log` | Errors and stall reports |
| `smartshelf.lock` | Stops two copies of the app from running at once |

Batch folders and `metadata.json` use the same format as the Python app. The C++ app uploads batches the Python app left pending, and the other way around.

---

## 5. Configuration (`smartshelf_config.json`)

`smartshelf_settings.py` was not available during the port. If a key is missing from the JSON, the C++ app uses the default below, which was inferred from how the Python code used the key. **Keep every key in the JSON file** so these defaults never apply.

| Key | C++ default if missing | Meaning |
|---|---|---|
| `LOCAL_SAVE_DIRECTORY` | `captures` | Batch folder. Relative paths are resolved beside the exe. `%VAR%`, `$VAR` and `~` are expanded. |
| `CAMERA_INDICES` | `{"front":0,"left":1,"right":2}` | Angle name → camera index. **Order matters**: it sets the display order, and for partial batches the first angle's label wins. |
| `TRIGGER_ANGLE` | first angle | Camera used for automatic presence detection |
| `CAMERA_RESOLUTION` | `[1920, 1080]` | Requested capture size |
| `CAMERA_FPS` | `30` | Requested camera FPS |
| `PREVIEW_FPS` | `15` | UI refresh rate |
| `MASK_BLUR_KERNEL` | `15` | Soft-edge blur. Must be odd; an even value is raised by 1. |
| `PNG_COMPRESSION` | `3` | PNG compression level, 0–9 |
| `TRIGGER_INTERVAL` | `0.5` | Seconds between presence checks |
| `YOLO_CONFIDENCE_THRESHOLD` | `0.5` | Trigger confidence. The UI slider changes it while running. |
| `CROP_CONFIDENCE_THRESHOLD` | `0.25` | Crop/segmentation confidence. The UI slider changes it while running. |
| `PRESENCE_CONFIDENCE` | `0.25` | Lowest score reported as "seen" |
| `CAPTURE_DELAY_SECONDS` | `3` | How long the same label must be stable before automatic capture |
| `STABLE_CHECKS` | `3` | Consecutive matching detections needed |
| `ABSENT_CHECKS` | `3` | Consecutive empty checks before the gate re-arms |
| `MAX_FRAME_AGE` | `1.0` | Seconds before a frame counts as stale |
| `MAX_FRAME_SKEW` | `0.5` | Largest allowed time gap between the three frames |
| `ESP32_SERIAL_PORT` | `COM3` | SGP40 port. The `SMARTSHELF_SGP_PORT` environment variable overrides it. |
| `SGP_AUTO_DETECT` | `true` | Scan USB serial ports for SGP40 telemetry. Disabled when `SMARTSHELF_SGP_PORT` is set. |
| `SGP_MISSING_AS_ZERO` | `true` | When there is no fresh SGP40 reading at scan time, send a gas value of 0 so the scan is still graded and published. `metadata.json` records it as `sensor.sent_as_zero: true`. Set `false` to hold such scans back as `needs_sensor`, which was the Python behaviour. |
| `MQ_SERIAL_PORT` | *(empty)* | MQ sensor port. The `SMARTSHELF_MQ_PORT` environment variable overrides it. |
| `ESP32_BAUDRATE` | `115200` | Serial baud rate |
| `GAS_WINDOW_SECONDS` | `10` | Window for the DELTA peak; also the age at which the sensor is marked STALE |
| `MODAL_WEB_URL` | *(empty)* | Modal backend base URL |
| `ENABLE_UPLOAD` | `true` | Turns uploading on or off |
| `UPLOAD_CONNECT_TIMEOUT` | `10` | Seconds to connect |
| `UPLOAD_READ_TIMEOUT` | `150` | Seconds to wait for a reply. A cold Modal start takes about 70 s. |
| `UPLOAD_MAX_ATTEMPTS` | `6` | Attempts before a batch is marked failed |
| `UPLOAD_RETRY_BASE_SECONDS` | `15` | Backoff base, doubled after each attempt |
| `UPLOAD_RETRY_MAX_SECONDS` | `600` | Longest backoff |
| `MAX_PENDING_BATCHES` | `50` | Captures pause while this many batches are unsent |
| `SHUTDOWN_UPLOAD_WAIT` | `15` | Seconds to wait for an upload in progress when the app closes |
| `START_IN_CUSTOMER_MODE` | `false` | Open straight into customer mode, skipping the calibration screen |
| `RESULT_SHOW_SECONDS` | `45` | How long the QR code stays up before going back to "Place your fruit" |
| `RESULT_WAIT_SECONDS` | `240` | How long "Preparing your result" waits for the upload before showing "We couldn't get your result" |
| `RESULT_PAGE_URL` | `smartshelf-web.vercel.app/live` | Address printed under the QR code. The QR images themselves come from `assets/`, or from a `qr\` folder beside the exe (section 6.3). |

| `CENTER_GATE_ENABLED` | `true` | Center-alignment gate (section 6.9). `false` turns it off. |
| `CENTER_TOLERANCE` | `0.12` | Largest allowed offset of the fruit box's center from the target, as a fraction of the frame width (left/right) and height (up/down) |
| `CENTER_HOLD_SECONDS` | `1.5` | Seconds the fruit must stay inside the zone before the "Hold still" countdown starts |
| `CENTER_TARGET` | `[0.5, 0.5]` | Target point as a fraction of the trigger camera's frame. `[0.5, 0.5]` is the exact center; change it only if that camera isn't aimed at the middle of the tray. |

| `OBJECT_CHECK_ENABLED` | `true` | Object check (section 6.10). `false` scans every YOLO detection, as before. |
| `OBJECT_MIN_SIMILARITY` | `0.84` | How close the cut-out must look to SmartShelf's own photos of that fruit (cosine similarity, 0–1) |
| `OBJECT_UNKNOWN_PROBABILITY` | `0.5` | "Not a fruit" probability that blocks a scan as **Unknown item** |
| `OBJECT_OTHER_FRUIT_PROBABILITY` / `OBJECT_SURE_SIMILARITY` | `0.8` / `0.92` | An object that clearly looks like another fruit (a lime looks a lot like an avocado) is blocked unless it is at least `0.92` close to our photos |
| `OBJECT_RECHECK_SECONDS` | `1` | How often a blocked object is checked again (it may be swapped for a real fruit) |

Fixed constants: fruit labels `pear`, `avocado`; model input 640; crop output 640×640; duplicate-box IoU 0.3; minimum confidence for a second fruit 0.25.

---

## 6. Running

```
SmartShelf.exe                  normal app (opens on the calibration screen)
SmartShelf.exe --check-runtime  checks that the OpenVINO CPU runtime loads, then exits
SmartShelf.exe --check-sensors  lists serial ports and prints 40 s of sensor snapshots
```

The app has two screens. Staff use the **calibration screen** to check the station, then press **Start customer mode** to hand it over to customers.

### 6.1 Calibration screen (staff)

**System check** is a row of tiles along the top. Each one is green (OK), orange (warning) or red (problem):

| Tile | Green when | Orange / red when |
|---|---|---|
| Cameras | every camera in `CAMERA_INDICES` is live | some cameras (orange) or none (red) |
| YOLO model | loaded; shows its classes | — (the app does not start without a model) |
| SGP40 sensor | `READY` | connecting or warming up (orange); searching, stale or disconnected (red) |
| Modal server | the `/info` check succeeded | still checking (grey), uploads turned off (orange), not reachable (red) |
| Publish token | found | missing (red); "not needed" when uploads are off |

Below the tiles are the live camera tiles, the scanner status, the threshold sliders and these buttons:

| Button | Key | Action |
|---|---|---|
| **Start customer mode** | K | Switch to customer mode. If any tile is red, it asks first. |
| Manual capture | C | Capture now (disabled while processing) |
| Review crops / Live view | V | Show each original next to its crop, or the live view |
| Re-arm | A | Re-arm the trigger by hand |
| Find sensor | S | Search the serial ports for the SGP40 again |
| Retry uploads | R | Reset failed/unconfirmed batches to pending |
| Cancel pending | X | Cancel every unsent batch |
| Capture folder | O | Open the latest batch folder |
| Error logs | L | Open the `errors\` folder |
| −5 / +5 | — | Nudge the trigger or crop threshold; the sliders work too |
| Exit app | Q | Close (waits for the current capture to finish) |
| — | F11 | Toggle full screen |

### 6.2 Customer mode

Customer mode is full screen and shows **one instruction at a time**. A tracker along the bottom shows Place → Scan → Remove → Result.

![All customer screens](docs/customer_screens.png)

| Screen | Shown when | Moves on when |
|---|---|---|
| **Place your fruit** | the scanner is armed | a fruit is detected |
| **Move your fruit to the center** | a fruit is on the tray but outside the center zone. The target circle is red and a fruit slides into it. Once the fruit is inside, the screen says **"Good, keep it there"** and a green ring fills for `CENTER_HOLD_SECONDS`. | the fruit stays centered for `CENTER_HOLD_SECONDS` |
| **Hold still** (3-2-1 countdown) | the same fruit is seen steadily, centered | the countdown ends and capture starts |
| **Scanning your fruit** | photos, segmentation and cropping | the batch is saved |
| **You may now remove the fruit** | all three cameras produced a crop | after 2.5 s, without waiting for the fruit to be lifted |
| **Scan this QR code to view your result** | straight after the step above. A pill under the text says "Preparing your result..." until the scan is published. | the result is published (next row) |
| **Your … result** (final screen) | the scan is published. The QR code (captioned "Scan to see the full details on the SmartShelf website") sits beside the result: the category pill (Fresh / Ripe / Overripe / Damaged, as the server names it; a Damaged fruit reads "Damaged: consume right away" when `mlr.damage.consumable` is true, otherwise "Not good for consumption"; older "Spoiled" replies are shown as not consumable), the **estimated shelf life** in whole days, and the **Fruit Prescription** (headline, detail and storage tip, the same wording as the website's `prescriptionFor`). All of it is read from the server's reply saved in the batch's `metadata.json` (`upload.response.mlr`). In test mode (uploads off) there is no result, so the plain QR screen stays. | `RESULT_SHOW_SECONDS` after the result is ready, or as soon as the next fruit is placed |

The website's `/live` page updates by itself within a second of publishing, so a customer who scans the code early sees their result appear on their phone.

Problem screens:

| Screen | Shown when |
|---|---|
| **Let's try that again** | two fruits on the tray, the fruit wasn't seen clearly, or not every camera got a crop. The scanner **scans again by itself** while the fruit stays on the tray, up to 3 times in a row. After that it asks the customer to remove the fruit and place it again. |
| **We couldn't get your result** | the upload failed, there was no fresh SGP40 reading (`needs_sensor`), or it took longer than `RESULT_WAIT_SECONDS`. The scan is still saved. |
| **Scanner is getting ready** | no camera, the upload backlog is full (`PAUSED`), or the scanner hit an error |

**Leaving customer mode:** tap **Calibration** (top right). **Refresh** next to it is a hard refresh: the app closes, starts again (`--restarted --customer-mode`) and is back in customer mode in about 10 seconds, with cameras, sensor and model reopened. You can also press and hold the SmartShelf logo (top left) for 3 seconds; a ring fills up while you hold it. On a keyboard, Esc does the same. Customers cannot reach any staff key.

**Preview without a fruit:** set the environment variable `SMARTSHELF_DEMO_STEPS=1` before starting the app, then start customer mode. It cycles through every screen, 4 s each, which is useful for checking the design or taking screenshots.

#### Choosing the fruit and cutting it out

Every camera picks the **main fruit**, meaning the one that is large (close to the camera) and near the centre of its view, where the tray is. Other fruit in view, such as fruit on a shelf behind or beside the tray, is ignored and counted in `metadata.json` as `other_fruits_ignored`. A scan is no longer rejected as "Multiple fruits detected".

The cut-out is cleaned before it is sent:
1. Every other fruit's mask is removed from it, with a small margin.
2. Only the largest connected region is kept, which drops stray specks.
3. Small holes inside the fruit, such as glare, are filled.

To check this on a saved photo, run `SmartShelf.exe --analyze <image>`. It prints every fruit found and the one it picks, and saves `<image>_CROPPED.png` beside the photo.

#### Why scans need all three cameras

Only a scan with a crop from **left, middle and right** plus a fresh SGP40 reading goes to `/predict_angles`, which grades it and publishes it to the website. A scan where a camera failed goes to `/predict` as a visual preview. That is never published, so customer mode treats it as a retry instead of showing a QR code.

To make full scans more likely, the scanner does two things. It waits up to 1 s for every camera to deliver a fresh frame. If a camera's crop fails, it tries two more fresh frames from that camera, and the last try accepts a confidence down to 15%. Each angle's `attempts` and `confidence_threshold_used` are saved in `metadata.json`.

### 6.3 QR codes

The QR codes are the ones the website generates (`npm run qr` in SmartShelf-Web), compiled into the exe:

| Fruit | QR opens |
|---|---|
| Pear | `https://smartshelf-web.vercel.app/live?fruit=pear` |
| Avocado | `https://smartshelf-web.vercel.app/live?fruit=avocado` |
| Other | `https://smartshelf-web.vercel.app/live` |

The `/live` page shows the **latest published scan** for that fruit. That is why the QR code only appears after this customer's upload is `published`; any earlier and they would see the previous customer's result.

To point the codes at a different site address, run `npm run qr -- https://your-site` in SmartShelf-Web and copy the PNGs into a `qr\` folder beside `SmartShelf.exe`. Files there override the built-in ones. Also update `RESULT_PAGE_URL`.

### 6.4 Small touch screens

The app fits itself to the screen. Below about 1180×720 (for example a 1024×600 or 800×480 touch monitor), the calibration screen switches to a compact layout: smaller fonts and buttons, the eight maintenance buttons in a row under the camera view, and a side panel you can drag with a finger if it doesn't fit. The customer screens scale with the screen size. To preview a size on a bigger PC, set `SMARTSHELF_TEST_SIZE=1024x600` before starting the app.

### 6.5 Look and fonts

The colours, the cream background and the pill and card shapes come from the website's Tailwind theme (`src/theme.h`). The website's fonts are Playfair Display (headings) and DM Sans (text). If they are installed in Windows, the app uses them; otherwise it uses Georgia and Segoe UI. The logo is white line art, so the app shows it on a dark-green badge.

### 6.6 Capture states (calibration screen)

`WAITING_FOR_CAMERA` → `ARMED` → `OFF CENTER` / `NOT ALL CAMERAS` / `CENTERED · hold still Ns` → `STABILIZING: capture in Ns` → `VERIFYING` → `CAPTURING` → `PROCESSING` → `WAITING_FOR_REMOVAL`. The UI also shows `PAUSED` (upload backlog full) and `ERROR` (shown for 5 s after a failure).

### 6.7 Sensor states

`CONNECTING` → `CONNECTED` → `WARMING_UP` → `READY`. A sensor can also be `STALE` (no DELTA within the window), `DISCONNECTED` or `ERROR`. Until auto-detect finds the SGP40, its state shows as `SEARCHING`.

### 6.8 Upload states (stored in each batch's `metadata.json`)

| State | Meaning |
|---|---|
| `pending` | Saved, not sent yet |
| `uploading` | In progress. After a crash it becomes `unconfirmed`. |
| `unconfirmed` | Sent, but no reply arrived. It is resent with the same `batch_id`, which the server de-duplicates. |
| `retry_wait` | Temporary failure. It is retried with backoff. |
| `published` | Graded and live on the website |
| `preview_done` | Visual scores only, because fewer than three cameras worked |
| `failed` | Permanent error or out of attempts. Press **R** to retry. |
| `cancelled` | Cancelled with **X** |
| `needs_sensor` | There was no fresh SGP40 reading at capture, so it is never sent. Recapture. |
| `disabled` | Uploads are turned off in the config |

---

### 6.9 Center-alignment gate

A quality filter on the trigger camera (`TRIGGER_ANGLE`, normally `middle`), so every fruit is scanned from the same spot.

1. **Coordinate check.** On every trigger check, the center of YOLO's fruit box is compared with the target point (`CENTER_TARGET`, by default the exact center of the frame). The offset is measured as a fraction of the frame: `dx` of the width, `dy` of the height.
2. **Capture gate.** If `|dx|` or `|dy|` is more than `CENTER_TOLERANCE` (12%), the countdown can't start and nothing is captured, graded or uploaded. The fruit must stay inside the zone for `CENTER_HOLD_SECONDS` (1.5 s) before the usual "Hold still" countdown begins. Leaving the zone at any time resets the hold and the countdown.
3. **Second check on the captured frame.** The trigger camera's box is checked again after capture. This catches a fruit moved during the countdown, and manual captures. An off-center batch is marked `rejected` (`"Fruit is off-center ..."`). It stays on the PC and is never graded or uploaded. `metadata.json` records `center_gate` (settings) and `angles.<trigger>.center_offset` (`dx`, `dy`, `inside`) for every batch.
4. **Feedback.**
   - *Calibration screen:* the trigger camera's tile shows the zone as a dashed box with a cross at the target. The fruit box is **red** when outside the zone ("Move the fruit to the center (x +15%, y −3%)"), **amber** while it is being held ("Centered: hold still 0.8s"), and **green** when capture is allowed. The state line shows `OFF CENTER` or `CENTERED`.
   - *Customer mode:* "Move your fruit to the center", then "Good, keep it there" (section 6.2).

Tuning: if a fruit placed on the tray's center mark is reported off-center, the camera isn't aimed at the mark. Read `dx`/`dy` from the calibration screen and set `CENTER_TARGET` to `[0.5 + dx, 0.5 + dy]`, or re-aim the camera. Set `CENTER_GATE_ENABLED` to `false` to switch the gate off.

### 6.10 Object check (only real avocados and pears)

The YOLO model has only two classes, so **anything** on the tray comes out as "pear" or "avocado": a hand, a face, a webcam, an apple. The object check is a second opinion on YOLO's cut-out, run before the countdown and again on the captured frame:

| Verdict | When | Customer screen | Calibration tile |
|---|---|---|---|
| **Recognized** | the cut-out is at least `OBJECT_MIN_SIMILARITY` (0.84) similar to SmartShelf's own photos of that fruit | normal flow | normal box |
| **Unknown item** | CLIP says "not a fruit" (person, hand, leg, phone, webcam, bottle, ...) with ≥ 50% | "Unknown item – This doesn't look like a fruit. SmartShelf scans avocados and pears only." | red box, "Unknown item: looks like a person" |
| **Not supported yet** | it looks like another fruit (apple, orange, mango, lemon/lime, banana, kiwi, ...) | "This fruit isn't supported yet – It looks like an apple. SmartShelf scans avocados and pears only for now. More fruits are still being added to our dataset." | red box, "Not supported yet: apple" |
| **Not recognized** | neither: it doesn't look like our fruit, but not clearly like anything else (dim light, a hand over it) | "We can't recognize this fruit" | red box |

Nothing is captured, graded or uploaded unless the verdict is *Recognized*. A blocked object is checked again every `OBJECT_RECHECK_SECONDS`. Every batch records the settings (`object_check`) and the trigger camera's verdict (`angles.<trigger>.object_check`: verdict, closest class, similarity, probabilities) in `metadata.json`.

How it works: CLIP ViT-B/32 (OpenAI, zero-shot, image encoder on OpenVINO CPU) turns the cut-out into a 512-number description. (1) It is compared with text descriptions of 36 classes (pear incl. Asian/Century pear, avocado, 20 other fruits, 14 kinds of non-fruit). (2) It is compared with `bank.bin`, the descriptions of 1,639 of SmartShelf's own photos (869 pear, 770 avocado: the PatchCore datasets plus the 19 vendor-test fruits, Mini PC rig shots included). Files: `smartshelf_object_check\clip_vision.xml/.bin` (176 MB), `classes.json`, `bank.bin`. Rebuild them with `tools\object_checkuild_object_check.py` then `make_bank.py`.

Measured (laptop, 2 Dec 2026): all 57 vendor-test photos (27 pear, 30 avocado; each fruit left out of the bank while it was tested) scored 0.864–0.991, so all would be recognized; apple 0.80, orange 0.80, orange slice 0.82, kiwi 0.84 and lime (0.86, but 93% "other fruit") were all blocked as *not supported*; 7 webcam shots of a person were all *unknown item*. Not yet tested on the Mini PC: if real fruit is refused there, add a few of its cut-outs to the bank (`make_bank.py --extra`) or lower `OBJECT_MIN_SIMILARITY` slightly.

### 6.11 All-cameras check

The trigger camera alone used to decide when to scan, so a fruit at the edge of the tray (or a hand in front of a side camera) could still start a scan with a bad side view. Now, once the trigger camera sees a recognized, centered fruit, YOLO (boxes only, no masks) also runs on every other camera at `ALL_CAMERAS_CONFIDENCE` (0.25):

- every camera must see a fruit, and
- more than half of the cameras must give the same label as the trigger camera.

If not, the center hold restarts, the state is `NOT ALL CAMERAS · fruit not seen by the left camera` (or `cameras disagree on the fruit (...)`), and customer mode shows "Keep your fruit in the middle – Not every camera can see it yet." Each calibration tile shows what its camera sees: a green box with the label and confidence, or a red banner ("No fruit seen by this camera", "Sees PEAR, not AVOCADO").

At capture time the object check also runs on every camera's cut-out, not just the trigger's. The scan is refused if any camera reports *Unknown item*, or if all the side cameras say *another fruit*. A side camera that only says *not recognized* (a partial or dim view) is allowed. Settings are saved in `metadata.json` as `all_cameras_check`; turn the feature off with `ALL_CAMERAS_CHECK: false`. A one-camera setup (the laptop) skips it.

#### Center alignment on every camera

With `CENTER_ALL_CAMERAS` (on by default), the all-cameras check also checks *where* each side camera sees the fruit. Every side tile on the calibration screen always shows its own target zone: a dashed box with a crosshair at `CENTER_TARGETS.<angle>` (default the middle of that camera's picture), with a half-size of `CENTER_SIDE_TOLERANCE` (0.15). If a side camera sees the fruit outside its zone, the state is `OFF CENTER · fruit off-center in the left camera (x +22%, y -4%)`, the tile turns red ("Off-center here"), the hold restarts, and the customer sees "Move your fruit to the center". A capture where a side camera's cut-out is off-center is refused too (`angles.<angle>.center_offset` is saved for every camera).

Side cameras look at the tray at an angle, so the tray's center is usually not the middle of their picture. To set them, put a fruit on the tray's center mark, read the offset on each side tile, and add it to that camera's target point. For example, "x +20%, y -5%" on the left tile means `"left": [0.70, 0.45]`.

### 6.12 Red LED removal

The SGP40 board's red LED can light up a spot on the fruit, which PatchCore may score as a blemish. Before the cut-out is saved, `paintOutLedSpots` (in `detector.cpp`) looks inside the fruit's box for LED-like spots:

- bright, saturated red (HSV hue 0–10 or 170–180, S ≥ 110, V ≥ 170), plus the white-hot center next to it;
- each spot must have at least 5 pixels of pure, very bright red (hue 0–6 / 172–180, S ≥ 150, V ≥ 235), which reddish avocado skin and orange pear glare don't have;
- size between 12 pixels and `LED_MAX_SPOT_SHARE` (2%) of the fruit's area.

Matching spots are widened by a few pixels and filled in from the surrounding skin (`cv::inpaint`, Telea). The count is saved per angle as `led_pixels_removed`, and `SmartShelf.exe --analyze <image>` prints it. Tested on 42 For Testing frames: a fake LED drawn on each was removed in all 42; on the untouched frames only one was changed, and that one had the real LED under the fruit. Taping over the LED is still the most reliable fix.

### 6.13 Gas spike protection

DELTA readings of 1,000–2,300+ ticks show up now and then (2,339 on 2 Dec). A fruit gives about 150–650, so these come from the air right at the sensor: hand sanitizer or lotion on the customer's hand, breath, cleaning spray. The app used to send the highest DELTA of the last `GAS_WINDOW_SECONDS`, which is exactly when the hand placed the fruit, and any value of 150 or more grades the fruit as Damaged (not consumable).

Now:

1. **Rolling median** of `GAS_SPIKE_FILTER_SAMPLES` (3) readings: a spike of 1–2 s is dropped.
2. **Disturbed air**: a smoothed DELTA above `GAS_MAX_TICKS` (800). The capture (photos already taken) waits up to `GAS_SETTLE_SECONDS` (6) for 3 clean readings, then uses the lowest of the latest readings, since the fading tail of a sanitizer puff can stay above 150 for a while.
3. **Server safety net**: `serve.py` ignores any reading above 800 ticks (`ETHANOL_MAX_TICKS`), grades the fruit on the photos only, and saves `ethanol_ignored: {ticks, limit, reason}` with the scan.

`metadata.json` → `sensor` records `delta_raw_peak`, `delta_samples`, `air_disturbed`, `air_settled` and `air_wait_s`. A spike below 800 that lasts several seconds still counts. Keeping hands, sanitizer and spray away from the sensor, or mounting the sensor where hands don't reach, is the real fix.

## 7. How the Python code maps to C++

| Python | C++ |
|---|---|
| `ultralytics.YOLO(...).predict` | `Detector::predict`. It letterboxes to 640 (gray 114), runs OpenVINO, applies class-aware NMS (IoU 0.7, max 20 detections) and builds masks at full frame resolution (`retina_masks=True`). |
| `select_fruit`, `soft_crop`, `box_iou` | `selectFruit`, `softCrop`, `boxIou`. Same logic and thresholds. |
| `Camera` (thread) | `Camera` (`std::thread`) |
| `GasMonitor` + pyserial | `GasMonitor` + `QSerialPort` |
| `UploadWorker` + requests | `UploadWorker` + `QNetworkAccessManager` |
| `Scanner`, `PresenceGate`, `majority_label` | `Scanner`, `PresenceGate`, `majorityLabel` |
| OpenCV window + trackbars + painted buttons | `MainWindow` (calibration screen) and `CustomerView` (customer mode), in Qt Widgets |
| `logging` RotatingFileHandler | Background-thread rotating log |
| `msvcrt` lock file | `QLockFile` |
| `sys.excepthook` dialog | `std::set_terminate` + `SetUnhandledExceptionFilter` → error log + message box |

### Server API (unchanged)

- `GET {MODAL_WEB_URL}/info` is the startup check.
- `POST /predict_angles` sends a full three-angle batch. Query: `fruit, gas_ticks, publish=true, include_images=false, batch_id, captured_at`. Headers: `X-Fruit-Type, X-Gas-Ticks, X-SmartShelf-Batch-Id, X-SmartShelf-Publish-Token`. Multipart field name = angle; file name = `<label>_<angle>.png`.
- `POST /predict` sends one angle for a visual preview, with `publish=false`.

---

## 8. Known differences from the Python app

1. **Stall diagnostics.** A stall report logs the stage and age, but there is no Python stack trace.
2. **Timestamps.** `captured_at_iso` has millisecond precision, not microsecond. Batch IDs still use microseconds.
3. **Runtime check.** `--check-runtime` no longer tests TorchVision NMS, because NMS is built into the C++ code. It checks OpenVINO CPU discovery and a built-in IoU self-test instead.
4. **Read timeout.** The upload read timeout measures inactivity: the timer restarts whenever data arrives, which is close to how `requests` behaves.
5. **Serial line states.** DTR and RTS are turned on after opening the port, the same as pyserial. If the ESP32 resets every time it is opened, comment those two lines out in `gas_monitor.cpp`.
6. **UI.** The canvas the Python app painted with OpenCV is replaced by a calibration screen with real Qt buttons and sliders, plus a new customer mode. The keyboard shortcuts are the same, and K starts customer mode.

---

## 9. Checklist for the first run on the mini PC

1. Run `.\build.ps1 -FetchDeps`. It must end with `PASS: OpenVINO CPU discovery...`.
2. Copy the model folder, config and token beside the exe.
3. Run `SmartShelf.exe --check-sensors`. The SGP40 should be found and show `READY` with DELTA values.
4. Start the app. Confirm that all three cameras show and that `CAMERA_INDICES` still points each angle at the right camera.
5. **Detection check:** capture the same fruit with the Python and C++ apps. Compare the confidences in `metadata.json` and the `*_CROPPED.png` images. They should be nearly identical.
6. Confirm that a full batch reaches `published` and appears on the website.
7. Close the app during an upload, restart it, and confirm the batch is resent with no duplicate.
8. **Calibration screen:** every system-check tile should be green before you hand over to customers.
9. **Customer mode, end to end:** press **Start customer mode** and place a pear. Check that the screens go Place → Hold still → Scanning → Remove, that lifting the fruit shows "Preparing your result", and that the QR code then opens a page showing *this* scan.
10. **Center gate:** place a fruit at the edge of the tray. The calibration tile should show a red box, and no capture should happen. Slide it to the center: the box turns amber, then green, and the countdown starts. In customer mode, the same test shows "Move your fruit to the center".
11. **Object check:** put a hand, a phone or an apple on the tray. Nothing should be captured; customer mode shows "Unknown item" or "This fruit isn't supported yet". A real avocado and a real pear must both scan normally.
12. Put two fruits on the tray and confirm "Let's try that again" appears. Then hold the logo for 3 seconds to get back to calibration.

---

## 10. Troubleshooting

| Symptom | Fix |
|---|---|
| `Model folder missing` | Put `smartshelf_best_openvino_model\` beside the exe |
| `FRUIT_LABELS does not match the model class names` | `metadata.yaml` is missing, or the model doesn't contain `pear`/`avocado` |
| `Model input must be float32` | Export the model again without `half=True` |
| A DLL is missing at startup | Rebuild with `build.ps1`, which copies the Qt, OpenCV, OpenVINO and TBB DLLs |
| `SmartShelf is already running` | Close the other window. A leftover `smartshelf.lock` is cleaned up automatically. |
| Sensor stays `DISCONNECTED` | Close the Arduino serial monitor or any other app using the COM port |
| Uploads stay `failed` with a token error | Fix `smartshelf_publish_token.txt`, then press **R** |
| Captures `PAUSED` | Uploads are backed up. Check the internet connection and the Modal URL. |
| Website doesn't update, but Modal logs show `POST /predict` | Those are visual previews: a camera didn't get a crop. Use **Review crops** to see which angle failed and why, check that camera's view and lighting, or lower the crop threshold a little. Full scans show up as `POST /predict_angles`. |
| Customer mode stuck on "Scanner is getting ready" | That screen now appears only when no camera is working, the upload backlog is full (`PAUSED`), or the scanner has stopped. Check the Cameras tile and the upload line on the calibration screen. |
| "Let's try that again" keeps showing | Open the latest batch's `metadata.json` (Capture folder button). Under `angles`, each failed camera has an `error`. Usually it is "No fruit mask detected" (fruit out of that camera's view, or poor light) or "Multiple fruits detected". |
| QR screen stays on "Preparing your result..." | The upload hasn't reached `published`. Go back to calibration (hold the logo) and check the Modal server and Publish token tiles and the upload line. After `RESULT_WAIT_SECONDS` it shows "We couldn't get your result". |
| QR code opens an older result | The `/live` page shows the latest *published* scan. Check that the batch's upload state is `published` and that the site is the one in `RESULT_PAGE_URL`. |
| Customer mode shows "Scanner is getting ready" | A camera is missing, uploads are backed up, or the scanner hit an error. Check the calibration screen. |
| Stuck on "Move your fruit to the center" / `OFF CENTER` with the fruit on the mark | The trigger camera isn't aimed at the tray's center mark. Read the x/y offset on the calibration tile and set `CENTER_TARGET` (section 6.9), widen `CENTER_TOLERANCE` a little, or re-aim the camera. |
| Can't leave customer mode | Tap **Calibration** (top right), hold the logo for 3 full seconds, or press Esc on a keyboard. |
| Customer screen stuck on "Let's try that again" with an empty tray | Fixed on 18 Nov 2026: the tray now counts as empty unless a fruit is seen at the trigger confidence. If a screen still seems stuck, tap **Refresh**. |
