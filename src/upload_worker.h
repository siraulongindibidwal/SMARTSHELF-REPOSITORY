// upload state of each batch (metadata.json "upload" block):
//   pending      saved, not sent yet
//   uploading    in progress (turns into unconfirmed after a crash/close)
//   unconfirmed  sent but no reply in time, Modal may have processed it anyway.
//                resent with the same batch_id, server dedups
//   retry_wait   network error / HTTP 5xx / 429, retried with backoff
//   published    graded and on the website
//   graded       graded, not published (see last_error)
//   preview_done preview scores only (less than 3 cameras)
//   failed       permanent error or out of attempts, press R to retry
//   cancelled    cancelled with X
//   needs_sensor no fresh SGP40 reading at capture, never sent (recapture)
//   disabled     uploads off in the config
#pragma once

#include "common.h"
#include "http.h"

#include <QJsonObject>
#include <QThread>

#include <deque>
#include <map>
#include <memory>
#include <mutex>

class QNetworkAccessManager;

namespace smartshelf {

// sends saved batches to Modal one at a time, oldest first, separate from capture so a
// slow or offline server never blocks previews, sensors or the next scan. the queue is just
// the batch folders on disk, so pending uploads survive restarts. retries reuse the batch's
// own sensor reading and batch_id, never a newer reading
class UploadWorker {
public:
    explicit UploadWorker(Event& stop);
    ~UploadWorker();

    void start();
    bool isRunning() const;
    void wait(double seconds);

    int pendingCount() const;
    QString summary() const;
    void request(const QString& action);  // "retry" / "cancel"
    void notify();

private:
    struct Batch {
        QString folder;
        QJsonObject meta;
    };

    void run();
    std::vector<Batch> batches();
    void applyActions();
    void process(Batch batch);
    QJsonObject post(const QString& route, const QString& folder, const QJsonObject& crops, const QString& label,
                     const std::vector<std::pair<QString, QString>>& params, const Headers& headers,
                     const QString& batchId);
    QJsonObject sendFull(const Batch& batch);
    QJsonObject sendPreviews(const Batch& batch);

    Event& stop_;
    Event wake_;
    mutable std::mutex mutex_;
    std::deque<QString> actions_;
    std::map<QString, int> counts_;
    QString current_;
    QString lastResult_ = QStringLiteral("no uploads yet");
    std::unique_ptr<QThread> thread_;
    QNetworkAccessManager* nam_ = nullptr;  // made inside the worker thread
};

// startup check so setup problems show up in the console right away.
// runs in the background, first request can take ~70 s while Modal cold starts
void checkUploadSetup();

struct UploadSetupStatus {
    bool checked = false;  // /info check done
    bool enabled = true;   // ENABLE_UPLOAD
    bool tokenFound = false;
    bool reachable = false;
    QString message;
};
UploadSetupStatus uploadSetupStatus();

}  // namespace smartshelf
