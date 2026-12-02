// capture worker. does every YOLO call so trigger and capture never overlap.
// a capture is done once the batch is saved and handed to UploadWorker, doesn't wait for Modal.
// states: WAITING_FOR_CAMERA, ARMED, STABILIZING, CAPTURING, PROCESSING,
// WAITING_FOR_REMOVAL, PAUSED (upload backlog), ERROR
#pragma once

#include "camera.h"
#include "common.h"
#include "detector.h"
#include "gas_monitor.h"
#include "object_check.h"
#include "upload_worker.h"

#include <QThread>

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace smartshelf {

// one capture per time a fruit is put down, label has to be stable first.
// scanner thread only, the UI just reads remaining() / armed
class PresenceGate {
public:
    void resetConfirmation();
    std::optional<double> remaining(double now) const;
    void latch();
    void rearm();
    bool update(const QString& label, bool confident, double now);  // empty label = nothing
    bool armed() const { return armed_; }
    bool confirming() const;

private:
    mutable std::mutex mutex_;
    std::atomic<bool> armed_{true};
    int hits_ = 0;
    int misses_ = 0;
    QString label_;
    std::optional<double> confirmedSince_;
};

// majority of 3 = at least 2 matching
QString majorityLabel(const QStringList& labels);

// where the box centre is vs the trigger camera's target point
// (CENTER_TARGET, default is the frame centre)
struct CenterCheck {
    bool valid = false;      // trigger cam saw a fruit
    bool confident = false;  // ...above trigger confidence
    QString angle;
    cv::Size frameSize;
    Box box{};               // frame pixels
    double dx = 0, dy = 0;   // offset from the target, fraction of frame w/h
    bool inside = false;     // within CENTER_TOLERANCE
    bool aligned = false;    // inside for CENTER_HOLD_SECONDS
    double holdLeft = 0;     // secs left to hold
    double at = 0;           // when it was checked (monotonic)
};
// angle empty = the trigger camera; other cameras use their own target and CENTER_SIDE_TOLERANCE
CenterCheck centerOffset(const Box& box, const cv::Size& frameSize, const QString& angle = QString());

// all-cameras check: what yolo saw on the other cameras while the trigger cam had
// the fruit in the zone
struct CameraView {
    bool seen = false;  // fruit found at ALL_CAMERAS_CONFIDENCE
    QString label;
    double confidence = 0;
    Box box{};
    cv::Size frameSize;
    CenterCheck center;  // where the fruit sits in this camera's own target zone
};
struct CamerasCheck {
    bool valid = false;  // there is a recent check
    bool ok = false;     // all cameras see it and agree on the fruit
    QString problem;     // reason, for the screens + log
    bool offCenter = false;  // only problem: a camera sees the fruit outside its own zone
    QString label;       // trigger camera's fruit
    std::map<QString, CameraView> views;  // other cameras only
    double at = 0;
};

using CameraList = std::vector<std::pair<QString, std::unique_ptr<Camera>>>;
using FrameList = std::vector<std::pair<QString, FrameSnapshot>>;  // same order as CAMERA_INDICES

struct LastCapture {
    QString folder;
    FrameList frames;
    std::map<QString, cv::Mat> crops;
    std::map<QString, QString> angleStatus;
};

// last capture result, for the customer screens
struct CaptureOutcome {
    int seq = 0;     // goes up every finished capture
    bool ok = false;
    QString folder;  // batch folder, empty if never created
    QString label;   // fruit label if ok
    QString error;
    int croppedAngles = 0;
    bool fullScan = false;  // every camera gave a crop (three_angle)
    QString uploadState;    // upload state at capture time
};

// last worker warning, e.g. "Multiple fruits detected ..."
struct ScannerWarning {
    int seq = 0;
    QString message;
};

class Scanner {
public:
    // objects can be null/unavailable, then every detection counts as our fruit
    Scanner(Detector& model, CameraList& cameras, GasMonitor& gas, UploadWorker& uploads, Event& stop,
            ObjectCheck* objects = nullptr);
    ~Scanner();

    void start();
    bool isRunning() const;
    void join();

    FrameList availableFrames(bool copy = false) const;
    QString captureState() const;
    void rearm();
    void status(const QString& message);

    // UI thread
    bool busy() const { return busy_.isSet(); }
    void requestManual() { manual_.set(); }
    void thresholdChanged() { thresholdChanged_.set(); }
    std::optional<double> triggerScore() const;
    std::map<QString, QString> angleStatus() const;
    std::shared_ptr<const LastCapture> lastCapture() const;
    QString stage() const;
    double progressAt() const { return progressAt_; }
    std::optional<double> gateRemaining(double now) const { return gate_.remaining(now); }
    bool popMessage(QString& out);
    CaptureOutcome lastOutcome() const;
    ScannerWarning lastWarning() const;
    bool gateArmed() const { return gate_.armed(); }
    // latest center check from the trigger cam, valid=false if it's older than
    // a few trigger intervals
    CenterCheck centerCheck() const;
    // latest object check, nullopt if none is fresh
    std::optional<ObjectVerdict> objectVerdict() const;
    // short status for the calibration screen ("on", "off", "missing ...")
    QString objectCheckStatus() const;
    bool objectCheckActive() const;
    // latest all-cameras check, valid=false if none is recent
    CamerasCheck camerasCheck() const;

private:
    void clearCenter();
    // yolo on the other cameras' latest frames (scanner thread)
    CamerasCheck checkOtherCameras(const QString& triggerAngle, const QString& label);
    // object check on the trigger frame's fruit (scanner thread)
    void checkObject(const cv::Mat& frame, const DetectionResult& result, int index, const QString& label);
    void run();
    void retryWhileFruitStays();
    void capture(const QString& reason, CaptureOutcome& outcome);
    void setStage(const QString& s);
    void setAngleStatus(const QString& angle, const QString& s);

    Detector& model_;
    CameraList& cameras_;
    GasMonitor& gas_;
    UploadWorker& uploads_;
    Event& stop_;
    ObjectCheck* objects_ = nullptr;
    std::optional<ObjectVerdict> verdict_;  // guarded by mutex_
    QString verdictReported_;               // scanner thread only
    Event manual_;
    Event busy_;
    Event thresholdChanged_;
    PresenceGate gate_;

    mutable std::mutex mutex_;
    std::deque<QString> messages_;
    QString stage_ = QStringLiteral("starting");
    QString phase_ = QStringLiteral("STARTING");
    std::optional<double> triggerScore_;
    std::map<QString, QString> angleStatus_;
    // swapped in whole after a capture, UI only reads these
    std::shared_ptr<const LastCapture> lastCapture_;
    CaptureOutcome outcome_;
    ScannerWarning warning_;
    CenterCheck center_;
    std::optional<double> centeredSince_;  // scanner thread only
    QString centerReported_;               // last center state we logged (scanner thread only)
    CamerasCheck camerasCheck_;            // guarded by mutex_
    QString camerasReported_;              // scanner thread only
    CamerasCheck camerasAtTrigger_;        // the check that started the countdown (scanner thread only)

    double lastTriggerStamp_ = 0.0;
    int consecutiveFailures_ = 0;  // auto retries while the fruit is still on the tray
    QString triggerAngle_;
    std::atomic<double> progressAt_;
    std::atomic<bool> paused_{false};
    std::atomic<double> errorUntil_{0.0};
    std::unique_ptr<QThread> thread_;
};

}  // namespace smartshelf
