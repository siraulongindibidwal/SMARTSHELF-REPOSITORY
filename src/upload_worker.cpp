#include "upload_worker.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QUrlQuery>

#include <algorithm>
#include <cmath>
#include <optional>

namespace smartshelf {

namespace {

const QStringList kRetryableStates = {QStringLiteral("pending"), QStringLiteral("unconfirmed"),
                                      QStringLiteral("retry_wait")};
const QStringList kReplyFields = {QStringLiteral("request_id"), QStringLiteral("fruit"), QStringLiteral("visual_score"),
                                  QStringLiteral("mlr"),        QStringLiteral("mlr_error"), QStringLiteral("firebase"),
                                  QStringLiteral("duplicate"),  QStringLiteral("previews"),
                                  QStringLiteral("processing_ms"), QStringLiteral("received")};

// no point retrying: bad credential, bad request, server config
struct PermanentUploadError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// retry later: server busy/down, garbled reply
struct TransientUploadError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

QString stateOf(const QJsonObject& meta) {
    return meta.value(QStringLiteral("upload")).toObject().value(QStringLiteral("state")).toString();
}

// python str(float) style ("12.0" not "12")
QString pyNumber(const QJsonValue& v) {
    const double d = v.toDouble();
    QString s = QString::number(d, 'g', QLocale::FloatingPointShortest);
    if (!s.contains(QLatin1Char('.')) && !s.contains(QLatin1Char('e')) && !s.contains(QLatin1String("inf")) &&
        !s.contains(QLatin1String("nan")))
        s += QStringLiteral(".0");
    return s;
}

QString shortError(const std::exception& e) { return QString::fromUtf8(e.what()); }

}  // namespace

UploadWorker::UploadWorker(Event& stop) : stop_(stop) {
    thread_.reset(QThread::create([this] { run(); }));
    thread_->setObjectName(QStringLiteral("upload-worker"));
}

UploadWorker::~UploadWorker() {
    // a still running upload thread only gets abandoned at exit (see main)
    if (thread_ && thread_->isRunning()) {
        stop_.set();
        wake_.set();
        thread_->wait(2000);
    }
    if (thread_ && thread_->isRunning()) (void)thread_.release();
}

void UploadWorker::start() { thread_->start(); }
bool UploadWorker::isRunning() const { return thread_->isRunning(); }
void UploadWorker::wait(double seconds) { thread_->wait(static_cast<unsigned long>(seconds * 1000)); }

int UploadWorker::pendingCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    int total = 0;
    for (const QString& s : kRetryableStates + QStringList{QStringLiteral("uploading")}) {
        const auto it = counts_.find(s);
        if (it != counts_.end()) total += it->second;
    }
    return total;
}

QString UploadWorker::summary() const {
    std::map<QString, int> c;
    QString current, last;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        c = counts_;
        current = current_;
        last = lastResult_;
    }
    auto count = [&](const char* k) {
        const auto it = c.find(QLatin1String(k));
        return it == c.end() ? 0 : it->second;
    };
    const int waiting = count("pending") + count("retry_wait");
    return QStringLiteral("Upload: %1 | %2 pending, %3 unconfirmed, %4 failed | last: %5")
        .arg(current.isEmpty() ? QStringLiteral("idle") : QStringLiteral("sending ") + current.right(8))
        .arg(waiting)
        .arg(count("unconfirmed"))
        .arg(count("failed"))
        .arg(last);
}

void UploadWorker::request(const QString& action) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        actions_.push_back(action);
    }
    wake_.set();
}

void UploadWorker::notify() { wake_.set(); }

std::vector<UploadWorker::Batch> UploadWorker::batches() {
    std::vector<Batch> found;
    const QDir root(config().localSaveDirectory);
    if (!root.exists()) {
        terminalStatus(QStringLiteral("UPLOAD"), QStringLiteral("Cannot read %1: folder missing").arg(root.path()));
        return found;
    }
    for (const QString& name : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QString folder = root.filePath(name);
        try {
            QJsonObject meta = readJson(QDir(folder).filePath(QStringLiteral("metadata.json")));
            if (meta.value(QStringLiteral("upload")).isObject()) found.push_back({folder, std::move(meta)});
        } catch (const std::exception&) {
        }
    }
    std::stable_sort(found.begin(), found.end(), [](const Batch& a, const Batch& b) {
        return a.meta.value(QStringLiteral("captured_at")).toDouble(0) <
               b.meta.value(QStringLiteral("captured_at")).toDouble(0);
    });
    return found;
}

static void saveBatch(const QString& folder, const QJsonObject& meta) {
    writeJsonAtomic(QDir(folder).filePath(QStringLiteral("metadata.json")), meta);
}

