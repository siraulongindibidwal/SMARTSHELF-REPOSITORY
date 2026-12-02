#include "gas_monitor.h"

#include <QJsonArray>
#include <QRegularExpression>
#include <QSerialPort>
#include <QSerialPortInfo>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace smartshelf {

namespace {

struct SerialError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// like pyserial readline(512) with timeout=1: a full line, or whatever came in
// (maybe nothing) after 1 s without a newline
class LineReader {
public:
    explicit LineReader(QSerialPort& port) : port_(port) {}

    QString readLine() {
        constexpr qsizetype maxLength = 512;
        const double deadline = monotonic() + 1.0;
        for (;;) {
            const qsizetype newline = buffer_.indexOf('\n');
            if (newline >= 0 && newline < maxLength) return take(newline + 1);
            if (buffer_.size() >= maxLength) return take(maxLength);
            const int remaining = static_cast<int>((deadline - monotonic()) * 1000);
            if (remaining <= 0) return take(buffer_.size());
            if (port_.waitForReadyRead(remaining)) {
                buffer_ += port_.readAll();
            } else if (port_.error() != QSerialPort::NoError && port_.error() != QSerialPort::TimeoutError) {
                throw SerialError(port_.errorString().toStdString());
            }
        }
    }

private:
    QString take(qsizetype count) {
        const QByteArray line = buffer_.left(count);
        buffer_.remove(0, count);
        return QString::fromUtf8(line).trimmed();  // bad bytes -> U+FFFD
    }

    QSerialPort& port_;
    QByteArray buffer_;
};

// how long to listen on an unknown port for SGP40 telemetry. firmware prints WARMUP for
// 10 s, then goes quiet for 10 s while it averages the baseline, so we need > 20 s
constexpr int kProbeSeconds = 25;

bool startsWithAny(const QString& text, std::initializer_list<const char*> prefixes) {
    for (const char* p : prefixes)
        if (text.startsWith(QLatin1String(p))) return true;
    return false;
}

}  // namespace

Readings parseSensorLine(const QString& line) {
    static const QStringList keys = {QStringLiteral("DELTA"), QStringLiteral("RAW"), QStringLiteral("BASE"),
                                     QStringLiteral("MQ3"), QStringLiteral("MQ135")};
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    Readings readings;
    QString text = line;
    text.replace(QLatin1Char(','), QLatin1Char(' '));
    for (const QString& token : text.split(whitespace, Qt::SkipEmptyParts)) {
        const qsizetype sep = token.indexOf(QLatin1Char(':'));
        if (sep < 0) continue;
        const QString key = token.left(sep);
        if (!keys.contains(key)) continue;
        bool ok = false;
        const double value = token.mid(sep + 1).toDouble(&ok);
        if (ok && std::isfinite(value)) readings[key] = value;
    }
    return readings;
}

QJsonObject GasSnapshot::toJson() const {
    QJsonObject r;
    for (const auto& [k, v] : readings) r.insert(k, v);
    QJsonObject status, state;
    for (auto it = portStatus.cbegin(); it != portStatus.cend(); ++it) status.insert(it.key(), it.value());
    for (auto it = portState.cbegin(); it != portState.cend(); ++it) state.insert(it.key(), it.value());
    return {{QStringLiteral("readings"), r},
            {QStringLiteral("delta_peak"), deltaPeak ? QJsonValue(*deltaPeak) : QJsonValue()},
            {QStringLiteral("delta_age_s"), deltaAgeS ? QJsonValue(*deltaAgeS) : QJsonValue()},
            {QStringLiteral("delta_raw_peak"), deltaRawPeak ? QJsonValue(*deltaRawPeak) : QJsonValue()},
            {QStringLiteral("delta_samples"), deltaSamples},
            {QStringLiteral("disturbed"), disturbed},
            {QStringLiteral("sgp40_port"), sgp40Port.isEmpty() ? QJsonValue() : QJsonValue(sgp40Port)},
            {QStringLiteral("sgp40_state"), sgp40State},
            {QStringLiteral("port_status"), status},
            {QStringLiteral("port_state"), state}};
}

