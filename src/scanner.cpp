#include "scanner.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QLocale>
#include <QRegularExpression>
#include <QTextStream>
#include <QUuid>

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <exception>
#include <stdexcept>

namespace smartshelf {

namespace {

// disk errors abort the batch (python OSError), per-angle errors don't
struct IoError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void saveImage(const QString& path, const cv::Mat& image) {
    bool ok = false;
    try {
        ok = cv::imwrite(QDir::toNativeSeparators(path).toStdString(), image,
                         {cv::IMWRITE_PNG_COMPRESSION, config().pngCompression});
    } catch (const cv::Exception&) {
        ok = false;
    }
    if (!ok) throw IoError(("Cannot save image: " + path).toStdString());
}

QString pyFloat(double v) {
    QString s = QString::number(v, 'g', QLocale::FloatingPointShortest);
    if (!s.contains(QLatin1Char('.')) && !s.contains(QLatin1Char('e'))) s += QStringLiteral(".0");
    return s;
}

QString newBatchId() {
    using namespace std::chrono;
    const auto now = system_clock::now().time_since_epoch();
    const auto secs = duration_cast<seconds>(now).count();
    const auto micros = duration_cast<microseconds>(now).count() % 1'000'000;
    const QString stamp = QDateTime::fromSecsSinceEpoch(secs).toString(QStringLiteral("yyyyMMdd_HHmmss"));
    const QString uuid = QUuid::createUuid().toString(QUuid::Id128).left(8);
    return QStringLiteral("%1_%2_%3").arg(stamp).arg(micros, 6, 10, QLatin1Char('0')).arg(uuid);
}

void validateTimestamps(const FrameList& frames, double now) {
    const Config& c = config();
    double lo = 1e300, hi = -1e300;
    for (const auto& [angle, snap] : frames) {
        if (snap.timestamp <= 0 || now - snap.timestamp > c.maxFrameAge)
            throw std::invalid_argument("A camera frame is missing or stale");
        lo = std::min(lo, snap.timestamp);
        hi = std::max(hi, snap.timestamp);
    }
    if (hi - lo > c.maxFrameSkew) throw std::invalid_argument("Camera frames are too far apart in time; retry capture");
}

QString capitalize(const QString& s) { return s.isEmpty() ? s : s.left(1).toUpper() + s.mid(1).toLower(); }

}  // namespace

void PresenceGate::resetConfirmation() {
    std::lock_guard<std::mutex> lock(mutex_);
    hits_ = misses_ = 0;
    label_.clear();
    confirmedSince_.reset();
}

std::optional<double> PresenceGate::remaining(double now) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!confirmedSince_) return std::nullopt;
    return std::max(0.0, config().captureDelaySeconds - (now - *confirmedSince_));
}

bool PresenceGate::confirming() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return confirmedSince_.has_value();
}

void PresenceGate::latch() {
    armed_ = false;
    resetConfirmation();
}

void PresenceGate::rearm() {
    armed_ = true;
    resetConfirmation();
}

bool PresenceGate::update(const QString& label, bool confident, double now) {
    const Config& c = config();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_) {
            // tray only counts as occupied when a fruit is seen at trigger confidence. faint
            // detections on an empty tray (shadows, tray texture) used to block re-arming forever and
            // customer mode got stuck on "Let's try that again"
            misses_ = (label.isEmpty() || !confident) ? misses_ + 1 : 0;
            if (misses_ >= c.absentChecks) {
                armed_ = true;
                misses_ = 0;
            }
            return false;
        }
    }
    if (label.isEmpty() || !confident) {
        resetConfirmation();
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (label_ != label) confirmedSince_ = now;
    hits_ = label_ == label ? hits_ + 1 : 1;
    label_ = label;
    const double remaining = std::max(0.0, c.captureDelaySeconds - (now - *confirmedSince_));
    return hits_ >= c.stableChecks && remaining == 0.0;
}

QString majorityLabel(const QStringList& labels) {
    std::map<QString, int> counts;
    QStringList order;  // same tie order as Counter.most_common (first seen)
    for (const QString& l : labels) {
        if (l.isEmpty()) continue;
        if (!counts.count(l)) order << l;
        counts[l] += 1;
    }
    QString best;
    int votes = 0;
    for (const QString& l : order)
        if (counts[l] > votes) {
            best = l;
            votes = counts[l];
        }
    return votes >= 2 ? best : QString();
}

CenterCheck centerOffset(const Box& box, const cv::Size& frameSize, const QString& angle) {
    const Config& c = config();
    CenterCheck check;
    check.valid = frameSize.width > 0 && frameSize.height > 0;
    check.frameSize = frameSize;
    check.box = box;
    check.angle = angle;
    if (!check.valid) return check;
    const auto target = c.centerTargetFor(angle);
    const double tolerance = c.centerToleranceFor(angle);
    const double cx = (box[0] + box[2]) / 2.0, cy = (box[1] + box[3]) / 2.0;
    check.dx = cx / frameSize.width - target[0];
    check.dy = cy / frameSize.height - target[1];
    check.inside = std::abs(check.dx) <= tolerance && std::abs(check.dy) <= tolerance;
    return check;
}

namespace {
QString signedPercent(double v) {
    const int p = static_cast<int>(std::lround(v * 100));
    return (p > 0 ? QStringLiteral("+") : QString()) + QString::number(p) + QLatin1Char('%');
}
}  // namespace

CenterCheck Scanner::centerCheck() const {
    std::lock_guard<std::mutex> lock(mutex_);
    CenterCheck check = center_;
    if (monotonic() - check.at > std::max(2.0, 4 * config().triggerInterval)) check.valid = false;
    return check;
}

void Scanner::clearCenter() {
    centeredSince_.reset();
    centerReported_.clear();
    verdictReported_.clear();
    camerasReported_.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    center_ = CenterCheck{};
    verdict_.reset();
    camerasCheck_ = CamerasCheck{};
}

