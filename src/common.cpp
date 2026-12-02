#include "common.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTextStream>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace smartshelf {

double monotonic() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double wallTime() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count();
}

void Event::set() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        flag_ = true;
    }
    cv_.notify_all();
}

void Event::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    flag_ = false;
}

bool Event::isSet() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return flag_;
}

bool Event::wait(double seconds) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, std::chrono::duration<double>(seconds), [this] { return flag_; });
    return flag_;
}

QDir baseDir() {
    return QDir(QCoreApplication::applicationDirPath());
}

static Config g_config;

Config& config() { return g_config; }

static QString expandPath(QString path) {
    // like python expandvars (%VAR%, $VAR, ${VAR}) + expanduser
    const auto env = QProcessEnvironment::systemEnvironment();
    static const QRegularExpression pattern(
        QStringLiteral(R"(%([A-Za-z_][A-Za-z0-9_]*)%|\$\{([A-Za-z_][A-Za-z0-9_]*)\}|\$([A-Za-z_][A-Za-z0-9_]*))"));
    QString out;
    qsizetype last = 0;
    for (auto it = pattern.globalMatch(path); it.hasNext();) {
        const auto m = it.next();
        QString name = m.captured(1);
        if (name.isEmpty()) name = m.captured(2);
        if (name.isEmpty()) name = m.captured(3);
        out += path.mid(last, m.capturedStart() - last);
        out += env.contains(name) ? env.value(name) : m.captured(0);
        last = m.capturedEnd();
    }
    out += path.mid(last);
    if (out == QStringLiteral("~") || out.startsWith(QStringLiteral("~/")) || out.startsWith(QStringLiteral("~\\")))
        out = QDir::homePath() + out.mid(1);
    return out;
}