void UploadWorker::run() {
    QNetworkAccessManager nam;  // reused connection, owned by this thread
    nam_ = &nam;
    // anything left "uploading" after a crash/close may or may not have reached the
    // server, so mark it unconfirmed and resend (server dedups by batch_id)
    for (Batch& b : batches()) {
        if (stateOf(b.meta) != QLatin1String("uploading")) continue;
        QJsonObject up = b.meta.value(QStringLiteral("upload")).toObject();
        up[QStringLiteral("state")] = QStringLiteral("unconfirmed");
        up[QStringLiteral("next_attempt_at")] = 0;
        up[QStringLiteral("last_error")] = QStringLiteral("app closed during upload; result not confirmed");
        b.meta[QStringLiteral("upload")] = up;
        try {
            saveBatch(b.folder, b.meta);
        } catch (const std::exception&) {
        }
    }
    while (!stop_.isSet()) {
        try {
            applyActions();
            std::vector<Batch> all = batches();
            std::map<QString, int> counts;
            for (const Batch& b : all) counts[stateOf(b.meta)] += 1;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                counts_ = counts;
            }
            const double now = wallTime();
            std::optional<Batch> due;
            for (Batch& b : all) {
                const QJsonObject up = b.meta.value(QStringLiteral("upload")).toObject();
                if (kRetryableStates.contains(up.value(QStringLiteral("state")).toString()) &&
                    up.value(QStringLiteral("next_attempt_at")).toDouble(0) <= now) {
                    due = std::move(b);
                    break;
                }
            }
            if (config().enableUpload && due) {
                process(std::move(*due));
                continue;
            }
            wake_.wait(5);
            wake_.clear();
        } catch (const std::exception& e) {  // worker has to keep running
            tryWriteErrorLog(QStringLiteral("Upload worker\n") + shortError(e));
            stop_.wait(5);
        }
    }
    nam_ = nullptr;
}

void UploadWorker::applyActions() {
    for (;;) {
        QString action;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (actions_.empty()) return;
            action = actions_.front();
            actions_.pop_front();
        }
        int changed = 0;
        for (Batch& b : batches()) {
            QJsonObject up = b.meta.value(QStringLiteral("upload")).toObject();
            const QString state = up.value(QStringLiteral("state")).toString();
            if (action == QLatin1String("retry") &&
                (state == QLatin1String("failed") || state == QLatin1String("unconfirmed") ||
                 state == QLatin1String("retry_wait"))) {
                up[QStringLiteral("state")] = QStringLiteral("pending");
                up[QStringLiteral("next_attempt_at")] = 0;
                up[QStringLiteral("attempts")] = 0;
            } else if (action == QLatin1String("cancel") && kRetryableStates.contains(state)) {
                // if it was unconfirmed, Modal may have processed it already
                up[QStringLiteral("state")] = QStringLiteral("cancelled");
            } else {
                continue;
            }
            b.meta[QStringLiteral("upload")] = up;
            try {
                saveBatch(b.folder, b.meta);
                ++changed;
            } catch (const std::exception& e) {
                terminalStatus(QStringLiteral("UPLOAD"),
                               QStringLiteral("Cannot update %1: %2").arg(QFileInfo(b.folder).fileName(), shortError(e)));
            }
        }
        terminalStatus(QStringLiteral("UPLOAD"), QStringLiteral("%1: %2 batch(es) updated").arg(action).arg(changed));
    }
}

