// reads the SGP40 / MQ sensors (ESP32 telemetry over USB serial)
// port states: CONNECTING -> CONNECTED (open, no telemetry yet) -> WARMING_UP (firmware
// baseline) -> READY, plus STALE (no DELTA for GAS_WINDOW_SECONDS), DISCONNECTED, ERROR
#pragma once

#include "common.h"

#include <QJsonObject>
#include <QMap>
#include <QThread>

#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace smartshelf {

using Readings = std::map<QString, double>;

Readings parseSensorLine(const QString& line);

struct GasSnapshot {
    Readings readings;                  // latest value per key in the window
    std::optional<double> deltaPeak;    // nullopt (not 0) if there's no fresh DELTA, spike-filtered
    std::optional<double> deltaRawPeak; // highest single DELTA in the window
    int deltaSamples = 0;
    bool disturbed = false;             // a filtered DELTA went over GAS_MAX_TICKS
    bool settled = true;                // enough clean readings after the disturbance
    std::optional<double> deltaAgeS;
    QString sgp40Port;                  // empty if not found
    QString sgp40State;
    QMap<QString, QString> portStatus;
    QMap<QString, QString> portState;

    QJsonObject toJson() const;
};

class GasMonitor {
public:
    explicit GasMonitor(Event& stop);
    ~GasMonitor();

    void start();
    void requestRescan();
    GasSnapshot snapshot();
    // timeout is per thread
    void join(double seconds);

    static bool isSgpTelemetry(const QString& line);

private:
    void discover();
    void run(const QString& name, bool probe);
    void set(const QString& name, const QString& state, const std::optional<QString>& status = std::nullopt);

    struct Sample {
        double stamp;
        QString port;
        Readings readings;
    };

    Event& stop_;
    Event rescan_;
    std::mutex mutex_;
    std::deque<Sample> samples_;  // max 128
    QString sgpPort_;
    QMap<QString, QString> status_;
    QMap<QString, QString> state_;
    std::map<QString, std::optional<double>> lastDeltaAt_;
    std::vector<std::unique_ptr<QThread>> threads_;
};

}  // namespace smartshelf