GasMonitor::GasMonitor(Event& stop) : stop_(stop) {
    const Config& c = config();
    if (!c.sgpAutoDetect) sgpPort_ = c.esp32SerialPort;
    QStringList ports;
    for (const QString& p : {c.esp32SerialPort, c.mqSerialPort})
        if (!p.isEmpty() && !ports.contains(p)) ports << p;
    for (const QString& p : ports) {
        status_[p] = QStringLiteral("waiting");
        state_[p] = QStringLiteral("CONNECTING");
        lastDeltaAt_[p] = std::nullopt;
    }
    if (c.sgpAutoDetect) {
        threads_.emplace_back(QThread::create([this] { discover(); }));
        threads_.back()->setObjectName(QStringLiteral("sensor-discovery"));
    } else {
        for (const QString& p : ports) {
            threads_.emplace_back(QThread::create([this, p] { run(p, false); }));
            threads_.back()->setObjectName(QStringLiteral("sensor-") + p);
        }
    }
}

GasMonitor::~GasMonitor() {
    stop_.set();
    join(3);
    for (auto& t : threads_)
        if (t->isRunning()) (void)t.release();  // just left running, like a python daemon thread
}

void GasMonitor::start() {
    for (auto& t : threads_) t->start();
}

void GasMonitor::join(double seconds) {
    for (auto& t : threads_)
        if (t->isRunning()) t->wait(static_cast<unsigned long>(seconds * 1000));
}

void GasMonitor::requestRescan() { rescan_.set(); }

bool GasMonitor::isSgpTelemetry(const QString& line) {
    const Readings values = parseSensorLine(line);
    if (values.count(QStringLiteral("DELTA")) && values.count(QStringLiteral("RAW")) &&
        values.count(QStringLiteral("BASE")))
        return true;
    const qsizetype sep = line.indexOf(QLatin1Char(':'));
    const QString prefix = sep < 0 ? line : line.left(sep);
    if (sep >= 0 && (prefix == QLatin1String("WARMUP") || prefix == QLatin1String("BASELINE"))) {
        bool ok = false;
        const double value = line.mid(sep + 1).trimmed().toDouble(&ok);
        return ok && std::isfinite(value);
    }
    return startsWithAny(line, {"BASELINE_PROGRESS:", "ERROR: SGP40", "STATUS: keep shelf empty"});
}

void GasMonitor::set(const QString& name, const QString& state, const std::optional<QString>& status) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!state.isEmpty()) state_[name] = state;
    if (status) status_[name] = *status;
}

void GasMonitor::discover() {
    const Config& c = config();
    while (!stop_.isSet()) {
        rescan_.clear();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sgpPort_.clear();
            samples_.clear();
        }
        try {
            QStringList candidates;
            for (const QSerialPortInfo& info : QSerialPortInfo::availablePorts()) {
                const QString device = info.portName().toUpper();
                const QString description = info.description().toLower();
                const bool usbLike = info.hasVendorIdentifier() || description.contains(QLatin1String("usb")) ||
                                     description.contains(QLatin1String("cp210")) ||
                                     description.contains(QLatin1String("ch340")) ||
                                     description.contains(QLatin1String("esp32"));
                if (device != c.mqSerialPort && usbLike) candidates << device;
            }
            terminalStatus(QStringLiteral("SENSOR"),
                           QStringLiteral("Searching USB serial ports: ") +
                               (candidates.isEmpty() ? QStringLiteral("none connected")
                                                     : QLatin1Char('[') + candidates.join(QStringLiteral(", ")) +
                                                           QLatin1Char(']')));
            for (const QString& name : candidates) {
                if (stop_.isSet() || rescan_.isSet()) break;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    status_[name] = QStringLiteral("probing");
                    state_[name] = QStringLiteral("CONNECTING");
                    lastDeltaAt_[name] = std::nullopt;
                }
                run(name, true);
                std::lock_guard<std::mutex> lock(mutex_);
                sgpPort_.clear();
                samples_.clear();
            }
        } catch (const std::exception& e) {
            tryWriteErrorLog(QStringLiteral("Sensor discovery\n") + QString::fromUtf8(e.what()));
        }
        stop_.wait(3);
    }
}

