#include "http.h"

#include "common.h"

#include <QEventLoop>
#include <QHttpMultiPart>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>

#include <memory>

namespace smartshelf {

HttpResponse httpRequest(QNetworkAccessManager& nam, const QByteArray& verb, const QUrl& url,
                         const Headers& headers, QHttpMultiPart* multipart, double connectTimeout,
                         double readTimeout) {
    std::unique_ptr<QHttpMultiPart> ownedMultipart(multipart);
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setHeader(QNetworkRequest::UserAgentHeader, kAppVersion);
    request.setTransferTimeout(0);  // we use our own timers
    for (const auto& [name, value] : headers) request.setRawHeader(name, value);

    QNetworkReply* reply = multipart ? nam.sendCustomRequest(request, verb, multipart)
                                     : nam.sendCustomRequest(request, verb);
    std::unique_ptr<QNetworkReply> owned(reply);
    if (multipart) multipart->setParent(reply);  // lives as long as the reply
    ownedMultipart.release();

    enum class Timeout { None, Connect, Read } timedOut = Timeout::None;
    bool connected = false;
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    auto activity = [&] {
        connected = true;
        timer.start(static_cast<int>(readTimeout * 1000));
    };
    QObject::connect(&timer, &QTimer::timeout, &loop, [&] {
        timedOut = connected ? Timeout::Read : Timeout::Connect;
        reply->abort();
    });
    QObject::connect(reply, &QNetworkReply::uploadProgress, &loop, [&](qint64 sent, qint64) {
        if (sent > 0) activity();
    });
    QObject::connect(reply, &QNetworkReply::downloadProgress, &loop, [&](qint64, qint64) { activity(); });
    QObject::connect(reply, &QNetworkReply::metaDataChanged, &loop, activity);
    QObject::connect(reply, &QNetworkReply::requestSent, &loop, activity);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timer.start(static_cast<int>(connectTimeout * 1000));
    if (!reply->isFinished()) loop.exec();
    timer.stop();

    if (timedOut == Timeout::Connect)
        throw ConnectTimeoutError(QStringLiteral("connect timeout after %1s").arg(connectTimeout).toStdString());
    if (timedOut == Timeout::Read)
        throw ReadTimeoutError(QStringLiteral("read timeout after %1s").arg(readTimeout).toStdString());

    const QVariant status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
    if (!status.isValid())
        throw NetworkError(reply->errorString().toStdString());
    HttpResponse response;
    response.status = status.toInt();
    response.body = reply->readAll();
    const int s = response.status;
    response.isRedirect = reply->hasRawHeader("Location") && (s == 301 || s == 302 || s == 303 || s == 307 || s == 308);
    return response;
}

}  // namespace smartshelf