// QJsonObject sorts keys, but CAMERA_INDICES order matters (first angle wins for partial
// batches, and it's the display order), so get the order from the raw text
static QStringList objectKeyOrder(const QByteArray& raw, const QString& objectName) {
    QStringList keys;
    const QString text = QString::fromUtf8(raw);
    const qsizetype at = text.indexOf(QLatin1Char('"') + objectName + QLatin1Char('"'));
    if (at < 0) return keys;
    const qsizetype open = text.indexOf(QLatin1Char('{'), at);
    const qsizetype close = text.indexOf(QLatin1Char('}'), open);
    if (open < 0 || close < 0) return keys;
    static const QRegularExpression keyPattern(QStringLiteral(R"re("((?:[^"\\]|\\.)*)"\s*:)re"));
    for (auto it = keyPattern.globalMatch(text.mid(open, close - open)); it.hasNext();)
        keys << it.next().captured(1);
    return keys;
}

void loadConfig() {
    Config& c = g_config;
    c.configPath = baseDir().filePath(QStringLiteral("smartshelf_config.json"));
    QJsonObject json;
    QByteArray raw;
    QFile file(c.configPath);
    if (file.exists()) {
        if (!file.open(QIODevice::ReadOnly))
            throw std::runtime_error(("Cannot read " + c.configPath).toStdString());
        raw = file.readAll();
        QJsonParseError error{};
        const auto doc = QJsonDocument::fromJson(raw, &error);
        if (error.error != QJsonParseError::NoError || !doc.isObject())
            throw std::runtime_error(("Invalid JSON in " + c.configPath + ": " + error.errorString()).toStdString());
        json = doc.object();
    }

    auto num = [&](const char* key, double fallback) {
        const auto v = json.value(QLatin1String(key));
        return v.isDouble() ? v.toDouble() : fallback;
    };
    auto integer = [&](const char* key, int fallback) {
        const auto v = json.value(QLatin1String(key));
        return v.isDouble() ? v.toInt() : fallback;
    };
    auto boolean = [&](const char* key, bool fallback) {
        const auto v = json.value(QLatin1String(key));
        return v.isBool() ? v.toBool() : fallback;
    };
    auto str = [&](const char* key, const QString& fallback) {
        const auto v = json.value(QLatin1String(key));
        if (v.isString()) return v.toString();
        if (v.isDouble()) return QString::number(v.toInt());
        return fallback;
    };

    QString save = expandPath(str("LOCAL_SAVE_DIRECTORY", QStringLiteral("captures")));
    if (QDir::isRelativePath(save)) save = baseDir().filePath(save);
    c.localSaveDirectory = QDir::cleanPath(save);

    c.cameraIndices.clear();
    const auto cams = json.value(QStringLiteral("CAMERA_INDICES")).toObject();
    if (cams.isEmpty()) {
        // modal server only takes these angle names
        c.cameraIndices = {{QStringLiteral("left"), 0}, {QStringLiteral("middle"), 1}, {QStringLiteral("right"), 2}};
    } else {
        QStringList order = objectKeyOrder(raw, QStringLiteral("CAMERA_INDICES"));
        for (const auto& key : cams.keys())
            if (!order.contains(key)) order << key;
        for (const auto& key : order)
            if (cams.contains(key)) c.cameraIndices.emplace_back(key, cams.value(key).toInt());
    }
    QString defaultTrigger = c.cameraIndices.front().first;
    for (const auto& [angle, index] : c.cameraIndices)
        if (angle == QLatin1String("middle")) defaultTrigger = angle;
    c.triggerAngle = str("TRIGGER_ANGLE", defaultTrigger);

    const auto res = json.value(QStringLiteral("CAMERA_RESOLUTION")).toArray();
    if (res.size() == 2) {
        c.cameraWidth = res.at(0).toInt(c.cameraWidth);
        c.cameraHeight = res.at(1).toInt(c.cameraHeight);
    }
    c.cameraFps = num("CAMERA_FPS", c.cameraFps);
    c.previewFps = std::max(1.0, num("PREVIEW_FPS", c.previewFps));
    c.maskBlurKernel = integer("MASK_BLUR_KERNEL", c.maskBlurKernel);
    if (c.maskBlurKernel > 1 && c.maskBlurKernel % 2 == 0) c.maskBlurKernel += 1;  // gaussian needs an odd kernel
    c.pngCompression = integer("PNG_COMPRESSION", c.pngCompression);
    c.triggerInterval = num("TRIGGER_INTERVAL", c.triggerInterval);
    c.yoloConfidenceThreshold = num("YOLO_CONFIDENCE_THRESHOLD", c.yoloConfidenceThreshold);
    c.cropConfidenceThreshold = num("CROP_CONFIDENCE_THRESHOLD", c.cropConfidenceThreshold);
    c.presenceConfidence = num("PRESENCE_CONFIDENCE", c.presenceConfidence);
    c.captureDelaySeconds = num("CAPTURE_DELAY_SECONDS", c.captureDelaySeconds);
    c.stableChecks = integer("STABLE_CHECKS", c.stableChecks);
    c.absentChecks = integer("ABSENT_CHECKS", c.absentChecks);
    c.maxFrameAge = num("MAX_FRAME_AGE", c.maxFrameAge);
    c.maxFrameSkew = num("MAX_FRAME_SKEW", c.maxFrameSkew);

    const auto env = QProcessEnvironment::systemEnvironment();
    const QString sgpEnv = env.value(QStringLiteral("SMARTSHELF_SGP_PORT"));
    const QString mqEnv = env.value(QStringLiteral("SMARTSHELF_MQ_PORT"));
    c.esp32SerialPort = (sgpEnv.isEmpty() ? str("ESP32_SERIAL_PORT", QStringLiteral("COM3")) : sgpEnv).trimmed().toUpper();
    c.sgpAutoDetect = boolean("SGP_AUTO_DETECT", true) && sgpEnv.isEmpty();
    c.sgpMissingAsZero = boolean("SGP_MISSING_AS_ZERO", c.sgpMissingAsZero);
    c.mqSerialPort = (mqEnv.isEmpty() ? str("MQ_SERIAL_PORT", QString()) : mqEnv).trimmed().toUpper();
    c.esp32Baudrate = integer("ESP32_BAUDRATE", c.esp32Baudrate);
    c.gasWindowSeconds = num("GAS_WINDOW_SECONDS", c.gasWindowSeconds);
    c.gasSpikeSamples = std::clamp(integer("GAS_SPIKE_FILTER_SAMPLES", c.gasSpikeSamples), 1, 9);
    c.gasMaxTicks = std::max(0.0, num("GAS_MAX_TICKS", c.gasMaxTicks));
    c.gasSettleSeconds = std::clamp(num("GAS_SETTLE_SECONDS", c.gasSettleSeconds), 0.0, 30.0);
    c.modalWebUrl = str("MODAL_WEB_URL", QString());
    c.enableUpload = boolean("ENABLE_UPLOAD", c.enableUpload);

    c.uploadConnectTimeout = num("UPLOAD_CONNECT_TIMEOUT", c.uploadConnectTimeout);
    c.uploadReadTimeout = num("UPLOAD_READ_TIMEOUT", c.uploadReadTimeout);
    c.uploadMaxAttempts = integer("UPLOAD_MAX_ATTEMPTS", c.uploadMaxAttempts);
    c.uploadRetryBaseSeconds = num("UPLOAD_RETRY_BASE_SECONDS", c.uploadRetryBaseSeconds);
    c.uploadRetryMaxSeconds = num("UPLOAD_RETRY_MAX_SECONDS", c.uploadRetryMaxSeconds);
    c.maxPendingBatches = integer("MAX_PENDING_BATCHES", c.maxPendingBatches);
    c.shutdownUploadWait = num("SHUTDOWN_UPLOAD_WAIT", c.shutdownUploadWait);

    c.resultPageUrl = str("RESULT_PAGE_URL", QStringLiteral("smartshelf-web.vercel.app/live"));
    c.resultShowSeconds = num("RESULT_SHOW_SECONDS", c.resultShowSeconds);
    c.resultWaitSeconds = num("RESULT_WAIT_SECONDS", c.resultWaitSeconds);
    c.startInCustomerMode = boolean("START_IN_CUSTOMER_MODE", c.startInCustomerMode);
    c.removeScreenSeconds = std::max(0.0, num("REMOVE_SCREEN_SECONDS", c.removeScreenSeconds));
    c.retryScreenSeconds = std::max(0.0, num("RETRY_SCREEN_SECONDS", c.retryScreenSeconds));
    c.resultFailedShowSeconds = std::max(1.0, num("RESULT_FAILED_SHOW_SECONDS", c.resultFailedShowSeconds));
    c.holdToExitSeconds = std::max(0.5, num("HOLD_TO_EXIT_SECONDS", c.holdToExitSeconds));
    c.showRefreshButton = boolean("SHOW_REFRESH_BUTTON", c.showRefreshButton);
    c.showCalibrationButton = boolean("SHOW_CALIBRATION_BUTTON", c.showCalibrationButton);

    c.maxAutomaticRetries = std::max(1, integer("MAX_AUTOMATIC_RETRIES", c.maxAutomaticRetries));
    c.cameraAttempts = std::max(1, integer("CAMERA_ATTEMPTS", c.cameraAttempts));
    c.lastAttemptConfidence = std::clamp(num("LAST_ATTEMPT_CONFIDENCE", c.lastAttemptConfidence), 0.01, 1.0);
    c.secondFruitMinConfidence = std::clamp(num("SECOND_FRUIT_MIN_CONFIDENCE", c.secondFruitMinConfidence), 0.0, 1.0);
    c.duplicateIou = std::clamp(num("DUPLICATE_IOU", c.duplicateIou), 0.0, 1.0);

    c.centerGateEnabled = boolean("CENTER_GATE_ENABLED", c.centerGateEnabled);
    c.centerTolerance = std::clamp(num("CENTER_TOLERANCE", c.centerTolerance), 0.01, 0.5);
    c.centerHoldSeconds = std::clamp(num("CENTER_HOLD_SECONDS", c.centerHoldSeconds), 0.0, 10.0);
    c.objectCheckEnabled = boolean("OBJECT_CHECK_ENABLED", c.objectCheckEnabled);
    c.objectMinSimilarity = std::clamp(num("OBJECT_MIN_SIMILARITY", c.objectMinSimilarity), 0.0, 1.0);
    c.objectUnknownProbability = std::clamp(num("OBJECT_UNKNOWN_PROBABILITY", c.objectUnknownProbability), 0.05, 1.0);
    c.objectOtherFruitProbability = std::clamp(num("OBJECT_OTHER_FRUIT_PROBABILITY", c.objectOtherFruitProbability), 0.05, 1.0);
    c.objectSureSimilarity = std::clamp(num("OBJECT_SURE_SIMILARITY", c.objectSureSimilarity), 0.0, 1.0);
    c.objectRecheckSeconds = std::clamp(num("OBJECT_RECHECK_SECONDS", c.objectRecheckSeconds), 0.2, 10.0);
    c.allCamerasCheck = boolean("ALL_CAMERAS_CHECK", c.allCamerasCheck);
    c.allCamerasConfidence = std::clamp(num("ALL_CAMERAS_CONFIDENCE", c.allCamerasConfidence), 0.05, 1.0);
    c.removeLedSpots = boolean("REMOVE_LED_SPOTS", c.removeLedSpots);
    c.ledMaxSpotShare = std::clamp(num("LED_MAX_SPOT_SHARE", c.ledMaxSpotShare), 0.001, 0.2);
    const auto target = json.value(QStringLiteral("CENTER_TARGET")).toArray();
    if (target.size() == 2) {
        c.centerTargetX = std::clamp(target.at(0).toDouble(c.centerTargetX), 0.0, 1.0);
        c.centerTargetY = std::clamp(target.at(1).toDouble(c.centerTargetY), 0.0, 1.0);
    }
    c.centerAllCameras = boolean("CENTER_ALL_CAMERAS", c.centerAllCameras);
    c.centerSideTolerance = std::clamp(num("CENTER_SIDE_TOLERANCE", c.centerSideTolerance), 0.01, 0.5);
    const QJsonObject targets = json.value(QStringLiteral("CENTER_TARGETS")).toObject();
    for (auto it = targets.begin(); it != targets.end(); ++it) {
        const QJsonArray xy = it.value().toArray();
        if (xy.size() == 2)
            c.centerTargets[it.key()] = {std::clamp(xy.at(0).toDouble(0.5), 0.0, 1.0),
                                         std::clamp(xy.at(1).toDouble(0.5), 0.0, 1.0)};
    }
}

namespace {

class RotatingLog {
public:
    ~RotatingLog() { stop(); }

    bool start(const QString& directory) {
        if (!QDir().mkpath(directory)) return false;
        path_ = QDir(directory).filePath(QStringLiteral("smartshelf.log"));
        QFile probe(path_);
        if (!probe.open(QIODevice::Append)) return false;
        probe.close();
        running_ = true;
        thread_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_) return;
            running_ = false;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    void push(QString line) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_) return;
            lines_.push_back(std::move(line));
        }
        cv_.notify_one();
    }

private:
    void rotate() {
        constexpr int backups = 5;
        QFile::remove(path_ + QStringLiteral(".%1").arg(backups));
        for (int i = backups - 1; i >= 1; --i)
            QFile::rename(path_ + QStringLiteral(".%1").arg(i), path_ + QStringLiteral(".%1").arg(i + 1));
        QFile::rename(path_, path_ + QStringLiteral(".1"));
    }

    void loop() {
        for (;;) {
            std::deque<QString> batch;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return !lines_.empty() || !running_; });
                batch.swap(lines_);
                if (batch.empty() && !running_) return;
            }
            QFile file(path_);
            if (file.size() > 2'000'000) rotate();
            if (!file.open(QIODevice::Append | QIODevice::Text)) continue;
            for (const auto& line : batch) file.write(line.toUtf8() + '\n');
        }
    }

    QString path_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<QString> lines_;
    bool running_ = false;
};