void GasMonitor::run(const QString& name, bool probe) {
    const Config& c = config();
    const QString component = QStringLiteral("SENSOR ") + name;
    QString loggedError;
    while (!stop_.isSet()) {
        try {
            set(name, QStringLiteral("CONNECTING"));
            terminalStatus(component, QStringLiteral("Opening serial port at %1 baud").arg(c.esp32Baudrate));
            QSerialPort port;
            port.setPortName(name);
            port.setBaudRate(c.esp32Baudrate);
            port.setDataBits(QSerialPort::Data8);
            port.setParity(QSerialPort::NoParity);
            port.setStopBits(QSerialPort::OneStop);
            port.setFlowControl(QSerialPort::NoFlowControl);
            if (!port.open(QIODevice::ReadOnly)) throw SerialError(port.errorString().toStdString());
            port.setDataTerminalReady(true);  // same line states as pyserial
            port.setRequestToSend(true);
            LineReader reader(port);
            loggedError.clear();
            set(name, QStringLiteral("CONNECTED"), QStringLiteral("connected, awaiting telemetry"));
            terminalStatus(component, QStringLiteral("CONNECTED; waiting for ESP32 telemetry"));
            double lastReport = monotonic() - 2;
            QString lastLine = QStringLiteral("(no serial data received)");
            bool identified = !probe;
            double lastReceived = monotonic();
            const double probeStarted = lastReceived;
            while (!stop_.isSet()) {
                // long / partial / garbled lines just give no readings
                const QString line = reader.readLine();
                const double now = monotonic();
                if (rescan_.isSet()) {
                    if (!probe) rescan_.clear();
                    break;
                }
                if (!line.isEmpty()) lastReceived = now;
                if (probe && !identified) {
                    // show what the port is printing (calibration screen + log), makes a wrong sketch
                    // or baud rate obvious
                    if (!line.isEmpty()) {
                        lastLine = line.left(120);
                        std::lock_guard<std::mutex> lock(mutex_);
                        status_[name] = QStringLiteral("says: ") + lastLine;
                    }
                    if (isSgpTelemetry(line)) {
                        identified = true;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            sgpPort_ = name;
                            samples_.clear();
                        }
                        terminalStatus(component, QStringLiteral("Identified SGP40 telemetry"));
                    } else if (now - probeStarted >= kProbeSeconds) {
                        // firmware is quiet ~10 s while it measures the baseline, wait longer than that
                        const QString heard = lastLine.startsWith(QLatin1Char('(')) ? QStringLiteral("nothing")
                                                                                   : QLatin1Char('\'') + lastLine + QLatin1Char('\'');
                        terminalStatus(component, QStringLiteral("No SGP40 telemetry in %1 s (heard: %2). Expected lines "
                                                                 "like 'DELTA:12.0 RAW:31000 BASE:31012.0'.")
                                                      .arg(kProbeSeconds)
                                                      .arg(heard));
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            status_[name] = heard == QLatin1String("nothing")
                                                ? QStringLiteral("no data (check USB CDC On Boot / firmware)")
                                                : QStringLiteral("not SmartShelf firmware: ") + lastLine;
                            state_[name] = QStringLiteral("UNKNOWN_DEVICE");
                        }
                        return;
                    } else {
                        continue;
                    }
                }
                if (probe && now - lastReceived > 60) {
                    terminalStatus(component, QStringLiteral("Silent for 60s; searching again"));
                    return;
                }
                QString state;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!line.isEmpty()) {
                        lastLine = line.left(120);
                        status_[name] = lastLine;
                        const QString upper = line.toUpper();
                        const Readings readings = parseSensorLine(line);
                        if (startsWithAny(upper, {"WARMUP", "REZERO", "BASELINE"}))
                            state_[name] = QStringLiteral("WARMING_UP");
                        else if (upper.startsWith(QLatin1String("ERROR")))
                            state_[name] = QStringLiteral("ERROR");
                        if (readings.count(QStringLiteral("DELTA"))) {  // 0.0 is a valid reading
                            lastDeltaAt_[name] = now;
                            state_[name] = QStringLiteral("READY");
                        }
                        if (!readings.empty()) {
                            samples_.push_back({now, name, readings});
                            if (samples_.size() > 128) samples_.pop_front();
                        }
                    }
                    const auto seen = lastDeltaAt_[name];
                    if (seen && now - *seen > c.gasWindowSeconds && state_[name] == QLatin1String("READY"))
                        state_[name] = QStringLiteral("STALE");
                    state = state_[name];
                }
                if (now - lastReport >= 2) {
                    std::optional<double> seen;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        seen = lastDeltaAt_[name];
                    }
                    const QString age = seen ? QStringLiteral(", last DELTA %1s ago").arg(fixed(now - *seen, 1))
                                             : QString();
                    terminalStatus(component, QStringLiteral("%1%2; latest serial='%3'").arg(state, age, lastLine));
                    lastReport = now;
                }
            }
            if (probe) return;
        } catch (const std::exception& e) {
            const QString message = QString::fromUtf8(e.what());
            if (message != loggedError) {
                tryWriteErrorLog(component + QLatin1Char('\n') + message);
                loggedError = message;
            }
            set(name, QStringLiteral("DISCONNECTED"), message);
            terminalStatus(component, QStringLiteral("DISCONNECTED: %1; retrying in 3s. Close other serial "
                                                     "monitors using this port.")
                                          .arg(message));
            if (probe) return;
            stop_.wait(3);
        }
    }
}