void UploadWorker::process(Batch batch) {
    const Config& c = config();
    QJsonObject& meta = batch.meta;
    QJsonObject up = meta.value(QStringLiteral("upload")).toObject();
    const QString batchId = meta.value(QStringLiteral("id")).toString();
    const int attempts = up.value(QStringLiteral("attempts")).toInt(0) + 1;
    up[QStringLiteral("attempts")] = attempts;
    up[QStringLiteral("state")] = QStringLiteral("uploading");
    up[QStringLiteral("last_attempt_at")] = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
    meta[QStringLiteral("upload")] = up;
    saveBatch(batch.folder, meta);  // save before sending, a crash leaves it "uploading" -> unconfirmed
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current_ = batchId;
    }
    const double started = monotonic();
    QString state = QStringLiteral("failed");
    QString error;
    bool hasError = false, retry = false;
    std::optional<QJsonObject> reply;
    auto fail = [&](const QString& s, const QString& e, bool r) {
        state = s;
        error = e;
        hasError = true;
        retry = r;
    };
    try {
        if (meta.value(QStringLiteral("capture_mode")).toString() == QLatin1String("three_angle")) {
            reply = sendFull(batch);
            // result of a full three-angle reply
            const QJsonObject firebase = reply->value(QStringLiteral("firebase")).toObject();
            if (reply->value(QStringLiteral("mlr")).isNull() || reply->value(QStringLiteral("mlr")).isUndefined()) {
                QJsonValue why = reply->value(QStringLiteral("mlr_error"));
                if (why.isNull() || why.isUndefined() || why.toString().isEmpty()) why = reply->value(QStringLiteral("error"));
                throw PermanentUploadError(
                    ("not graded: " + (why.isString() ? why.toString() : QStringLiteral("None"))).toStdString());
            }
            if (firebase.value(QStringLiteral("published")).toBool() && firebase.value(QStringLiteral("saved")).toBool()) {
                state = QStringLiteral("published");
            } else {
                QString e = firebase.value(QStringLiteral("error")).toString();
                if (e.isEmpty()) e = QStringLiteral("server did not confirm publication");
                const QString lower = e.toLower();
                if (lower.contains(QLatin1String("token")) || lower.contains(QLatin1String("credential")) ||
                    lower.contains(QLatin1String("not set")))
                    fail(QStringLiteral("failed"), e, false);  // fix the credential, then press R
                else
                    fail(QStringLiteral("retry_wait"), e, true);  // same batch_id -> no duplicates
            }
        } else {
            reply = sendPreviews(batch);
            state = QStringLiteral("preview_done");
        }
    } catch (const ConnectTimeoutError&) {
        fail(QStringLiteral("retry_wait"), QStringLiteral("could not connect to Modal (not sent)"), true);
    } catch (const ReadTimeoutError&) {
        fail(QStringLiteral("unconfirmed"),
             QStringLiteral("no reply within %1s; Modal may still have processed it -- will resend with the same "
                            "batch_id")
                 .arg(c.uploadReadTimeout),
             true);
    } catch (const NetworkError& e) {
        fail(QStringLiteral("retry_wait"), QStringLiteral("network error (%1)").arg(shortError(e)), true);
    } catch (const TransientUploadError& e) {
        fail(QStringLiteral("retry_wait"), shortError(e), true);
    } catch (const PermanentUploadError& e) {
        fail(QStringLiteral("failed"), shortError(e), false);
    } catch (const std::exception& e) {  // never leave a batch stuck in "uploading"
        tryWriteErrorLog(QStringLiteral("Upload of %1\n%2").arg(batchId, shortError(e)));
        fail(QStringLiteral("failed"), QStringLiteral("unexpected error: %1").arg(shortError(e)), false);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current_.clear();
    }
    if (retry && attempts >= c.uploadMaxAttempts) {
        state = QStringLiteral("failed");
        retry = false;
        error = QStringLiteral("%1 -- gave up after %2 attempts (press R to retry)").arg(error).arg(attempts);
    }
    const double duration = std::round((monotonic() - started) * 10) / 10;
    up[QStringLiteral("state")] = state;
    up[QStringLiteral("last_error")] = hasError ? QJsonValue(error) : QJsonValue();
    up[QStringLiteral("last_duration_s")] = duration;
    if (retry) {
        const double delay =
            std::min(c.uploadRetryMaxSeconds, c.uploadRetryBaseSeconds * std::pow(2.0, attempts - 1));
        up[QStringLiteral("next_attempt_at")] = wallTime() + delay;
        error = QStringLiteral("%1; retry in %2s").arg(error, fixed(delay, 0));
    }
    if (reply) {
        QJsonObject response;
        for (const QString& k : kReplyFields)
            if (reply->contains(k)) response.insert(k, reply->value(k));
        up[QStringLiteral("response")] = response;
    }
    meta[QStringLiteral("upload")] = up;
    saveBatch(batch.folder, meta);
    QString result = state.toUpper() + (hasError ? QStringLiteral(" (%1)").arg(error) : QString());
    if (state == QLatin1String("published") && reply && reply->value(QStringLiteral("mlr")).isObject()) {
        const QJsonValue cls = reply->value(QStringLiteral("mlr")).toObject().value(QStringLiteral("classification"));
        result = QStringLiteral("PUBLISHED %1 = %2")
                     .arg(meta.value(QStringLiteral("label")).toString().toUpper(),
                          cls.toVariant().toString());
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lastResult_ = (batchId.right(8) + QLatin1Char(' ') + result).left(140);
    }
    terminalStatus(QStringLiteral("UPLOAD"),
                   QStringLiteral("[%1] %2 (attempt %3, %4s)").arg(batchId, result).arg(attempts).arg(duration));
}