CamerasCheck Scanner::camerasCheck() const {
    std::lock_guard<std::mutex> lock(mutex_);
    CamerasCheck check = camerasCheck_;
    if (monotonic() - check.at > std::max(2.0, 4 * config().triggerInterval)) check.valid = false;
    return check;
}

CamerasCheck Scanner::checkOtherCameras(const QString& triggerAngle, const QString& label) {
    const Config& c = config();
    CamerasCheck check;
    check.valid = true;
    check.at = monotonic();
    check.label = label;
    QStringList missing, otherFruit, offCenter;
    int agree = 1;  // the trigger camera
    int total = 1;
    for (const auto& [angle, snap] : availableFrames()) {
        if (angle == triggerAngle) continue;
        ++total;
        CameraView view;
        const DetectionResult detected = model_.predict(snap.frame, c.allCamerasConfidence, false);
        view.frameSize = detected.frameSize;
        if (const auto selected = selectFruit(detected, false)) {
            view.seen = true;
            view.label = selected->label;
            view.confidence = selected->confidence;
            view.box = detected.detections[selected->index].box;
            view.center = centerOffset(view.box, view.frameSize, angle);
            view.center.confident = true;
            if (!view.center.inside)
                offCenter << QStringLiteral("%1 camera (x %2, y %3)").arg(angle, signedPercent(view.center.dx),
                                                                          signedPercent(view.center.dy));
            if (selected->label == label) ++agree;
            else otherFruit << QStringLiteral("%1 sees %2").arg(angle, selected->label);
        } else {
            missing << angle;
        }
        check.views[angle] = view;
    }
    // every camera has to see a fruit, and most of them must agree with the trigger
    // camera on which one
    if (!missing.isEmpty())
        check.problem = QStringLiteral("not seen by the %1 camera%2").arg(missing.join(QStringLiteral(" and ")),
                                                                           missing.size() > 1 ? QStringLiteral("s") : QString());
    else if (2 * agree <= total)
        check.problem = QStringLiteral("cameras disagree on the fruit (%1)").arg(otherFruit.join(QStringLiteral(", ")));
    else if (c.centerGateEnabled && c.centerAllCameras && !offCenter.isEmpty()) {
        check.problem = QStringLiteral("off-center in the %1").arg(offCenter.join(QStringLiteral(" and ")));
        check.offCenter = true;
    }
    check.ok = check.problem.isEmpty();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        camerasCheck_ = check;
    }
    if (check.problem != camerasReported_) {
        camerasReported_ = check.problem;
        status(check.ok ? QStringLiteral("All cameras see the fruit") : QStringLiteral("Fruit ") + check.problem);
    }
    return check;
}

bool Scanner::objectCheckActive() const { return objects_ && objects_->available() && config().objectCheckEnabled; }

QString Scanner::objectCheckStatus() const {
    if (!config().objectCheckEnabled) return QStringLiteral("object check off");
    if (!objects_ || !objects_->available())
        return QStringLiteral("object check missing") + (objects_ ? QStringLiteral(" (") + objects_->reason() + QLatin1Char(')') : QString());
    return QStringLiteral("object check on");
}

std::optional<ObjectVerdict> Scanner::objectVerdict() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verdict_ || monotonic() - verdict_->at > std::max(3.0, 4 * config().triggerInterval + config().objectRecheckSeconds))
        return std::nullopt;
    return verdict_;
}

void Scanner::checkObject(const cv::Mat& frame, const DetectionResult& result, int index, const QString& label) {
    ObjectVerdict v;
    try {
        v = objects_->check(softCrop(frame, result, index), label);
    } catch (const std::exception& e) {
        // no usable cut-out (empty mask), treat as not recognized and try again soon
        v.kind = ObjectVerdict::Kind::Unrecognized;
        v.label = label;
        v.at = monotonic();
        v.name = QString::fromUtf8(e.what());
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        verdict_ = v;
    }
    const QString key = v.kindName() + v.name;
    if (key != verdictReported_) {
        verdictReported_ = key;
        status(QStringLiteral("Object check: ") + v.describe());
    }
}

Scanner::Scanner(Detector& model, CameraList& cameras, GasMonitor& gas, UploadWorker& uploads, Event& stop,
                 ObjectCheck* objects)
    : model_(model), cameras_(cameras), gas_(gas), uploads_(uploads), stop_(stop), objects_(objects),
      progressAt_(monotonic()) {
    thread_.reset(QThread::create([this] { run(); }));
    thread_->setObjectName(QStringLiteral("capture-worker"));
}

Scanner::~Scanner() { join(); }

void Scanner::start() { thread_->start(); }
bool Scanner::isRunning() const { return thread_->isRunning(); }
void Scanner::join() {
    if (thread_) thread_->wait();
}

FrameList Scanner::availableFrames(bool copy) const {
    const double maxAge = config().maxFrameAge;
    FrameList frames;
    for (const auto& [angle, camera] : cameras_) frames.emplace_back(angle, camera->snapshot(copy));
    const double now = monotonic();
    FrameList fresh;
    for (auto& [angle, snap] : frames)
        if (!snap.frame.empty() && snap.timestamp > 0 && now - snap.timestamp <= maxAge)
            fresh.emplace_back(angle, std::move(snap));
    return fresh;
}

