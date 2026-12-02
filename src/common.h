// shared stuff: clocks, events, config, logging, json files
#pragma once

#include <QDir>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <array>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace smartshelf {

inline const QString kAppVersion = QStringLiteral("SmartShelf 2.0.0 (C++)");

// monotonic / wall clock seconds (time.monotonic / time.time in the python version)
double monotonic();
double wallTime();

// same idea as python threading.Event
class Event {
public:
    void set();
    void clear();
    bool isSet() const;
    // true if it got set before the timeout
    bool wait(double seconds);

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool flag_ = false;
};

// folder the exe is in (BASE_DIR in the python app)
QDir baseDir();

struct Config {
    QString configPath;
    QString localSaveDirectory;                          // absolute
    std::vector<std::pair<QString, int>> cameraIndices;  // angle -> device index, keeps file order
    QString triggerAngle;
    int cameraWidth = 1920;
    int cameraHeight = 1080;
    double cameraFps = 30;
    double previewFps = 15;
    int maskBlurKernel = 15;
    int pngCompression = 3;
    double triggerInterval = 0.5;
    std::atomic<double> yoloConfidenceThreshold{0.5};  // the UI slider changes this live
    std::atomic<double> cropConfidenceThreshold{0.25};
    double presenceConfidence = 0.25;
    double captureDelaySeconds = 3.0;
    int stableChecks = 3;
    int absentChecks = 3;
    double maxFrameAge = 1.0;
    double maxFrameSkew = 0.5;
    QString esp32SerialPort;
    bool sgpAutoDetect = true;
    bool sgpMissingAsZero = true;  // send DELTA 0 if the SGP40 has no fresh reading
    QString mqSerialPort;
    int esp32Baudrate = 115200;
    double gasWindowSeconds = 10.0;
    int gasSpikeSamples = 3;        // rolling median width over DELTA samples (1 = off)
    double gasMaxTicks = 800.0;     // above this the air is disturbed (hands, sanitizer), not the fruit
    double gasSettleSeconds = 6.0;  // how long a capture waits for disturbed air to clear
    QString modalWebUrl;
    bool enableUpload = true;

    // optional V2 settings
    double uploadConnectTimeout = 10;
    double uploadReadTimeout = 150;
    int uploadMaxAttempts = 6;
    double uploadRetryBaseSeconds = 15;
    double uploadRetryMaxSeconds = 600;
    int maxPendingBatches = 50;
    double shutdownUploadWait = 15;

    // customer mode
    QString resultPageUrl;           // shown under the QR code
    double resultShowSeconds = 45;   // seconds the QR stays up
    double resultWaitSeconds = 240;  // stop waiting for the upload after this
    bool startInCustomerMode = false;
    double removeScreenSeconds = 2.5;        // "you may now remove the fruit" screen, before the QR
    double retryScreenSeconds = 3.5;         // min time on the "try again" screen
    double resultFailedShowSeconds = 20;     // "couldn't get your result" screen
    double holdToExitSeconds = 3.0;          // hold the logo this long to exit customer mode
    bool showRefreshButton = true;
    bool showCalibrationButton = true;

    // detection
    int maxAutomaticRetries = 3;             // rescans while the fruit stays on the tray
    int cameraAttempts = 3;                  // frames per camera before that angle fails
    double lastAttemptConfidence = 0.15;     // lower crop confidence for the last try
    double secondFruitMinConfidence = 0.25;  // second fruit only counts above this
    double duplicateIou = 0.3;               // overlap above this = same fruit

    // center gate (trigger camera): nothing gets captured/graded/uploaded
    // until the fruit is in the target zone
    bool centerGateEnabled = true;
    double centerTolerance = 0.12;   // max offset of box centre from target, fraction of frame w/h
    double centerHoldSeconds = 1.5;  // time inside the zone before the countdown starts
    double centerTargetX = 0.5;      // target as a fraction of the frame, 0.5/0.5 = centre
    double centerTargetY = 0.5;
    // The other cameras must see the fruit inside their own target zone too.
    bool centerAllCameras = true;
    double centerSideTolerance = 0.15;                        // zone half-size for the other cameras
    std::map<QString, std::array<double, 2>> centerTargets;  // other cameras' target points (default 0.5, 0.5)
    std::array<double, 2> centerTargetFor(const QString& angle) const {
        if (angle.isEmpty() || angle == triggerAngle) return {centerTargetX, centerTargetY};
        const auto it = centerTargets.find(angle);
        return it != centerTargets.end() ? it->second : std::array<double, 2>{0.5, 0.5};
    }
    double centerToleranceFor(const QString& angle) const {
        return angle.isEmpty() || angle == triggerAngle ? centerTolerance : centerSideTolerance;
    }

    // object check: only real pears/avocados get scanned. other fruit -> "not supported yet",
    // anything else -> "unknown item"
    bool objectCheckEnabled = true;
    double objectMinSimilarity = 0.84;       // cosine sim to our own pear/avocado photos
    double objectUnknownProbability = 0.5;   // "not a fruit" prob that blocks a scan
    double objectOtherFruitProbability = 0.8;  // "clearly another fruit" (e.g. lime) blocks too...
    double objectSureSimilarity = 0.92;        // ...unless it's at least this close to our photos
    double objectRecheckSeconds = 1.0;       // how often to re-check a blocked object

    // all-cameras check: yolo runs on every camera before the countdown and they all
    // have to see the same fruit (catches hands, second objects, fruit only one cam sees)
    bool allCamerasCheck = true;
    double allCamerasConfidence = 0.25;  // yolo confidence the other cameras need

    // small bright red spots (power LED on the SGP40/ESP32 board + its glow on the fruit)
    // get painted out of the crops before grading
    bool removeLedSpots = true;
    double ledMaxSpotShare = 0.02;  // red spot bigger than this share of the fruit isn't the LED, leave it
};

// loaded once at startup, throws on a bad file
void loadConfig();
Config& config();

inline const QStringList kFruitLabels = {QStringLiteral("pear"), QStringLiteral("avocado")};
constexpr int kModelImageSize = 640;     // must match the model input size
constexpr int kProcessedImageSize = 640; // backend wants 640x640 crops

// logs/smartshelf.log, rotates at 2 MB x 5, written from a background thread
void setupLogging();
void shutdownLogging();
// console + log file. don't log credentials or image data
void terminalStatus(const QString& component, const QString& message);
// appends to errors/smartshelf_error.log next to the exe and returns the path.
// throws if the folder isn't writable
QString writeErrorLog(const QString& details);
// same but never throws (for retry loops)
void tryWriteErrorLog(const QString& details);

// temp file + rename so a crash / full disk can't leave half a metadata.json
void writeJsonAtomic(const QString& path, const QJsonObject& data);
// throws if missing or invalid
QJsonObject readJson(const QString& path);

// python-style number formatting
QString percent(double fraction);  // 0.5 -> "50%"
QString fixed(double value, int decimals);

// token from SMARTSHELF_PUBLISH_TOKEN, else first line of smartshelf_publish_token.txt
// next to the exe. returns (token, where it came from)
std::pair<QString, QString> publishToken();
QString publishTokenFile();

}  // namespace smartshelf