GasSnapshot GasMonitor::snapshot() {
    const Config& c = config();
    const double now = monotonic();
    const double cutoff = now - c.gasWindowSeconds;
    std::lock_guard<std::mutex> lock(mutex_);
    while (!samples_.empty() && samples_.front().stamp < cutoff) samples_.pop_front();
    GasSnapshot s;
    std::optional<double> newest;
    std::vector<double> deltas;
    for (const Sample& sample : samples_) {
        for (const auto& [k, v] : sample.readings) s.readings[k] = v;
        const auto delta = sample.readings.find(QStringLiteral("DELTA"));
        if (delta != sample.readings.end() && (!c.sgpAutoDetect || sample.port == sgpPort_)) {
            deltas.push_back(delta->second);
            newest = sample.stamp;
        }
    }
    if (newest) s.deltaAgeS = std::round((now - *newest) * 100) / 100;
    s.deltaSamples = static_cast<int>(deltas.size());
    if (!deltas.empty()) {
        s.deltaRawPeak = *std::max_element(deltas.begin(), deltas.end());
        // Rolling median: a hand or a puff of sanitizer next to the sensor lasts a second or two,
        // ethanol from the fruit stays. Fewer samples than the width: one median of all of them.
        const size_t width = std::min<size_t>(static_cast<size_t>(std::max(1, c.gasSpikeSamples)), deltas.size());
        std::vector<double> filtered;
        for (size_t end = width; end <= deltas.size(); ++end) {
            std::vector<double> part(deltas.begin() + static_cast<std::ptrdiff_t>(end - width),
                                     deltas.begin() + static_cast<std::ptrdiff_t>(end));
            std::nth_element(part.begin(), part.begin() + static_cast<std::ptrdiff_t>(width / 2), part.end());
            filtered.push_back(part[width / 2]);
        }
        // Readings far above anything a fruit gives: only count what came after the air cleared.
        size_t start = 0;
        if (c.gasMaxTicks > 0) {
            for (size_t i = 0; i < filtered.size(); ++i)
                if (filtered[i] > c.gasMaxTicks) {
                    s.disturbed = true;
                    start = i + 1;
                }
        }
        s.settled = !s.disturbed || filtered.size() - start >= width;
        if (!s.disturbed) {
            s.deltaPeak = *std::max_element(filtered.begin(), filtered.end());
        } else if (s.settled) {
            // the fading tail of a sanitizer puff can stay above the "strong" band for a few
            // seconds: take the lowest of the latest values, which still holds the fruit's own level
            s.deltaPeak = *std::min_element(filtered.end() - static_cast<std::ptrdiff_t>(width), filtered.end());
        } else {
            // still disturbed: send the high value, the server ignores it and grades on the photos
            s.deltaPeak = *std::max_element(filtered.begin(), filtered.end());
        }
    }
    s.sgp40Port = sgpPort_;
    s.sgp40State = sgpPort_.isEmpty() ? QStringLiteral("SEARCHING")
                                      : state_.value(sgpPort_, QStringLiteral("CONNECTING"));
    s.portStatus = status_;
    s.portState = state_;
    return s;
}

}  // namespace smartshelf