QString Scanner::captureState() const {
    if (busy_.isSet()) {
        std::lock_guard<std::mutex> lock(mutex_);
        return phase_;
    }
    if (paused_) return QStringLiteral("PAUSED");
    if (monotonic() < errorUntil_) return QStringLiteral("ERROR");
    if (availableFrames().empty()) return QStringLiteral("WAITING_FOR_CAMERA");
    if (!gate_.armed()) return QStringLiteral("WAITING_FOR_REMOVAL");
    if (gate_.confirming()) return QStringLiteral("STABILIZING");
    if (objectCheckActive()) {
        // not our fruit, no countdown / capture
        const CenterCheck center = centerCheck();
        const auto verdict = objectVerdict();
        if (center.valid && center.confident && verdict && !verdict->supported()) {
            switch (verdict->kind) {
                case ObjectVerdict::Kind::UnknownItem: return QStringLiteral("UNKNOWN_ITEM");
                case ObjectVerdict::Kind::OtherFruit: return QStringLiteral("UNSUPPORTED_FRUIT");
                default: return QStringLiteral("UNRECOGNIZED");
            }
        }
    }
    if (config().allCamerasCheck) {
        // centred, but not every camera sees it (or they disagree)
        const CenterCheck center = centerCheck();
        const CamerasCheck cams = camerasCheck();
        if (center.valid && center.confident && (center.inside || !config().centerGateEnabled) && cams.valid &&
            !cams.ok)
            return cams.offCenter ? QStringLiteral("OFF_CENTER") : QStringLiteral("NOT_ALL_CAMERAS");
    }
    if (config().centerGateEnabled) {
        // fruit on the tray but not centred yet, no countdown
        const CenterCheck center = centerCheck();
        if (center.valid && center.confident)
            return center.inside ? QStringLiteral("CENTERING") : QStringLiteral("OFF_CENTER");
    }
    return QStringLiteral("ARMED");
}

void Scanner::retryWhileFruitStays() {
    const int kMaxAutomaticRetries = config().maxAutomaticRetries;
    if (++consecutiveFailures_ < kMaxAutomaticRetries) {
        gate_.rearm();  // fruit still on the tray, scan it again
        status(QStringLiteral("Scanning again automatically (%1 of %2)")
                   .arg(consecutiveFailures_ + 1)
                   .arg(kMaxAutomaticRetries));
    } else {
        status(QStringLiteral("%1 scans in a row failed: remove the fruit and place it again")
                   .arg(consecutiveFailures_));
    }
}

void Scanner::rearm() {
    gate_.rearm();
    status(QStringLiteral("Re-armed manually: ready for the next fruit"));
}

void Scanner::status(const QString& message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stage_ = message;
        messages_.push_back(message);
    }
    progressAt_ = monotonic();
    terminalStatus(QStringLiteral("APP"), message);
}

void Scanner::setStage(const QString& s) {
    std::lock_guard<std::mutex> lock(mutex_);
    stage_ = s;
}

void Scanner::setAngleStatus(const QString& angle, const QString& s) {
    std::lock_guard<std::mutex> lock(mutex_);
    angleStatus_[angle] = s;
}

std::optional<double> Scanner::triggerScore() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return triggerScore_;
}

std::map<QString, QString> Scanner::angleStatus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return angleStatus_;
}

std::shared_ptr<const LastCapture> Scanner::lastCapture() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastCapture_;
}

QString Scanner::stage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stage_;
}

bool Scanner::popMessage(QString& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (messages_.empty()) return false;
    out = messages_.front();
    messages_.pop_front();
    return true;
}

CaptureOutcome Scanner::lastOutcome() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return outcome_;
}

ScannerWarning Scanner::lastWarning() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return warning_;
}