QJsonObject UploadWorker::post(const QString& route, const QString& folder, const QJsonObject& crops,
                               const QString& label, const std::vector<std::pair<QString, QString>>& params,
                               const Headers& headers, const QString& batchId) {
    const Config& c = config();
    auto* multipart = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    for (auto it = crops.begin(); it != crops.end(); ++it) {
        auto* file = new QFile(QDir(folder).filePath(it.value().toString()), multipart);
        if (!file->open(QIODevice::ReadOnly)) {
            const QString message = QStringLiteral("cannot open %1: %2").arg(file->fileName(), file->errorString());
            delete multipart;
            throw std::runtime_error(message.toStdString());
        }
        QHttpPart part;
        part.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("image/png"));
        part.setHeader(QNetworkRequest::ContentDispositionHeader,
                       QStringLiteral("form-data; name=\"%1\"; filename=\"%2_%1.png\"").arg(it.key(), label));
        part.setBodyDevice(file);
        multipart->append(part);
    }
    QString gas = QStringLiteral("omitted"), publish;
    QUrlQuery query;
    for (const auto& [k, v] : params) {
        query.addQueryItem(k, v);
        if (k == QLatin1String("gas_ticks")) gas = v;
        if (k == QLatin1String("publish")) publish = v;
    }
    terminalStatus(QStringLiteral("UPLOAD"),
                   QStringLiteral("[%1] SENDING %2 image(s) to %3; fruit=%4; SGP40 DELTA=%5; publish=%6")
                       .arg(batchId)
                       .arg(crops.size())
                       .arg(route, label, gas, publish));
    QString base = c.modalWebUrl;
    while (base.endsWith(QLatin1Char('/'))) base.chop(1);
    QUrl url(base + route);
    url.setQuery(query);
    const double started = monotonic();
    const HttpResponse response =
        httpRequest(*nam_, "POST", url, headers, multipart, c.uploadConnectTimeout, c.uploadReadTimeout);
    const int code = response.status;
    terminalStatus(QStringLiteral("UPLOAD"),
                   QStringLiteral("[%1] HTTP %2 after %3s").arg(batchId).arg(code).arg(fixed(monotonic() - started, 1)));
    const QString text = QString::fromUtf8(response.body);
    if (code == 408 || code == 425 || code == 429 || code >= 500)
        throw TransientUploadError(QStringLiteral("HTTP %1: %2").arg(code).arg(text.left(300)).toStdString());
    if (response.isRedirect || code >= 400)
        throw PermanentUploadError(QStringLiteral("HTTP %1: %2").arg(code).arg(text.left(500)).toStdString());
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(response.body, &error);
    if (error.error != QJsonParseError::NoError) throw TransientUploadError("reply was not valid JSON");
    if (!doc.isObject()) throw PermanentUploadError("unexpected reply format");
    return doc.object();
}

QJsonObject UploadWorker::sendFull(const Batch& batch) {
    const QJsonObject& meta = batch.meta;
    const QString token = publishToken().first;
    if (token.isEmpty())
        throw PermanentUploadError(QStringLiteral("no publish token -- put it in %1 beside the app (or set "
                                                  "SMARTSHELF_PUBLISH_TOKEN), then press R")
                                       .arg(QFileInfo(publishTokenFile()).fileName())
                                       .toStdString());
    const QJsonValue gas = meta.value(QStringLiteral("gas_ticks"));
    if (!gas.isDouble())  // don't substitute zero or a newer reading
        throw PermanentUploadError("batch has no SGP40 reading");
    const QString label = meta.value(QStringLiteral("label")).toString();
    const QString batchId = meta.value(QStringLiteral("id")).toString();
    const QString gasText = pyNumber(gas);
    const QString capturedMs = QString::number(meta.value(QStringLiteral("captured_at_ms")).toInteger());
    const std::vector<std::pair<QString, QString>> params = {
        {QStringLiteral("fruit"), label},          {QStringLiteral("gas_ticks"), gasText},
        {QStringLiteral("publish"), QStringLiteral("true")}, {QStringLiteral("include_images"), QStringLiteral("false")},
        {QStringLiteral("batch_id"), batchId},     {QStringLiteral("captured_at"), capturedMs}};
    const Headers headers = {{"X-Fruit-Type", label.toUtf8()},
                             {"X-Gas-Ticks", gasText.toUtf8()},
                             {"X-SmartShelf-Batch-Id", batchId.toUtf8()},
                             {"X-SmartShelf-Publish-Token", token.toUtf8()}};
    return post(QStringLiteral("/predict_angles"), batch.folder, meta.value(QStringLiteral("crops")).toObject(), label,
                params, headers, batchId);
}