RotatingLog g_log;
std::mutex g_consoleMutex;

QString threadName() {
    std::ostringstream id;
    id << std::this_thread::get_id();
    return QString::fromStdString(id.str());
}

}  // namespace

void setupLogging() {
    const QString dir = baseDir().filePath(QStringLiteral("logs"));
    if (!g_log.start(dir)) {
        std::lock_guard<std::mutex> lock(g_consoleMutex);
        std::fprintf(stdout, "WARNING: cannot write logs in %s -- console only\n", qUtf8Printable(dir));
        std::fflush(stdout);
    }
}

void shutdownLogging() { g_log.stop(); }

void terminalStatus(const QString& component, const QString& message) {
    const QDateTime now = QDateTime::currentDateTime();
    {
        std::lock_guard<std::mutex> lock(g_consoleMutex);
        std::fprintf(stdout, "[%s] [%s] %s\n", qUtf8Printable(now.toString(QStringLiteral("HH:mm:ss"))),
                     qUtf8Printable(component), qUtf8Printable(message));
        std::fflush(stdout);
    }
    g_log.push(QStringLiteral("%1 [%2] INFO [%3] %4")
                   .arg(now.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss,zzz")), threadName(), component, message));
}

QString writeErrorLog(const QString& details) {
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    const QString dir = baseDir().filePath(QStringLiteral("errors"));
    if (!QDir().mkpath(dir)) throw std::runtime_error(("Cannot create " + dir).toStdString());
    const QString path = QDir(dir).filePath(QStringLiteral("smartshelf_error.log"));
    QFile file(path);
    if (!file.open(QIODevice::Append | QIODevice::Text))
        throw std::runtime_error(("Cannot write " + path).toStdString());
    QTextStream out(&file);
    out << "\n--- " << QDateTime::currentDateTime().toString(Qt::ISODateWithMs) << " ---\n"
        << "Executable: " << QCoreApplication::applicationFilePath() << '\n'
        << "Version: " << kAppVersion << '\n'
        << details << '\n';
    return path;
}

void tryWriteErrorLog(const QString& details) {
    try {
        writeErrorLog(details);
    } catch (...) {
    }
}

void writeJsonAtomic(const QString& path, const QJsonObject& data) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        throw std::runtime_error(("Cannot write " + path + ": " + file.errorString()).toStdString());
    file.write(QJsonDocument(data).toJson(QJsonDocument::Indented));
    if (!file.commit())
        throw std::runtime_error(("Cannot save " + path + ": " + file.errorString()).toStdString());
}

QJsonObject readJson(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("cannot open " + path.toStdString());
    QJsonParseError error{};
    const auto doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        throw std::runtime_error("invalid JSON in " + path.toStdString());
    return doc.object();
}

QString percent(double fraction) { return QString::number(std::lround(fraction * 100)) + QLatin1Char('%'); }

QString fixed(double value, int decimals) { return QString::number(value, 'f', decimals); }

QString publishTokenFile() { return baseDir().filePath(QStringLiteral("smartshelf_publish_token.txt")); }

std::pair<QString, QString> publishToken() {
    const QString env = qEnvironmentVariable("SMARTSHELF_PUBLISH_TOKEN").trimmed();
    if (!env.isEmpty()) return {env, QStringLiteral("environment variable")};
    QFile file(publishTokenFile());
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString first = QString::fromUtf8(file.readAll()).trimmed().split(QLatin1Char('\n')).value(0).trimmed();
        if (!first.isEmpty()) return {first, QFileInfo(file).fileName()};
    }
    return {QString(), QString()};
}

}  // namespace smartshelf
