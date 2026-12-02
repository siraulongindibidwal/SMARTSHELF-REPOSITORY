// blocking HTTP for the worker threads, basically requests.get/post on QtNetwork
#pragma once

#include <QByteArray>
#include <QList>
#include <QPair>
#include <QString>
#include <QUrl>

#include <stdexcept>

class QHttpMultiPart;
class QNetworkAccessManager;

namespace smartshelf {

// never reached the server, nothing sent
struct ConnectTimeoutError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// sent but no reply in time (server might still have processed it)
struct ReadTimeoutError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// DNS, refused, reset, TLS etc.
struct NetworkError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct HttpResponse {
    int status = 0;
    QByteArray body;
    bool isRedirect = false;
};

using Headers = QList<QPair<QByteArray, QByteArray>>;

// runs a local event loop in the calling thread, nam has to belong to that thread.
// connectTimeout = until the first byte goes out/comes back, readTimeout = longest silence after.
// no redirects. multipart (can be null) is consumed
HttpResponse httpRequest(QNetworkAccessManager& nam, const QByteArray& verb, const QUrl& url,
                         const Headers& headers, QHttpMultiPart* multipart, double connectTimeout,
                         double readTimeout);

}  // namespace smartshelf