void Scanner::capture(const QString& reason, CaptureOutcome& outcome) {
    Config& c = config();
    const double captureStarted = monotonic();
    std::map<QString, double> timings;
    auto measure = [&timings](const QString& stage, auto&& fn) {
        const double started = monotonic();
        struct Guard {
            std::map<QString, double>& t;
            QString s;
            double start;
            ~Guard() { t[s] += (monotonic() - start) * 1000; }
        } guard{timings, stage, started};
        return fn();
    };
    auto timingsJson = [&timings] {
        QJsonObject o;
        for (const auto& [k, v] : timings) o.insert(k, v);
        return o;
    };
    const double batchThreshold = c.cropConfidenceThreshold;
    const double triggerThreshold = c.yoloConfidenceThreshold;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        phase_ = QStringLiteral("CAPTURING");
    }
    // grab every angle + the sensor before any inference (software snapshots, not
    // hw-synced exposures). a camera on a busy USB bus can be a frame late, so give each one
    // up to 1 s for a fresh frame
    FrameList snapshots = availableFrames(true);
    for (int i = 0; i < 20 && snapshots.size() < cameras_.size(); ++i) {
        stop_.wait(0.05);
        snapshots = availableFrames(true);
    }
    if (snapshots.empty()) throw std::invalid_argument("No camera is currently providing a fresh frame");
    validateTimestamps(snapshots, monotonic());
    gate_.latch();
    GasSnapshot sensors = gas_.snapshot();
    // Air disturbed right at the sensor (hands, sanitizer, breath): give it a few seconds to clear
    // so the reading comes from the fruit. The photos are already taken.
    double airWaitS = 0;
    if (sensors.disturbed && !sensors.settled && c.gasSettleSeconds > 0) {
        terminalStatus(QStringLiteral("SENSOR"),
                       QStringLiteral("DELTA %1 is above %2 (air disturbed near the sensor); waiting up to %3s")
                           .arg(pyFloat(sensors.deltaRawPeak.value_or(0)), pyFloat(c.gasMaxTicks), pyFloat(c.gasSettleSeconds)));
        while (airWaitS < c.gasSettleSeconds && !stop_.isSet()) {
            stop_.wait(0.5);
            airWaitS += 0.5;
            sensors = gas_.snapshot();
            if (!sensors.disturbed || sensors.settled) break;
        }
    }
    std::optional<double> gas = sensors.deltaPeak;  // nullopt if no fresh reading (0.0 is valid)
    // no fresh SGP40 reading -> send 0 (SGP_MISSING_AS_ZERO) so it still gets graded and
    // published. saved as sensor.sent_as_zero in metadata.json
    const bool gasSentAsZero = !gas && c.sgpMissingAsZero;
    if (gasSentAsZero) gas = 0.0;
    const double capturedAt = wallTime();
    QStringList angleNames;
    for (const auto& [angle, snap] : snapshots) angleNames << angle;
    terminalStatus(QStringLiteral("CAPTURE"),
                   QStringLiteral("Angles=%1; SGP40 %2 on %3: peak DELTA=%4 (age %5s)")
                       .arg(angleNames.join(QStringLiteral(", ")), sensors.sgp40State,
                            sensors.sgp40Port.isEmpty() ? QStringLiteral("None") : sensors.sgp40Port,
                            gas ? pyFloat(*gas) : QStringLiteral("None"),
                            sensors.deltaAgeS ? pyFloat(*sensors.deltaAgeS) : QStringLiteral("None")));
    const QString batchId = newBatchId();
    const QString folder = QDir(c.localSaveDirectory).filePath(batchId);
    outcome.folder = folder;
    measure(QStringLiteral("folder_creation_ms"), [&] {
        if (QDir(folder).exists() || !QDir().mkpath(folder))
            throw IoError(("Cannot create batch folder " + folder).toStdString());
        return 0;
    });
    const QJsonValue gasJson = gas ? QJsonValue(*gas) : QJsonValue();
    QJsonObject metadata{
        {QStringLiteral("id"), batchId},
        {QStringLiteral("app_version"), kAppVersion},
        {QStringLiteral("reason"), reason},
        {QStringLiteral("captured_at"), capturedAt},
        {QStringLiteral("captured_at_ms"), static_cast<qint64>(capturedAt * 1000)},
        {QStringLiteral("captured_at_iso"),
         QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(capturedAt * 1000)).toString(Qt::ISODateWithMs)},
        {QStringLiteral("gas_ticks"), gasJson},
        {QStringLiteral("sensor"),
         QJsonObject{{QStringLiteral("delta_peak"), gasJson},
                     {QStringLiteral("delta_age_s"), sensors.deltaAgeS ? QJsonValue(*sensors.deltaAgeS) : QJsonValue()},
                     {QStringLiteral("state"), sensors.sgp40State},
                     {QStringLiteral("port"), sensors.sgp40Port.isEmpty() ? QJsonValue() : QJsonValue(sensors.sgp40Port)},
                     {QStringLiteral("window_s"), c.gasWindowSeconds},
                     {QStringLiteral("sent_as_zero"), gasSentAsZero},
                     {QStringLiteral("delta_raw_peak"), sensors.deltaRawPeak ? QJsonValue(*sensors.deltaRawPeak) : QJsonValue()},
                     {QStringLiteral("delta_samples"), sensors.deltaSamples},
                     {QStringLiteral("spike_filter_samples"), c.gasSpikeSamples},
                     {QStringLiteral("max_ticks"), c.gasMaxTicks},
                     {QStringLiteral("air_disturbed"), sensors.disturbed},
                     {QStringLiteral("air_settled"), sensors.settled},
                     {QStringLiteral("air_wait_s"), airWaitS}}},
        {QStringLiteral("sensors"), sensors.toJson()},
        {QStringLiteral("status"), QStringLiteral("processing")},
        {QStringLiteral("label"), QJsonValue()},
        {QStringLiteral("confidence_threshold"), batchThreshold},
        {QStringLiteral("trigger_confidence_threshold"), triggerThreshold},
        {QStringLiteral("crop_confidence_threshold"), batchThreshold},
        {QStringLiteral("automatic_delay_seconds"), c.captureDelaySeconds},
        {QStringLiteral("preprocessing"),
         QJsonObject{{QStringLiteral("mask_blur_kernel"), c.maskBlurKernel},
                     {QStringLiteral("output_size"), QJsonArray{kProcessedImageSize, kProcessedImageSize}},
                     {QStringLiteral("png_compression"), c.pngCompression}}},
    };
    QJsonObject angles, cropNames;
    metadata[QStringLiteral("capture_mode")] =
        snapshots.size() == 3 ? QStringLiteral("three_angle") : QStringLiteral("visual_preview");
    QJsonArray missing;
    for (const auto& [angle, index] : c.cameraIndices) {
        const bool present = std::any_of(snapshots.begin(), snapshots.end(),
                                         [&a = angle](const auto& s) { return s.first == a; });
        if (!present) missing.append(angle);
    }
    metadata[QStringLiteral("missing_angles")] = missing;
    auto sync = [&] {
        metadata[QStringLiteral("angles")] = angles;
        metadata[QStringLiteral("crops")] = cropNames;
        metadata[QStringLiteral("timings_ms")] = timingsJson();
    };
    auto timedSave = [&](const QString& path, const cv::Mat& image) {
        measure(QStringLiteral("image_encoding_and_saving_ms"), [&] {
            saveImage(path, image);
            return 0;
        });
    };

    std::map<QString, cv::Mat> crops;
    QStringList labels;
    std::optional<CenterCheck> triggerCenter;  // where the fruit was in the trigger frame
    QStringList sideOffCenter;                 // other cameras that saw it outside their own zone
    std::optional<ObjectVerdict> triggerObject;  // object check of the trigger crop
    std::map<QString, ObjectVerdict> sideObjects;  // ...and of the side camera crops
    metadata[QStringLiteral("center_gate")] =
        QJsonObject{{QStringLiteral("enabled"), c.centerGateEnabled},
                    {QStringLiteral("angle"), c.triggerAngle},
                    {QStringLiteral("tolerance"), c.centerTolerance},
                    {QStringLiteral("hold_s"), c.centerHoldSeconds},
                    {QStringLiteral("target"), QJsonArray{c.centerTargetX, c.centerTargetY}},
                    {QStringLiteral("all_cameras"), c.centerAllCameras},
                    {QStringLiteral("side_tolerance"), c.centerSideTolerance},
                    {QStringLiteral("targets"), [&] {
                         QJsonObject o;
                         for (const auto& [angle, unused] : snapshots) {
                             const auto t = c.centerTargetFor(angle);
                             o.insert(angle, QJsonArray{t[0], t[1]});
                         }
                         return o;
                     }()}};
    metadata[QStringLiteral("object_check")] =
        QJsonObject{{QStringLiteral("enabled"), objectCheckActive()},
                    {QStringLiteral("min_similarity"), c.objectMinSimilarity},
                    {QStringLiteral("unknown_probability"), c.objectUnknownProbability}};
    {
        QJsonObject seen;
        const CamerasCheck& cams = camerasAtTrigger_;
        for (const auto& [angle, view] : cams.views)
            seen[angle] = view.seen ? QJsonValue(QStringLiteral("%1 %2").arg(view.label, percent(view.confidence)))
                                    : QJsonValue(QStringLiteral("no fruit"));
        metadata[QStringLiteral("all_cameras_check")] =
            QJsonObject{{QStringLiteral("enabled"), c.allCamerasCheck},
                        {QStringLiteral("confidence"), c.allCamerasConfidence},
                        {QStringLiteral("before_capture"), cams.valid ? QJsonValue(seen) : QJsonValue()}};
        metadata[QStringLiteral("led_spots")] = QJsonObject{{QStringLiteral("remove"), c.removeLedSpots},
                                                            {QStringLiteral("max_share"), c.ledMaxSpotShare}};
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        angleStatus_.clear();
        for (const QString& a : angleNames) angleStatus_[a] = QStringLiteral("captured");
    }
    std::exception_ptr failure;
    try {
        const QDir dir(folder);
        for (const auto& [angle, snap] : snapshots) {
            timedSave(dir.filePath(angle + QStringLiteral("_RAW.png")), snap.frame);
            angles[angle] = QJsonObject{
                {QStringLiteral("frame_age_s"), std::round((monotonic() - snap.timestamp) * 1000) / 1000},
                {QStringLiteral("resolution"), QJsonArray{snap.frame.cols, snap.frame.rows}}};
        }
        // keep the capture evidence even if inference gets interrupted
        sync();
        writeJsonAtomic(dir.filePath(QStringLiteral("metadata.json")), metadata);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            phase_ = QStringLiteral("PROCESSING");
        }
        for (auto& [angle, snap] : snapshots) {
            status(QStringLiteral("Processing %1 image").arg(angle));
            setAngleStatus(angle, QStringLiteral("segmenting"));
            QJsonObject info = angles[angle].toObject();
            try {
                // side cams sometimes miss the fruit on a frame (blur, hand, glare). try up to 3 frames,
                // last one with lower confidence since the trigger cam already saw a fruit
                const int kAttempts = config().cameraAttempts;
                DetectionResult result;
                std::optional<SelectedFruit> selected;
                double used = batchThreshold;
                for (int attempt = 1;; ++attempt) {
                    used = attempt < kAttempts ? batchThreshold : std::min(batchThreshold, c.lastAttemptConfidence);
                    try {
                        result = measure(QStringLiteral("yolo_inference_ms"),
                                         [&] { return model_.predict(snap.frame, used, true); });
                        // pick the fruit on the tray, ignore other fruit in view
                        int ignored = 0;
                        selected = selectFruit(result, false, &ignored);
                        if (ignored > 0) info[QStringLiteral("other_fruits_ignored")] = ignored;
                        if (!selected)
                            throw std::invalid_argument(
                                QStringLiteral("No fruit mask detected at crop confidence %1").arg(percent(used))
                                    .toStdString());
                        info[QStringLiteral("attempts")] = attempt;
                        info[QStringLiteral("confidence_threshold_used")] = used;
                        break;
                    } catch (const IoError&) {
                        throw;
                    } catch (const std::exception&) {
                        if (attempt >= kAttempts) throw;
                        setAngleStatus(angle, QStringLiteral("retrying (%1/%2)").arg(attempt + 1).arg(kAttempts));
                        stop_.wait(0.15);
                        for (const auto& [name, camera] : cameras_) {
                            if (name != angle) continue;
                            FrameSnapshot fresh = camera->snapshot(true);
                            if (!fresh.frame.empty() && monotonic() - fresh.timestamp <= c.maxFrameAge) {
                                snap = std::move(fresh);
                                timedSave(dir.filePath(angle + QStringLiteral("_RAW.png")), snap.frame);
                            }
                        }
                    }
                }
                int ledPixels = 0;
                const cv::Mat crop = measure(QStringLiteral("mask_and_crop_ms"),
                                             [&] { return softCrop(snap.frame, result, selected->index, &ledPixels); });
                if (ledPixels > 0) info[QStringLiteral("led_pixels_removed")] = ledPixels;
                const QString name = QStringLiteral("%1_%2_CROPPED.png").arg(selected->label, angle);
                timedSave(dir.filePath(name), crop);
                crops[angle] = crop;
                labels << selected->label;
                cropNames[angle] = name;
                info[QStringLiteral("label")] = selected->label;
                info[QStringLiteral("confidence")] = selected->confidence;
                {
                    const CenterCheck center =
                        centerOffset(result.detections[selected->index].box, result.frameSize, angle);
                    info[QStringLiteral("center_offset")] =
                        QJsonObject{{QStringLiteral("dx"), std::round(center.dx * 1000) / 1000},
                                    {QStringLiteral("dy"), std::round(center.dy * 1000) / 1000},
                                    {QStringLiteral("inside"), center.inside}};
                    if (angle == c.triggerAngle)
                        triggerCenter = center;
                    else if (!center.inside)
                        sideOffCenter << QStringLiteral("%1 camera (x %2, y %3)")
                                             .arg(angle, signedPercent(center.dx), signedPercent(center.dy));
                }
                if (objectCheckActive()) {
                    // every camera's crop, so a hand or other object seen from the side gets caught too
                    const ObjectVerdict v = measure(QStringLiteral("object_check_ms"),
                                                    [&] { return objects_->check(crop, selected->label); });
                    info[QStringLiteral("object_check")] = v.toJson();
                    if (angle == c.triggerAngle) triggerObject = v;
                    else sideObjects[angle] = v;
                }
                info[QStringLiteral("status")] = QStringLiteral("cropped");
                angles[angle] = info;
                setAngleStatus(angle, QStringLiteral("crop OK ") + percent(selected->confidence));
            } catch (const IoError&) {
                throw;
            } catch (const std::exception& e) {
                const QString message = QString::fromUtf8(e.what());
                info[QStringLiteral("status")] = QStringLiteral("failed");
                info[QStringLiteral("error")] = message;
                angles[angle] = info;
                setAngleStatus(angle, QStringLiteral("FAILED: ") + message);
                status(QStringLiteral("%1: %2; keeping other angles").arg(angle, message));
                tryWriteErrorLog(QStringLiteral("Batch %1, angle %2\n%3").arg(batchId, angle, message));
            }
        }
        QJsonArray failed;
        for (const QString& a : angleNames)
            if (!crops.count(a)) failed.append(a);
        metadata[QStringLiteral("failed_angles")] = failed;
        metadata[QStringLiteral("capture_mode")] =
            crops.size() == 3 ? QStringLiteral("three_angle") : QStringLiteral("visual_preview");
        // partial batches get scored per angle
        const QString unified = (!labels.isEmpty() && labels.size() < 3) ? labels.front() : majorityLabel(labels);
        QJsonObject votes;
        for (const QString& l : labels) votes[l] = votes.value(l).toInt() + 1;
        metadata[QStringLiteral("votes")] = votes;
        {
            auto last = std::make_shared<LastCapture>();
            last->folder = folder;
            last->frames = snapshots;
            last->crops = crops;
            std::lock_guard<std::mutex> lock(mutex_);
            last->angleStatus = angleStatus_;
            lastCapture_ = std::move(last);
        }
        if (crops.empty())
            throw std::invalid_argument(
                "No usable crops; originals saved. Adjust crop confidence or camera view and recapture.");
        if (unified.isEmpty()) throw std::invalid_argument("Available camera labels do not agree on a majority");
        // redo the center gate on the captured frame (fruit may have moved after the countdown,
        // or it's a manual capture). off-centre batches stay on this PC, never graded/uploaded.
        // same for the object check: only real pears / avocados get graded and published
        if (triggerObject && !triggerObject->supported()) {
            const ObjectVerdict& v = *triggerObject;
            QString why = v.kind == ObjectVerdict::Kind::UnknownItem
                              ? QStringLiteral("Unknown item (looks like %1)").arg(withArticle(v.name))
                          : v.kind == ObjectVerdict::Kind::OtherFruit
                              ? QStringLiteral("Fruit not supported yet (%1)").arg(v.name.isEmpty() ? QStringLiteral("other fruit") : v.name)
                              : QStringLiteral("Fruit not recognized clearly");
            throw std::invalid_argument(
                QStringLiteral("%1: only avocados and pears can be scanned (match %2)").arg(why, fixed(v.similarity, 2))
                    .toStdString());
        }
        // side cams: anything that isn't a fruit (hand, phone) stops the scan, so does another
        // fruit seen by every side cam. an unclear side view is fine, the middle camera decides
        {
            int otherFruit = 0;
            QString otherName;
            for (const auto& [angle, v] : sideObjects) {
                if (v.kind == ObjectVerdict::Kind::UnknownItem)
                    throw std::invalid_argument(
                        QStringLiteral("Unknown item seen by the %1 camera (looks like %2): only avocados and pears "
                                       "can be scanned")
                            .arg(angle, withArticle(v.name))
                            .toStdString());
                if (v.kind == ObjectVerdict::Kind::OtherFruit) {
                    ++otherFruit;
                    otherName = v.name;
                }
            }
            if (sideObjects.size() >= 2 && otherFruit == static_cast<int>(sideObjects.size()))
                throw std::invalid_argument(QStringLiteral("Fruit not supported yet (%1, seen by the side cameras): "
                                                           "only avocados and pears can be scanned")
                                                .arg(otherName.isEmpty() ? QStringLiteral("other fruit") : otherName)
                                                .toStdString());
        }
        if (c.allCamerasCheck && crops.size() == 3 && labels.count(unified) < 3)
            status(QStringLiteral("Note: cameras disagreed on the fruit (%1); using the majority, %2")
                       .arg(labels.join(QStringLiteral(", ")), unified));
        if (c.centerGateEnabled && triggerCenter && !triggerCenter->inside)
            throw std::invalid_argument(QStringLiteral("Fruit is off-center (x %1, y %2; limit ±%3): move it to the "
                                                       "middle of the tray")
                                            .arg(signedPercent(triggerCenter->dx), signedPercent(triggerCenter->dy),
                                                 percent(c.centerTolerance))
                                            .toStdString());
        if (c.centerGateEnabled && c.centerAllCameras && !sideOffCenter.isEmpty())
            throw std::invalid_argument(QStringLiteral("Fruit is off-center in the %1: move it to the middle of the tray")
                                            .arg(sideOffCenter.join(QStringLiteral(" and ")))
                                            .toStdString());
        outcome.croppedAngles = static_cast<int>(crops.size());
        outcome.fullScan = crops.size() == 3;
        metadata[QStringLiteral("label")] = unified;
        outcome.label = unified;
        QString safeLabel = unified;
        safeLabel.replace(QRegularExpression(QStringLiteral("[^a-z0-9_-]")), QStringLiteral("_"));
        if (crops.size() == 3) {
            for (const auto& [angle, crop] : crops) {
                const QString name = QStringLiteral("%1_%2_CROPPED.png").arg(safeLabel, angle);
                const QString oldName = cropNames.value(angle).toString();
                if (oldName != name) {
                    QFile::remove(dir.filePath(name));
                    if (!QFile::rename(dir.filePath(oldName), dir.filePath(name)))
                        throw IoError(("Cannot rename " + oldName + " to " + name).toStdString());
                }
                cropNames[angle] = name;
            }
        }
        metadata[QStringLiteral("status")] = failed.isEmpty() ? QStringLiteral("saved") : QStringLiteral("partial");
        {
            QFile log(QDir(c.localSaveDirectory).filePath(QStringLiteral("capture_log.csv")));
            if (!log.open(QIODevice::Append)) throw IoError(("Cannot write " + log.fileName()).toStdString());
            QTextStream out(&log);
            if (log.size() == 0) out << "Date,ID,Fruit,Ethanol_Delta_Ticks\r\n";
            out << QDateTime::currentDateTime().toString(Qt::ISODateWithMs) << ',' << batchId << ',' << unified << ','
                << (gas ? pyFloat(*gas) : QString()) << "\r\n";
        }

        // hand off to UploadWorker (metadata.json written below is the queue).
        // never wait for Modal here
        QJsonObject upload;
        QString note;
        if (!c.enableUpload) {
            upload = {{QStringLiteral("state"), QStringLiteral("disabled")}};
            note = QStringLiteral("uploads disabled in configuration");
        } else if (crops.size() == 3 && !gas) {
            upload = {{QStringLiteral("state"), QStringLiteral("needs_sensor")},
                      {QStringLiteral("last_error"),
                       QStringLiteral("no fresh SGP40 DELTA at capture (sensor %1)").arg(sensors.sgp40State)}};
            note = QStringLiteral("NOT queued: no fresh SGP40 reading -- check the sensor and recapture");
        } else {
            upload = {{QStringLiteral("state"), QStringLiteral("pending")},
                      {QStringLiteral("attempts"), 0},
                      {QStringLiteral("next_attempt_at"), 0}};
            note = crops.size() == 3 ? QStringLiteral("queued for upload")
                                     : QStringLiteral("%1/3 cameras: queued as visual preview").arg(crops.size());
        }
        metadata[QStringLiteral("upload")] = upload;
        outcome.uploadState = upload.value(QStringLiteral("state")).toString();
        timings[QStringLiteral("local_total_ms")] = (monotonic() - captureStarted) * 1000;
        QStringList parts;
        for (const auto& [k, v] : timings) parts << QStringLiteral("%1=%2").arg(k, fixed(v, 1));
        std::printf("Capture timing: %s\n", qUtf8Printable(parts.join(QStringLiteral(", "))));
        std::fflush(stdout);
        status(QStringLiteral("Saved %1 batch %2: %3").arg(unified.toUpper(), batchId.right(8), note));
    } catch (const std::exception& e) {
        metadata[QStringLiteral("error")] = QString::fromUtf8(e.what());
        metadata[QStringLiteral("status")] = QStringLiteral("rejected");
        failure = std::current_exception();
    }
    // finally
    timings[QStringLiteral("total_before_metadata_write_ms")] = (monotonic() - captureStarted) * 1000;
    sync();
    try {
        writeJsonAtomic(QDir(folder).filePath(QStringLiteral("metadata.json")), metadata);
    } catch (const std::exception& e) {  // e.g. disk full, don't fail silently
        status(QStringLiteral("ERROR: could not save batch metadata (%1) -- check disk space")
                   .arg(QString::fromUtf8(e.what())));
        uploads_.notify();
        throw;
    }
    uploads_.notify();
    if (failure) std::rethrow_exception(failure);
}