QJsonObject UploadWorker::sendPreviews(const Batch& batch) {
    const QJsonObject& meta = batch.meta;
    const QJsonObject crops = meta.value(QStringLiteral("crops")).toObject();
    const QJsonObject angles = meta.value(QStringLiteral("angles")).toObject();
    QJsonObject scores;
    for (auto it = crops.begin(); it != crops.end(); ++it) {
        const QJsonObject angle = angles.value(it.key()).toObject();
        const QString label = angle.contains(QStringLiteral("label")) ? angle.value(QStringLiteral("label")).toString()
                                                                      : meta.value(QStringLiteral("label")).toString();
        const QJsonObject reply = post(QStringLiteral("/predict"), batch.folder, QJsonObject{{it.key(), it.value()}},
                                       label,
                                       {{QStringLiteral("fruit"), label},
                                        {QStringLiteral("publish"), QStringLiteral("false")},
                                        {QStringLiteral("include_images"), QStringLiteral("false")}},
                                       {{"X-Fruit-Type", label.toUtf8()}}, meta.value(QStringLiteral("id")).toString());
        const QJsonValue score = reply.value(QStringLiteral("visual_score"));
        if (score.isNull() || score.isUndefined())
            throw PermanentUploadError(
                QStringLiteral("no visual score for %1: %2")
                    .arg(it.key(), QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact)).left(300))
                    .toStdString());
        scores.insert(it.key(), score);
    }
    return QJsonObject{{QStringLiteral("previews"), scores}};
}

namespace {
std::mutex g_setupMutex;
UploadSetupStatus g_setup;
void setSetup(const UploadSetupStatus& s) {
    std::lock_guard<std::mutex> lock(g_setupMutex);
    g_setup = s;
}
}  // namespace

UploadSetupStatus uploadSetupStatus() {
    std::lock_guard<std::mutex> lock(g_setupMutex);
    return g_setup;
}

void checkUploadSetup() {
    const Config& c = config();
    UploadSetupStatus status;
    status.enabled = c.enableUpload;
    status.tokenFound = !publishToken().first.isEmpty();
    if (!c.enableUpload) {
        terminalStatus(QStringLiteral("SETUP"),
                       QStringLiteral("Uploads are DISABLED (ENABLE_UPLOAD=false in smartshelf_config.json)"));
        status.checked = true;
        status.message = QStringLiteral("uploads disabled");
        setSetup(status);
        return;
    }
    const auto [token, where] = publishToken();
    terminalStatus(QStringLiteral("SETUP"), QStringLiteral("Modal URL: ") + c.modalWebUrl);
    const QString tokenStatus =
        !token.isEmpty() ? QStringLiteral("found in ") + where
                         : QStringLiteral("MISSING -- scans will NOT be uploaded. Put it in %1 or set "
                                          "SMARTSHELF_PUBLISH_TOKEN")
                               .arg(publishTokenFile());
    terminalStatus(QStringLiteral("SETUP"), QStringLiteral("Publish token: ") + tokenStatus);
    try {
        QNetworkAccessManager nam;
        QString base = c.modalWebUrl;
        while (base.endsWith(QLatin1Char('/'))) base.chop(1);
        const HttpResponse response = httpRequest(nam, "GET", QUrl(base + QStringLiteral("/info")), {}, nullptr, 10, 120);
        if (response.status >= 300) throw std::runtime_error("HTTP " + std::to_string(response.status));
        const QJsonObject info = QJsonDocument::fromJson(response.body).object();
        const QJsonValue configured = info.value(QStringLiteral("publication_token_configured"));
        auto show = [](const QJsonValue& v) {
            if (v.isBool()) return v.toBool() ? QStringLiteral("True") : QStringLiteral("False");
            if (v.isNull() || v.isUndefined()) return QStringLiteral("None");
            return v.toVariant().toString();
        };
        terminalStatus(QStringLiteral("SETUP"),
                       QStringLiteral("Modal server reachable; firebase_ready=%1; server token configured=%2")
                           .arg(show(info.value(QStringLiteral("firebase_ready"))),
                                configured.isNull() || configured.isUndefined() ? QStringLiteral("n/a (older server)")
                                                                                : show(configured)));
        status.reachable = true;
        status.message = QStringLiteral("reachable");
    } catch (const std::exception& e) {  // diagnostic only
        terminalStatus(QStringLiteral("SETUP"), QStringLiteral("Modal server NOT reachable: ") + shortError(e));
        status.message = shortError(e);
    }
    status.checked = true;
    setSetup(status);
}

}  // namespace smartshelf