void Scanner::run() {
    Config& c = config();
    // this thread does every model call, trigger and capture inference never overlap
    double nextCheck = 0.0;
    while (!stop_.isSet()) {
        progressAt_ = monotonic();
        setStage(gate_.armed() ? QStringLiteral("watching for fruit") : QStringLiteral("waiting for fruit removal"));
        try {
            QString reason;
            if (thresholdChanged_.isSet()) {
                thresholdChanged_.clear();
                gate_.resetConfirmation();
                clearCenter();
                std::lock_guard<std::mutex> lock(mutex_);
                triggerScore_.reset();
            }
            if (manual_.isSet()) {
                manual_.clear();
                reason = QStringLiteral("manual");
            } else if (monotonic() >= nextCheck) {
                const FrameList available = availableFrames();
                QString angle;
                for (const auto& [a, s] : available)
                    if (a == c.triggerAngle) angle = a;
                if (angle.isEmpty() && !available.empty()) angle = available.front().first;
                if (angle != triggerAngle_) {
                    // camera set changed (e.g. mid countdown), restart confirmation
                    triggerAngle_ = angle;
                    gate_.resetConfirmation();
                    lastTriggerStamp_ = 0.0;
                    status(QStringLiteral("Automatic trigger: ") +
                           (angle.isEmpty() ? QStringLiteral("waiting for camera") : angle));
                }
                const FrameSnapshot* snap = nullptr;
                for (const auto& [a, s] : available)
                    if (a == angle) snap = &s;
                if (!snap || snap->frame.empty() || monotonic() - snap->timestamp > c.maxFrameAge ||
                    snap->timestamp == lastTriggerStamp_) {
                    gate_.resetConfirmation();
                    clearCenter();
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        triggerScore_.reset();
                    }
                    stop_.wait(0.05);
                    continue;
                }
                lastTriggerStamp_ = snap->timestamp;
                const double threshold = c.yoloConfidenceThreshold;
                // masks only if the object check needs a crop of this frame
                const bool wantObject = objectCheckActive() && gate_.armed();
                const DetectionResult detected =
                    model_.predict(snap->frame, std::min(c.presenceConfidence, threshold), wantObject);
                const auto selected = selectFruit(detected, false);
                if (thresholdChanged_.isSet()) continue;  // recheck with the new threshold first
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    triggerScore_ = selected ? std::optional<double>(selected->confidence) : std::nullopt;
                }
                nextCheck = monotonic() + c.triggerInterval;
                const QString label = selected ? selected->label : QString();
                const bool confident = selected && selected->confidence >= threshold;
                const bool wasArmed = gate_.armed();

                // center gate: box centre has to stay in the target zone for CENTER_HOLD_SECONDS
                // before the countdown. leaving the zone resets the hold and the countdown
                const double checkedAt = monotonic();
                CenterCheck center;
                if (selected) {
                    center = centerOffset(detected.detections[selected->index].box, detected.frameSize);
                    center.confident = confident;
                }
                center.angle = angle;
                center.at = checkedAt;
                if (center.valid && confident && center.inside) {
                    if (!centeredSince_) centeredSince_ = checkedAt;
                } else {
                    centeredSince_.reset();
                }
                if (centeredSince_) {
                    center.holdLeft = std::max(0.0, c.centerHoldSeconds - (checkedAt - *centeredSince_));
                    center.aligned = center.holdLeft <= 0.0;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    center_ = center;
                }
                const bool aligned = !c.centerGateEnabled || center.aligned;

                // object check while a fruit is confidently on the tray. a recognized fruit isn't
                // rechecked until it's removed or changes, anything else every OBJECT_RECHECK_SECONDS
                // (might get swapped for a real fruit)
                bool recognized = true;
                if (wantObject && selected && confident) {
                    std::optional<ObjectVerdict> last;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        last = verdict_;
                    }
                    const bool fresh = last && last->label == label &&
                                       (last->supported() || checkedAt - last->at < c.objectRecheckSeconds);
                    if (!fresh) {
                        checkObject(snap->frame, detected, selected->index, label);
                        std::lock_guard<std::mutex> lock(mutex_);
                        last = verdict_;
                    } else {
                        std::lock_guard<std::mutex> lock(mutex_);
                        verdict_->at = checkedAt;  // same object, keep the verdict alive
                    }
                    recognized = last && last->supported();
                    if (!recognized) centeredSince_.reset();  // no hold while it's not our fruit
                } else if (wantObject && !(selected && confident)) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    verdict_.reset();
                    verdictReported_.clear();
                }

                // all-cameras check once the fruit is in the zone (and ours): yolo on every other
                // camera, countdown waits until they all see the same fruit
                bool allSeen = true;
                const bool inZone = !c.centerGateEnabled || center.inside;
                if (c.allCamerasCheck && wasArmed && selected && confident && recognized && inZone &&
                    cameras_.size() > 1) {
                    allSeen = checkOtherCameras(angle, label).ok;
                    if (!allSeen) {
                        centeredSince_.reset();  // hold restarts once every camera sees it
                        std::lock_guard<std::mutex> lock(mutex_);
                        center_.aligned = false;
                        center_.holdLeft = c.centerHoldSeconds;
                    }
                } else if (!(selected && confident)) {
                    camerasReported_.clear();
                    std::lock_guard<std::mutex> lock(mutex_);
                    camerasCheck_ = CamerasCheck{};
                }
                if (c.centerGateEnabled && wasArmed) {
                    // only log changes
                    const QString state = !(center.valid && confident) ? QString()
                                          : !center.inside             ? QStringLiteral("off")
                                          : center.aligned             ? QStringLiteral("aligned")
                                                                       : QStringLiteral("holding");
                    if (state != centerReported_) {
                        centerReported_ = state;
                        if (state == QLatin1String("off"))
                            status(QStringLiteral("Fruit off-center (x %1, y %2; limit ±%3): move it to the middle "
                                                  "of the tray")
                                       .arg(signedPercent(center.dx), signedPercent(center.dy),
                                            percent(c.centerTolerance)));
                        else if (state == QLatin1String("aligned"))
                            status(QStringLiteral("Fruit centered: starting the countdown"));
                    }
                }
                // off-centre fruit still counts as present (mustn't re-arm a latched gate), it just
                // can't start a countdown
                if (gate_.update(label, wasArmed ? confident && aligned && recognized && allSeen : confident,
                                 monotonic()))
                    reason = QStringLiteral("automatic");
                else if (!wasArmed && gate_.armed()) {
                    consecutiveFailures_ = 0;  // fruit was removed
                    status(QStringLiteral("Re-armed: ready for the next fruit"));
                }
            }
            if (!reason.isEmpty()) {
                // backlog: pause (never drop anything) while too many are unsent
                const int pending = uploads_.pendingCount();
                if (pending >= c.maxPendingBatches) {
                    if (!paused_)
                        status(QStringLiteral("PAUSED: %1 batches waiting to upload (limit %2); captures resume as "
                                              "they upload")
                                   .arg(pending)
                                   .arg(c.maxPendingBatches));
                    paused_ = true;
                    gate_.resetConfirmation();
                    reason.clear();
                } else if (paused_) {
                    paused_ = false;
                    status(QStringLiteral("Upload backlog cleared: captures resumed"));
                }
            }
            if (!reason.isEmpty()) {
                busy_.set();
                camerasAtTrigger_ = camerasCheck();  // saved with the batch
                clearCenter();  // rescan of the same fruit has to be centred again
                CaptureOutcome outcome;
                try {
                    status(capitalize(reason) + QStringLiteral(" capture..."));
                    capture(reason, outcome);
                    outcome.ok = true;
                } catch (const std::exception& e) {
                    outcome.ok = false;
                    outcome.error = QString::fromUtf8(e.what());
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        outcome.seq = outcome_.seq + 1;
                        outcome_ = outcome;
                    }
                    busy_.clear();
                    manual_.clear();
                    nextCheck = monotonic() + c.triggerInterval;
                    retryWhileFruitStays();
                    throw;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    outcome.seq = outcome_.seq + 1;
                    outcome_ = outcome;
                }
                busy_.clear();
                manual_.clear();  // drop clicks that came in during the capture
                nextCheck = monotonic() + c.triggerInterval;
                // can't publish without every camera, scan again
                if (!outcome.fullScan && c.cameraIndices.size() >= 3)
                    retryWhileFruitStays();
                else
                    consecutiveFailures_ = 0;
            }
            stop_.wait(0.02);
        } catch (const std::exception& e) {
            gate_.resetConfirmation();
            clearCenter();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                triggerScore_.reset();
            }
            errorUntil_ = monotonic() + 5;
            try {
                writeErrorLog(QString::fromUtf8(e.what()));
            } catch (const std::exception& logError) {
                status(QStringLiteral("Cannot save error log beside app: ") + QString::fromUtf8(logError.what()));
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                warning_ = {warning_.seq + 1, QString::fromUtf8(e.what())};
            }
            status(QStringLiteral("WARNING: ") + QString::fromUtf8(e.what()));
            stop_.wait(c.triggerInterval);
        }
    }
}

}  // namespace smartshelf
