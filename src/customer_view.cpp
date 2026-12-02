#include "customer_view.h"

#include "theme.h"

#include <QDir>
#include <QFile>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>

#include <algorithm>
#include <cmath>

namespace smartshelf {

namespace {

constexpr double kPi = 3.14159265358979323846;

QString pretty(const QString& label) {
    return label.isEmpty() ? QStringLiteral("Fruit") : label.left(1).toUpper() + label.mid(1).toLower();
}

// friendlier text for a rejected scan
QString friendlyError(const QString& error) {
    const QString e = error.toLower();
    if (e.contains(QLatin1String("multiple fruits"))) return QStringLiteral("Please place only one fruit on the tray.");
    if (e.contains(QLatin1String("unknown item")))
        return QStringLiteral("SmartShelf couldn't recognize that item. Please place an avocado or a pear on the tray.");
    if (e.contains(QLatin1String("not supported yet")))
        return QStringLiteral("That fruit isn't supported yet. SmartShelf scans avocados and pears only.");
    if (e.contains(QLatin1String("not recognized clearly")))
        return QStringLiteral("We couldn't recognize the fruit clearly. Make sure it's an avocado or a pear, then try again.");
    if (e.contains(QLatin1String("off-center")))
        return QStringLiteral("The fruit wasn't in the center. Place it inside the circle on the tray and try again.");
    if (e.contains(QLatin1String("no fruit")) || e.contains(QLatin1String("no usable crops")) ||
        e.contains(QLatin1String("empty fruit mask")) || e.contains(QLatin1String("majority")))
        return QStringLiteral("We couldn't see the fruit clearly. Place it in the center of the tray and try again.");
    if (e.contains(QLatin1String("stale")) || e.contains(QLatin1String("camera")))
        return QStringLiteral("The cameras missed that one. Please keep the fruit still and try again.");
    return QStringLiteral("Something went wrong while scanning. Please try again.");
}

// "Fruit Prescription", same advice the website shows (SmartShelf-Web
// src/lib/livePrediction.ts, prescriptionFor). depends on fruit, category and days left
struct Advice {
    QColor color;      // category colour
    QString headline;  // e.g. "Ripe and ready to eat"
    QString detail;
    QString storage;
};

Advice adviceFor(const QString& fruit, const QString& classification, int days, bool consumable) {
    const bool avocado = fruit.compare(QLatin1String("avocado"), Qt::CaseInsensitive) == 0;
    const QString daysText =
        QStringLiteral("%1 %2").arg(days).arg(days == 1 ? QStringLiteral("day") : QStringLiteral("days"));
    const QString c = classification.toLower();
    if (c == QLatin1String("fresh"))
        return {theme::fresh, QStringLiteral("Fresh and firm"),
                days > 0 ? QStringLiteral("Good for about %1. It will soften as it ripens.").arg(daysText)
                         : QStringLiteral("It will soften as it ripens."),
                avocado ? QStringLiteral("Keep at room temperature until it gives a little when pressed, then "
                                         "refrigerate.")
                        : QStringLiteral("Keep at room temperature to ripen. Refrigerate once the top near the stem "
                                         "softens.")};
    if (c == QLatin1String("ripe"))
        return {theme::forest500,
                days > 5 ? QStringLiteral("Ripe, with time to spare") : QStringLiteral("Ripe and ready to eat"),
                days > 5  ? QStringLiteral("Good to eat now and should keep for about %1.").arg(daysText)
                : avocado ? QStringLiteral("Creamy and at its best now.")
                          : QStringLiteral("Sweet, juicy and at its best now."),
                days > 5 ? QStringLiteral("Refrigerate to keep it at its best for longer.")
                         : QStringLiteral("Refrigerate if you won't eat it today.")};
    if (c == QLatin1String("overripe"))
        return {theme::overripe, QStringLiteral("Very ripe, use it soon"),
                (avocado ? QStringLiteral("Very soft and creamy. ") : QStringLiteral("Very soft and extra sweet. ")) +
                    (days >= 2 ? QStringLiteral("Best used within %1.").arg(daysText)
                               : QStringLiteral("Best used within a day.")),
                QStringLiteral("Refrigerate now, or freeze it for later.")};
    if (c == QLatin1String("damaged") && consumable)
        return {theme::spoiled, QStringLiteral("Damaged: consume right away"),
                QStringLiteral("It has damaged spots, a sign that decay may have started on the other side or "
                               "inside."),
                QStringLiteral("Cut away the damaged spots and eat the rest today.")};
    if (c == QLatin1String("damaged") || c == QLatin1String("spoiled"))
        return {theme::spoiled, QStringLiteral("Not good for consumption"),
                QStringLiteral("Clear signs of spoilage were found."),
                QStringLiteral("Do not eat it. Please pick another fruit from the shelf.")};
    return {theme::muted, classification, QString(), QString()};
}

}  // namespace

CustomerView::CustomerView(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    logo_.load(QStringLiteral(":/assets/logo-mark.png"));
    connect(&animation_, &QTimer::timeout, this, [this] {
        phase_ = monotonic();
        if (holdStarted_ >= 0 && phase_ - holdStarted_ >= config().holdToExitSeconds) {
            holdStarted_ = -1;
            emit exitRequested();
        }
        QWidget::update();
    });
    animation_.start(33);
    demo_ = qEnvironmentVariableIntValue("SMARTSHELF_DEMO_STEPS") == 1;
    demoStart_ = monotonic();

    // staff buttons, top right, always shown
    refreshButton_ = new QPushButton(QStringLiteral("↻  Refresh"), this);
    staffButton_ = new QPushButton(QStringLiteral("Calibration  ›"), this);
    for (QPushButton* b : {refreshButton_, staffButton_}) {
        b->setFocusPolicy(Qt::NoFocus);
        b->setCursor(Qt::PointingHandCursor);
    }
    refreshButton_->setToolTip(QStringLiteral("Hard refresh: restart SmartShelf and come back to customer mode"));
    staffButton_->setToolTip(QStringLiteral("Back to the calibration screen (cameras, sensor, settings)"));
    connect(refreshButton_, &QPushButton::clicked, this, &CustomerView::refreshRequested);
    connect(staffButton_, &QPushButton::clicked, this, &CustomerView::exitRequested);
    refreshButton_->setVisible(config().showRefreshButton);
    staffButton_->setVisible(config().showCalibrationButton);
    placeHeaderButtons();

    go(Step::Place);
}

void CustomerView::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    placeHeaderButtons();
}

void CustomerView::placeHeaderButtons() {
    if (!refreshButton_ || !staffButton_) return;
    const double u = ui();
    const QRect logo = logoRect();
    const int h = std::max(36, int(44 * u)), gap = int(10 * u);
    const QFont font = theme::body(std::max(10.0, 13 * u), QFont::Bold);
    // same style as the website pills (outline / solid)
    const QString base = QStringLiteral(
        "QPushButton { border-radius: %1px; padding: 0 %2px; min-height: %3px; max-height: %3px; }")
                             .arg(h / 2).arg(int(18 * u)).arg(h);
    refreshButton_->setStyleSheet(base + QStringLiteral(
        "QPushButton { background: %1; color: %2; border: 1px solid %3; }"
        "QPushButton:pressed { background: %3; }")
                                             .arg(theme::cream50.name(), theme::forest800.name(), theme::forest100.name()));
    staffButton_->setStyleSheet(base + QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; }"
        "QPushButton:pressed { background: %3; }")
                                           .arg(theme::forest700.name(), theme::cream50.name(), theme::forest800.name()));
    for (QPushButton* b : {refreshButton_, staffButton_}) {
        b->setFont(font);
        b->adjustSize();
        b->setFixedHeight(h);
    }
    const int y = logo.top() + int(36 * u) - h / 2;
    int x = width() - int(32 * u) - staffButton_->width();
    staffButton_->move(x, y);
    if (staffButton_->isVisibleTo(this)) x -= gap + refreshButton_->width();
    else x = width() - int(32 * u) - refreshButton_->width();
    refreshButton_->move(x, y);
    staffButton_->raise();
    refreshButton_->raise();
}

void CustomerView::reset(const CustomerInputs& in) {
    seenOutcome_ = in.outcome.seq;  // don't replay the last staff test capture
    seenWarning_ = in.warning.seq;
    label_.clear();
    folder_.clear();
    result_ = {};
    go(Step::Place);
    update(in);
}

void CustomerView::go(Step step) {
    if (step != step_) stepSince_ = monotonic();
    step_ = step;
    detail_.clear();
    switch (step_) {
        case Step::Place:
            title_ = QStringLiteral("Place your fruit");
            subtitle_ = QStringLiteral("Put one avocado or pear in the center of the scanning tray.");
            break;
        case Step::NotSupported:
            title_ = QStringLiteral("Unknown item");
            subtitle_ = QStringLiteral("SmartShelf scans avocados and pears only.");
            break;
        case Step::Center:
            title_ = QStringLiteral("Move your fruit to the center");
            subtitle_ = QStringLiteral("Place it inside the circle in the middle of the tray.");
            break;
        case Step::Hold:
            title_ = QStringLiteral("Hold still");
            subtitle_ = QStringLiteral("Keep your hands away from the tray. Scanning is about to start.");
            break;
        case Step::Scanning:
            title_ = QStringLiteral("Scanning your fruit");
            subtitle_ = QStringLiteral("This takes a few seconds. Please don't touch the tray.");
            break;
        case Step::Remove:
            title_ = QStringLiteral("You may now remove the fruit");
            subtitle_ = QStringLiteral("%1 scanned successfully. Your result is next.").arg(pretty(label_));
            break;
        case Step::Preparing:
            title_ = QStringLiteral("Preparing your result");
            subtitle_ = QStringLiteral("We're checking your %1's freshness. This can take up to a minute.")
                            .arg(pretty(label_).toLower());
            break;
        case Step::Result:
            title_ = QStringLiteral("Scan this QR code to view your result");
            subtitle_ = QStringLiteral("Open your phone's camera and point it at the code.");
            break;
        case Step::Retry:
            title_ = QStringLiteral("Let's try that again");
            break;
        case Step::ResultFailed:
            title_ = QStringLiteral("We couldn't get your result");
            subtitle_ = QStringLiteral("Your scan was saved. Please ask a staff member for help.");
            break;
        case Step::Unavailable:
            title_ = QStringLiteral("Scanner is getting ready");
            subtitle_ = QStringLiteral("Please wait a moment.");
            break;
    }
}

void CustomerView::refreshBatch() {
    cachedUploadState_.clear();
    if (folder_.isEmpty()) return;
    try {
        const QJsonObject meta = readJson(QDir(folder_).filePath(QStringLiteral("metadata.json")));
        const QJsonObject up = meta.value(QStringLiteral("upload")).toObject();
        cachedUploadState_ = up.value(QStringLiteral("state")).toString();
        const QJsonObject mlr =
            up.value(QStringLiteral("response")).toObject().value(QStringLiteral("mlr")).toObject();
        QString cls = mlr.value(QStringLiteral("classification")).toString();
        if (!cls.isEmpty()) {
            // "Spoiled" is the old name for Damaged
            const bool oldSpoiled = cls.compare(QLatin1String("spoiled"), Qt::CaseInsensitive) == 0;
            if (oldSpoiled) cls = QStringLiteral("Damaged");
            const QJsonValue damage = mlr.value(QStringLiteral("damage"));
            result_.valid = true;
            result_.classification = cls;
            result_.days = std::max(0, static_cast<int>(std::lround(mlr.value(QStringLiteral("days_left")).toDouble())));
            result_.consumable = !oldSpoiled && damage.isObject()
                                     ? damage.toObject().value(QStringLiteral("consumable")).toBool(false)
                                     : !oldSpoiled && cls != QLatin1String("Damaged");
        }
    } catch (const std::exception&) {
    }
}

void CustomerView::followScanner(const CustomerInputs& in) {
    const QString& s = in.captureState;
    if (s == QLatin1String("CAPTURING") || s == QLatin1String("PROCESSING")) {
        go(Step::Scanning);
    } else if (s == QLatin1String("STABILIZING")) {
        go(Step::Hold);
    } else if (s == QLatin1String("OFF_CENTER") || s == QLatin1String("CENTERING") ||
               s == QLatin1String("NOT_ALL_CAMERAS")) {
        go(Step::Center);
    } else if (s == QLatin1String("UNKNOWN_ITEM") || s == QLatin1String("UNSUPPORTED_FRUIT") ||
               s == QLatin1String("UNRECOGNIZED")) {
        go(Step::NotSupported);
    } else if (s == QLatin1String("ARMED") || s == QLatin1String("ERROR")) {
        // ERROR goes away by itself after a few secs, so keep showing "place your fruit"
        // instead of a maintenance screen
        go(Step::Place);
    } else if (s == QLatin1String("WAITING_FOR_REMOVAL")) {
        // e.g. after a rejected scan, the fruit has to come off before a retry
        go(Step::Retry);
        subtitle_ = QStringLiteral("Please remove the fruit, then place it again.");
    } else {  // WAITING_FOR_CAMERA, PAUSED, ERROR, worker stopped
        go(Step::Unavailable);
    }
}

void CustomerView::update(const CustomerInputs& in) {
    const double now = monotonic();
    if (demo_) {
        static const Step order[] = {Step::Place, Step::NotSupported, Step::Center, Step::Hold,  Step::Scanning,     Step::Remove,
                                     Step::Result, Step::Retry, Step::ResultFailed, Step::Unavailable};
        constexpr int n = static_cast<int>(sizeof(order) / sizeof(order[0]));
        const int i = static_cast<int>((now - demoStart_) / 4.0) % n;
        label_ = QStringLiteral("pear");
        const double inStep = std::fmod(now - demoStart_, 4.0);
        go(order[i]);
        remaining_ = std::max(0.0, config().captureDelaySeconds - inStep);
        if (step_ == Step::Hold)
            detail_ = QStringLiteral("Scanning in %1").arg(static_cast<int>(std::ceil(*remaining_)));
        if (step_ == Step::Result) {
            const bool ready = inStep > 2.0;
            result_ = ready ? Result{true, QStringLiteral("Ripe"), 6} : Result{};
            subtitle_ = ready ? QStringLiteral("Open your phone's camera and point it at the code.")
                              : QStringLiteral("Your result will appear on the page in a moment.");
            detail_ = ready ? QStringLiteral("\u2713  Your pear result is ready")
                            : QStringLiteral("Preparing your result...");
        }
        if (step_ == Step::Retry) subtitle_ = friendlyError(QStringLiteral("Multiple fruits detected"));
        if (step_ == Step::NotSupported) {
            objectKind_ = ObjectVerdict::Kind::OtherFruit;
            title_ = QStringLiteral("This fruit isn't supported yet");
            subtitle_ = QStringLiteral("It looks like an apple. SmartShelf scans avocados and pears only for now. More "
                                       "fruits are still being added to our dataset.");
            detail_ = QStringLiteral("Please place an avocado or a pear");
        }
        return;
    }
    remaining_ = in.remaining;
    center_ = in.center;

    // capture finished: ok -> remove fruit, fail -> retry
    if (in.outcome.seq != seenOutcome_) {
        seenOutcome_ = in.outcome.seq;
        const bool needFullScan = config().cameraIndices.size() >= 3;
        if (in.outcome.ok && needFullScan && !in.outcome.fullScan) {
            // not every camera saw it, can't publish this one
            go(Step::Retry);
            subtitle_ = QStringLiteral("We couldn't see the fruit from every side. Keep it in the center of the tray; "
                                       "we'll scan it again.");
        } else if (in.outcome.ok) {
            label_ = in.outcome.label;
            folder_ = in.outcome.folder;
            result_ = {};
            cachedUploadState_ = in.outcome.uploadState;
            lastUploadPoll_ = 0;
            readySince_ = -1;
            go(in.outcome.uploadState == QLatin1String("needs_sensor") ? Step::ResultFailed : Step::Remove);
        } else {
            go(Step::Retry);
            subtitle_ = friendlyError(in.outcome.error);
        }
    }
    // problem before capture (e.g. two fruits on the tray)
    if (in.warning.seq != seenWarning_) {
        seenWarning_ = in.warning.seq;
        if ((step_ == Step::Place || step_ == Step::NotSupported || step_ == Step::Center || step_ == Step::Hold) &&
            in.warning.message.contains(QLatin1String("Multiple fruits"))) {
            go(Step::Retry);
            subtitle_ = friendlyError(in.warning.message);
        }
    }

    // upload state of this customer's batch, read once a second
    if ((step_ == Step::Remove || step_ == Step::Preparing || step_ == Step::Result) && now - lastUploadPoll_ >= 1.0) {
        lastUploadPoll_ = now;
        refreshBatch();
    }
    const QString up = cachedUploadState_;
    const bool resultReady = up == QLatin1String("published") || up == QLatin1String("preview_done") ||
                             up == QLatin1String("disabled");
    const bool resultFailed = up == QLatin1String("failed") || up == QLatin1String("needs_sensor") ||
                              up == QLatin1String("cancelled");

    if (resultReady && readySince_ < 0) readySince_ = now;

    switch (step_) {
        case Step::Remove:
            // go straight to the QR code, the page fills in once the result is published
            if (resultFailed) go(Step::ResultFailed);
            else if (now - stepSince_ >= config().removeScreenSeconds) go(Step::Result);
            break;
        case Step::Preparing:
            go(Step::Result);
            break;
        case Step::Result:
        case Step::ResultFailed: {
            if (step_ == Step::Result && (resultFailed || (!resultReady && now - stepSince_ > config().resultWaitSeconds))) {
                go(Step::ResultFailed);
                break;
            }
            const double since = step_ == Step::Result ? (resultReady ? readySince_ : now) : stepSince_;
            const double shown = step_ == Step::Result ? config().resultShowSeconds : config().resultFailedShowSeconds;
            // new fruit on the tray = next customer
            if (in.captureState == QLatin1String("STABILIZING") || in.captureState == QLatin1String("CAPTURING") ||
                in.captureState == QLatin1String("PROCESSING") || in.captureState == QLatin1String("OFF_CENTER") ||
                in.captureState == QLatin1String("CENTERING") || in.captureState == QLatin1String("NOT_ALL_CAMERAS") ||
                in.captureState == QLatin1String("UNKNOWN_ITEM") ||
                in.captureState == QLatin1String("UNSUPPORTED_FRUIT") || in.captureState == QLatin1String("UNRECOGNIZED")) {
                label_.clear();
                folder_.clear();
                result_ = {};
                followScanner(in);
            } else if (now - since > shown) {
                label_.clear();
                folder_.clear();
                result_ = {};
                go(Step::Place);
            }
            break;
        }
        case Step::Retry:
            if (now - stepSince_ > config().retryScreenSeconds) followScanner(in);
            break;
        default:
            followScanner(in);
            break;
    }

    if (step_ == Step::NotSupported) {
        const ObjectVerdict::Kind kind =
            in.object ? in.object->kind
            : in.captureState == QLatin1String("UNSUPPORTED_FRUIT") ? ObjectVerdict::Kind::OtherFruit
            : in.captureState == QLatin1String("UNRECOGNIZED")      ? ObjectVerdict::Kind::Unrecognized
                                                                    : ObjectVerdict::Kind::UnknownItem;
        objectKind_ = kind;
        const QString name = in.object ? in.object->name : QString();
        if (kind == ObjectVerdict::Kind::OtherFruit) {
            title_ = QStringLiteral("This fruit isn't supported yet");
            subtitle_ = (name.isEmpty() ? QStringLiteral("") : QStringLiteral("It looks like %1. ").arg(withArticle(name))) +
                        QStringLiteral("SmartShelf scans avocados and pears only for now. More fruits are still being "
                                       "added to our dataset.");
            detail_ = QStringLiteral("Please place an avocado or a pear");
        } else if (kind == ObjectVerdict::Kind::Unrecognized) {
            title_ = QStringLiteral("We can't recognize this fruit");
            subtitle_ = QStringLiteral("Make sure it's an avocado or a pear, with nothing covering it, in the center of the "
                                       "tray.");
            detail_.clear();
        } else {
            title_ = QStringLiteral("Unknown item");
            subtitle_ = QStringLiteral("This doesn't look like a fruit. SmartShelf scans avocados and pears only.");
            detail_ = QStringLiteral("Please place an avocado or a pear");
        }
    } else if (step_ == Step::Center) {
        if (in.captureState == QLatin1String("NOT_ALL_CAMERAS")) {
            title_ = QStringLiteral("Keep your fruit in the middle");
            subtitle_ = QStringLiteral("Not every camera can see it yet. Place it in the center of the tray and keep "
                                       "hands and other items away.");
            detail_.clear();
        } else if (in.captureState == QLatin1String("CENTERING")) {
            title_ = QStringLiteral("Good, keep it there");
            subtitle_ = QStringLiteral("The fruit is in the center. Please don't move it.");
            detail_ = QStringLiteral("✓  Centered");
        } else {
            title_ = QStringLiteral("Move your fruit to the center");
            subtitle_ = QStringLiteral("Place it inside the circle in the middle of the tray.");
            detail_.clear();
        }
    } else if (step_ == Step::Hold && remaining_) {
        detail_ = *remaining_ > 0.05 ? QStringLiteral("Scanning in %1").arg(static_cast<int>(std::ceil(*remaining_)))
                                     : QStringLiteral("Checking...");
    } else if (step_ == Step::Result) {
        if (up == QLatin1String("disabled")) {
            detail_ = QStringLiteral("Test mode: uploads are turned off.");
        } else if (resultReady) {
            subtitle_ = QStringLiteral("Open your phone's camera and point it at the code.");
            detail_ = QStringLiteral("\u2713  Your %1 result is ready").arg(pretty(label_).toLower());
        } else {
            subtitle_ = QStringLiteral("Your result will appear on the page in a moment.");
            detail_ = QStringLiteral("Preparing your result...");
        }
    } else if (step_ == Step::ResultFailed && up == QLatin1String("needs_sensor")) {
        detail_ = QStringLiteral("The gas sensor wasn't ready during this scan.");
    }
}

double CustomerView::ui() const {
    return std::clamp(std::min(width() / 1280.0, height() / 800.0), 0.5, 1.5);
}

QRect CustomerView::logoRect() const {
    const double u = ui();
    return QRect(int(32 * u), int(20 * u), int(280 * u), int(72 * u));
}

void CustomerView::mousePressEvent(QMouseEvent* event) {
    if (logoRect().contains(event->position().toPoint())) holdStarted_ = monotonic();
}

void CustomerView::mouseReleaseEvent(QMouseEvent*) { holdStarted_ = -1; }

QPixmap CustomerView::qrFor(const QString& label) const {
    // a qr folder next to the exe overrides the built-in codes (e.g. different site
    // address). generate them with `npm run qr` in the website repo
    const QString lower = label.toLower();
    const QString name = lower == QLatin1String("avocado") || lower == QLatin1String("pear")
                             ? QStringLiteral("live-prediction-%1.png").arg(lower)
                             : QStringLiteral("live-prediction.png");
    const QString external = baseDir().filePath(QStringLiteral("qr/") + name);
    QPixmap qr;
    if (QFile::exists(external)) qr.load(external);
    if (qr.isNull()) qr.load(QStringLiteral(":/assets/") + name);
    return qr;
}

void CustomerView::drawHeader(QPainter& p) {
    const QRect r = logoRect();
    const double u = ui();
    if (!logo_.isNull()) {  // white line art, shown on a forest badge
        p.setPen(Qt::NoPen);
        p.setBrush(theme::forest900);
        p.drawRoundedRect(QRect(r.left(), r.top() + int(8 * u), int(56 * u), int(56 * u)), 14 * u, 14 * u);
        p.drawPixmap(QRect(r.left() + int(5 * u), r.top() + int(13 * u), int(46 * u), int(46 * u)), logo_);
    }
    p.setFont(theme::display(26 * u));
    const QFontMetrics fm(p.font());
    const int x = r.left() + int(68 * u), y = r.top() + int(36 * u) + fm.ascent() / 2 - int(4 * u);
    p.setPen(theme::forest900);
    p.drawText(x, y, QStringLiteral("Smart"));
    p.setPen(theme::citrus500);
    p.drawText(x + fm.horizontalAdvance(QStringLiteral("Smart")), y, QStringLiteral("Shelf"));

    // hold feedback for staff
    if (holdStarted_ >= 0) {
        const double t = std::clamp((phase_ - holdStarted_) / config().holdToExitSeconds, 0.0, 1.0);
        p.setPen(QPen(theme::citrus500, 4, Qt::SolidLine, Qt::RoundCap));
        p.drawArc(QRect(r.left() - int(4 * u), r.top() + int(4 * u), int(64 * u), int(64 * u)), 90 * 16,
                  static_cast<int>(-t * 360 * 16));
    }

    // tag on the right, website pill style
    p.setFont(theme::body(11 * u, QFont::Bold));
    const QString tag = QStringLiteral("FRESHNESS SCANNER");
    const QFontMetrics tm(p.font());
    const int pw = tm.horizontalAdvance(tag) + int(32 * u), ph = int(32 * u);
    // left of the Refresh / Calibration buttons, dropped if there's no room
    int right = width() - int(48 * u);
    for (const QPushButton* b : {refreshButton_, staffButton_})
        if (b && b->isVisibleTo(this)) right = std::min(right, b->x() - int(16 * u));
    const QRect pill(right - pw, r.top() + int(22 * u), pw, ph);
    if (pill.left() < x + fm.horizontalAdvance(QStringLiteral("SmartShelf")) + int(24 * u)) return;
    p.setPen(Qt::NoPen);
    p.setBrush(theme::forest50);
    p.drawRoundedRect(pill, ph / 2.0, ph / 2.0);
    p.setPen(theme::forest700);
    p.drawText(pill, Qt::AlignCenter, tag);
}

void CustomerView::drawProgress(QPainter& p, const QRect& area) {
    static const char* labels[] = {"Place", "Scan", "Remove", "Result"};
    int active = 0;
    switch (step_) {
        case Step::Place: case Step::NotSupported: case Step::Center: case Step::Retry: case Step::Unavailable:
            active = 0;
            break;
        case Step::Hold: case Step::Scanning: active = 1; break;
        case Step::Remove: active = 2; break;
        case Step::Preparing: case Step::Result: case Step::ResultFailed: active = 3; break;
    }
    const double u = ui();
    const int n = 4, gap = int(150 * u);
    const int x0 = area.center().x() - (n - 1) * gap / 2;
    const int y = area.center().y() - int(10 * u);
    p.setPen(QPen(theme::forest100, 4 * u, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(x0, y, x0 + (n - 1) * gap, y);
    p.setPen(QPen(theme::forest500, 4 * u, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(x0, y, x0 + active * gap, y);
    p.setFont(theme::body(12 * u, QFont::DemiBold));
    for (int i = 0; i < n; ++i) {
        const QPoint c(x0 + i * gap, y);
        const bool done = i < active, now = i == active;
        p.setPen(Qt::NoPen);
        p.setBrush(done || now ? theme::forest700 : theme::cream50);
        if (!done && !now) p.setPen(QPen(theme::forest100, 3));
        const double rad = (now ? 14 : 11) * u;
        p.drawEllipse(QPointF(c), rad, rad);
        if (done) {
            p.setPen(QPen(theme::cream50, 3 * u, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawPolyline(QPolygonF({QPointF(c) + QPointF(-5 * u, 0), QPointF(c) + QPointF(-1 * u, 4 * u),
                                      QPointF(c) + QPointF(6 * u, -4 * u)}));
        }
        p.setPen(now ? theme::forest900 : theme::muted);
        p.drawText(QRect(c.x() - int(70 * u), y + int(20 * u), int(140 * u), int(26 * u)), Qt::AlignCenter,
                   QString::fromLatin1(labels[i]));
    }
}

void CustomerView::drawVisual(QPainter& p, const QRect& box) {
    const QPointF c = QRectF(box).center();
    const double R = std::min(box.width(), box.height()) / 2.0;
    p.setPen(Qt::NoPen);

    auto ring = [&](double radius, const QColor& color, double width, double startDeg, double spanDeg) {
        p.setPen(QPen(color, width, Qt::SolidLine, Qt::RoundCap));
        p.setBrush(Qt::NoBrush);
        const QRectF r(c.x() - radius, c.y() - radius, 2 * radius, 2 * radius);
        p.drawArc(r, static_cast<int>(startDeg * 16), static_cast<int>(spanDeg * 16));
    };
    auto disc = [&](double radius, const QColor& color) {
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        p.drawEllipse(c, radius, radius);
    };
    // simple pear outline (website fruit motif)
    auto fruit = [&](const QPointF& at, double s, const QColor& color) {
        QPainterPath path;
        path.setFillRule(Qt::WindingFill);
        path.addEllipse(QPointF(at.x(), at.y() + 0.28 * s), 0.42 * s, 0.42 * s);
        path.addEllipse(QPointF(at.x(), at.y() - 0.18 * s), 0.27 * s, 0.30 * s);
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        p.drawPath(path);
        p.setPen(QPen(theme::forest800, 0.07 * s, Qt::SolidLine, Qt::RoundCap));
        p.drawLine(QPointF(at.x(), at.y() - 0.46 * s), QPointF(at.x() + 0.08 * s, at.y() - 0.62 * s));
        p.setPen(Qt::NoPen);
        p.setBrush(theme::forest400);
        p.drawEllipse(QPointF(at.x() + 0.22 * s, at.y() - 0.58 * s), 0.13 * s, 0.06 * s);
    };
    const double t = phase_;

    switch (step_) {
        case Step::Place: {
            disc(R, theme::forest50);
            // tray target, fruit dropping in
            p.setPen(QPen(theme::forest400, 4, Qt::DashLine, Qt::RoundCap));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(QPointF(c.x(), c.y() + 0.45 * R), 0.55 * R, 0.16 * R);
            const double bob = (std::sin(t * 2.4) + 1) / 2;  // 0..1
            fruit(QPointF(c.x(), c.y() - 0.15 * R + bob * 0.18 * R), 0.62 * R, theme::forest500);
            break;
        }
        case Step::NotSupported: {
            disc(R, theme::citrus50);
            if (objectKind_ == ObjectVerdict::Kind::OtherFruit) {
                // fruit we don't scan yet, crossed out
                fruit(QPointF(c.x(), c.y() + 0.04 * R), 0.62 * R, theme::cream200.darker(115));
                p.setPen(QPen(theme::spoiled, 0.07 * R, Qt::SolidLine, Qt::RoundCap));
                p.drawLine(QPointF(c.x() - 0.42 * R, c.y() + 0.42 * R), QPointF(c.x() + 0.42 * R, c.y() - 0.42 * R));
            } else {
                disc(0.62 * R, theme::citrus500);
                p.setPen(theme::cream50);
                p.setFont(theme::display(std::max(14.0, 0.5 * R)));
                p.drawText(QRectF(c.x() - 0.62 * R, c.y() - 0.62 * R, 1.24 * R, 1.24 * R), Qt::AlignCenter, QStringLiteral("?"));
            }
            break;
        }
        case Step::Center: {
            const bool centered = center_.valid && center_.inside;
            disc(R, centered ? theme::forest50 : theme::citrus50);
            const QColor zone = centered ? theme::fresh : theme::spoiled;
            p.setPen(QPen(zone, 5, centered ? Qt::SolidLine : Qt::DashLine, Qt::RoundCap));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(QPointF(c.x(), c.y() + 0.45 * R), 0.55 * R, 0.16 * R);
            if (centered) {
                // fruit in the middle, ring fills while it's held
                const double hold = std::max(0.1, config().centerHoldSeconds);
                ring(0.86 * R, theme::forest100, 0.05 * R, 0, 360);
                ring(0.86 * R, theme::fresh, 0.05 * R, 90, -360 * (1 - std::clamp(center_.holdLeft / hold, 0.0, 1.0)));
                fruit(QPointF(c.x(), c.y() + 0.02 * R), 0.62 * R, theme::forest500);
            } else {
                // fruit sliding in from the side, on loop
                const double k = std::fmod(t, 1.8) / 1.8;
                const double ease = 1 - (1 - k) * (1 - k);
                fruit(QPointF(c.x() + (1 - ease) * 0.5 * R, c.y() + 0.02 * R), 0.62 * R, theme::citrus400);
            }
            break;
        }
        case Step::Hold: {
            disc(R, theme::forest50);
            const double total = std::max(0.1, config().captureDelaySeconds);
            const double left = remaining_.value_or(total);
            ring(0.86 * R, theme::forest100, 0.06 * R, 0, 360);
            ring(0.86 * R, theme::forest500, 0.06 * R, 90, -360 * (1 - left / total));
            p.setPen(theme::forest900);
            p.setFont(theme::display(std::max(14.0, 0.28 * R)));
            p.drawText(box, Qt::AlignCenter,
                       left > 0.05 ? QString::number(static_cast<int>(std::ceil(left))) : QStringLiteral("…"));
            break;
        }
        case Step::Scanning:
        case Step::Preparing: {
            disc(R, step_ == Step::Scanning ? theme::forest50 : theme::citrus50);
            fruit(c, 0.58 * R, step_ == Step::Scanning ? theme::forest400 : theme::citrus400);
            ring(0.86 * R, step_ == Step::Scanning ? theme::forest100 : QColor(0xff, 0xe4, 0xbf), 0.05 * R, 0, 360);
            ring(0.86 * R, step_ == Step::Scanning ? theme::forest500 : theme::citrus500, 0.05 * R, -t * 220, 100);
            if (step_ == Step::Scanning) {  // sweeping scan line
                const double y = c.y() + std::sin(t * 2.2) * 0.45 * R;
                p.setPen(QPen(QColor(0xe0, 0x8a, 0x2c, 200), 4, Qt::SolidLine, Qt::RoundCap));
                p.drawLine(QPointF(c.x() - 0.5 * R, y), QPointF(c.x() + 0.5 * R, y));
            }
            break;
        }
        case Step::Remove: {
            disc(R, theme::forest50);
            disc(0.62 * R, theme::fresh);
            p.setPen(QPen(theme::cream50, 0.11 * R, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawPolyline(QPolygonF({QPointF(c.x() - 0.26 * R, c.y() + 0.01 * R), QPointF(c.x() - 0.07 * R, c.y() + 0.2 * R),
                                      QPointF(c.x() + 0.29 * R, c.y() - 0.18 * R)}));
            // lift arrow
            const double lift = std::fmod(t, 1.6) / 1.6;
            QColor a = theme::forest700;
            a.setAlphaF(1.0 - lift);
            p.setPen(QPen(a, 6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            const double ay = c.y() - 0.72 * R - lift * 0.18 * R;
            p.drawLine(QPointF(c.x(), ay + 0.22 * R), QPointF(c.x(), ay));
            p.drawPolyline(QPolygonF({QPointF(c.x() - 0.09 * R, ay + 0.09 * R), QPointF(c.x(), ay), QPointF(c.x() + 0.09 * R, ay + 0.09 * R)}));
            break;
        }
        case Step::Result: {
            const QPixmap qr = qrFor(label_);
            const double side = 2 * R;
            const QRectF card(c.x() - side / 2, c.y() - side / 2, side, side);
            p.setPen(QPen(theme::forest100, 2));
            p.setBrush(Qt::white);
            p.drawRoundedRect(card, 0.12 * R, 0.12 * R);
            // the QR + a caption saying where it goes
            const double inset = 0.07 * R;
            const double captionH = 0.24 * R;
            if (!qr.isNull()) {
                const double q = side - 2 * inset - captionH;
                p.setRenderHint(QPainter::SmoothPixmapTransform, false);  // crisp modules
                p.drawPixmap(QRectF(c.x() - q / 2, card.top() + inset, q, q).toRect(), qr);
                p.setRenderHint(QPainter::SmoothPixmapTransform, true);
            }
            p.setPen(theme::forest700);
            p.setFont(theme::body(std::max(8.0, 0.062 * R), QFont::DemiBold));
            p.drawText(QRectF(card.left() + inset, card.bottom() - captionH - inset * 0.4, side - 2 * inset, captionH),
                       Qt::AlignCenter | Qt::TextWordWrap,
                       QStringLiteral("Scan to see the full details on the SmartShelf website"));
            break;
        }
        case Step::Retry:
        case Step::ResultFailed: {
            disc(R, theme::citrus50);
            disc(0.62 * R, theme::citrus500);
            p.setPen(QPen(theme::cream50, 0.11 * R, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(c.x(), c.y() - 0.28 * R), QPointF(c.x(), c.y() + 0.08 * R));
            p.setPen(Qt::NoPen);
            p.setBrush(theme::cream50);
            p.drawEllipse(QPointF(c.x(), c.y() + 0.27 * R), 0.07 * R, 0.07 * R);
            break;
        }
        case Step::Unavailable: {
            disc(R, theme::cream200);
            ring(0.6 * R, theme::muted, 10, -t * 160, 260);
            break;
        }
    }
}

// final screen next to the QR: category, shelf life, prescription.
// shrinks the fonts until it all fits (small screens)
void CustomerView::drawResult(QPainter& p, const QRect& area, bool wide, double base) {
    const Advice a = adviceFor(label_, result_.classification, result_.days, result_.consumable);
    const QString header = QStringLiteral("Your %1 result").arg(pretty(label_).toLower());
    const QString daysValue = QStringLiteral("%1 %2").arg(result_.days).arg(
        result_.days == 1 ? QStringLiteral("day") : QStringLiteral("days"));
    const QString daysLabel = QStringLiteral("Estimated shelf life");
    const QString presLabel = QStringLiteral("FRUIT PRESCRIPTION");
    const QString tip = a.storage.isEmpty() ? QString() : QStringLiteral("Tip: ") + a.storage;
    const int tw = area.width();
    const int flags = Qt::TextWordWrap | (wide ? Qt::AlignLeft : Qt::AlignHCenter);
    const double u = ui();

    // lays out at scale s, only draws when paint is true. returns the height
    auto layout = [&](double s, bool paint, int top) {
        const QFont headF = theme::body(std::clamp(base * 0.42 * s, 9.0, 22.0), QFont::DemiBold);
        const QFont badgeF = theme::display(std::clamp(base * 0.62 * s, 12.0, 34.0));
        const QFont labelF = theme::body(std::clamp(base * 0.34 * s, 8.0, 16.0), QFont::DemiBold);
        const QFont daysF = theme::display(std::clamp(base * 1.05 * s, 16.0, 60.0));
        const QFont presF = theme::body(std::clamp(base * 0.5 * s, 10.0, 25.0), QFont::Bold);
        const QFont bodyF = theme::body(std::clamp(base * 0.38 * s, 9.0, 19.0));
        auto h = [&](const QFont& f, const QString& t) {
            return t.isEmpty() ? 0 : QFontMetrics(f).boundingRect(QRect(0, 0, tw, 4000), Qt::TextWordWrap, t).height();
        };
        int y = top;
        auto text = [&](const QFont& f, const QColor& color, const QString& t, int gapAfter) {
            const int th = h(f, t);
            if (paint && th > 0) {
                p.setFont(f);
                p.setPen(color);
                p.drawText(QRect(area.left(), y, tw, th), flags, t);
            }
            y += th + (th > 0 ? int(gapAfter * s * u) : 0);
        };
        text(headF, theme::muted, header, 10);
        {  // category pill
            const QFontMetrics fm(badgeF);
            const int pw = std::min(tw, fm.horizontalAdvance(result_.classification) + int(48 * s * u));
            const int ph = fm.height() + int(14 * s * u);
            if (paint) {
                const int px = wide ? area.left() : area.center().x() - pw / 2;
                const QRect pill(px, y, pw, ph);
                p.setPen(Qt::NoPen);
                p.setBrush(a.color);
                p.drawRoundedRect(pill, ph / 2.0, ph / 2.0);
                p.setFont(badgeF);
                p.setPen(Qt::white);
                p.drawText(pill, Qt::AlignCenter, result_.classification);
            }
            y += ph + int(22 * s * u);
        }
        text(labelF, theme::muted, daysLabel, 2);
        text(daysF, theme::forest900, daysValue, 20);
        if (paint) {  // divider
            p.setPen(QPen(theme::cream200, 2));
            const int x0 = wide ? area.left() : area.left() + tw / 6;
            const int x1 = wide ? area.left() + tw : area.right() - tw / 6;
            p.drawLine(x0, y, x1, y);
        }
        y += int(20 * s * u);
        text(labelF, a.color.darker(115), presLabel, 6);
        text(presF, theme::forest900, a.headline, 8);
        text(bodyF, theme::ink, a.detail, 8);
        text(bodyF, theme::forest700, tip, 0);
        return y - top;
    };

    double s = 1.0;
    int height = layout(s, false, 0);
    while (height > area.height() && s > 0.55) {
        s -= 0.05;
        height = layout(s, false, 0);
    }
    const int top = wide ? area.center().y() - std::min(height, area.height()) / 2 : area.top();
    layout(s, true, top);
}

void CustomerView::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::TextAntialiasing);
    p.fillRect(rect(), theme::cream100);

    drawHeader(p);

    // main card
    const double u = ui();
    const int margin = std::max(int(16 * u), width() / 24);
    const int top = int(112 * u), bottom = int(120 * u);
    const QRect card(margin, top, width() - 2 * margin, height() - top - bottom);
    for (int i = 6; i >= 1; --i) {  // soft shadow like the website card
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(28, 42, 19, 5));
        p.drawRoundedRect(card.adjusted(-i, -i + 6, i, i + 6), 32 * u + i, 32 * u + i);
    }
    p.setBrush(theme::cream50);
    p.setPen(QPen(theme::cream200, 1));
    p.drawRoundedRect(card, 32 * u, 32 * u);

    // visual left, text right (stacked on narrow screens)
    const bool wide = card.width() > card.height() * 1.25;
    QRect visual, words;
    if (wide) {
        const int side = std::min(card.height() - int(120 * u), card.width() * 2 / 5);
        visual = QRect(card.left() + card.width() / 4 - side / 2, card.center().y() - side / 2, side, side);
        words = QRect(card.left() + card.width() / 2, card.top() + int(40 * u), card.width() / 2 - int(56 * u),
                      card.height() - int(80 * u));
    } else {
        const int side = std::min(card.width() - int(120 * u), card.height() / 2 - int(20 * u));
        visual = QRect(card.center().x() - side / 2, card.top() + int(40 * u), side, side);
        words = QRect(card.left() + int(48 * u), visual.bottom() + int(24 * u), card.width() - int(96 * u),
                      card.bottom() - visual.bottom() - int(48 * u));
    }
    drawVisual(p, visual);

    // final screen with a graded result, next to the QR code
    if (step_ == Step::Result && result_.valid) {
        drawResult(p, words, wide, std::clamp(std::min(width() / 30.0, height() / 17.0), 15.0, 52.0));
        drawProgress(p, QRect(0, height() - int(110 * u), width(), int(100 * u)));
        return;
    }

    const Qt::Alignment align = wide ? (Qt::AlignLeft | Qt::AlignVCenter) : (Qt::AlignHCenter | Qt::AlignTop);
    // smaller text on small touch screens
    const double titleSize = std::clamp(std::min(width() / 30.0, height() / 17.0), 15.0, 52.0);
    QFont titleFont = theme::display(titleSize);
    QFont subFont = theme::body(std::clamp(titleSize * 0.42, 10.0, 22.0));
    QFont detailFont = theme::body(std::clamp(titleSize * 0.36, 9.0, 18.0), QFont::DemiBold);
    const int tw = words.width();
    const QRect titleBox = QFontMetrics(titleFont).boundingRect(QRect(0, 0, tw, 2000), Qt::TextWordWrap, title_);
    const QRect subBox = QFontMetrics(subFont).boundingRect(QRect(0, 0, tw, 2000), Qt::TextWordWrap, subtitle_);
    const QRect detBox = detail_.isEmpty() ? QRect()
                                           : QFontMetrics(detailFont).boundingRect(QRect(0, 0, tw, 2000), Qt::TextWordWrap, detail_);
    const int blockH = titleBox.height() + int(20 * u) + subBox.height() +
                       (detail_.isEmpty() ? 0 : int(28 * u) + detBox.height() + int(16 * u));
    int y = wide ? words.center().y() - blockH / 2 : words.top();
    const int textFlags = Qt::TextWordWrap | (wide ? Qt::AlignLeft : Qt::AlignHCenter);

    p.setFont(titleFont);
    p.setPen(theme::forest900);
    p.drawText(QRect(words.left(), y, tw, titleBox.height()), textFlags, title_);
    y += titleBox.height() + int(20 * u);
    p.setFont(subFont);
    p.setPen(theme::muted);
    p.drawText(QRect(words.left(), y, tw, subBox.height()), textFlags, subtitle_);
    y += subBox.height() + int(28 * u);
    if (!detail_.isEmpty()) {
        // pill under the text
        p.setFont(detailFont);
        const int pw = std::min(tw, QFontMetrics(detailFont).horizontalAdvance(detail_) + int(40 * u));
        const int px = wide ? words.left() : words.center().x() - pw / 2;
        const QRect pill(px, y, pw, detBox.height() + int(16 * u));
        p.setPen(Qt::NoPen);
        p.setBrush(step_ == Step::Result || step_ == Step::Hold ? theme::forest50 : theme::citrus50);
        p.drawRoundedRect(pill, pill.height() / 2.0, pill.height() / 2.0);
        p.setPen(step_ == Step::Result || step_ == Step::Hold ? theme::forest700 : theme::citrus500.darker(130));
        p.drawText(pill, Qt::AlignCenter | Qt::TextWordWrap, detail_);
    }

    drawProgress(p, QRect(0, height() - int(110 * u), width(), int(100 * u)));
    (void)align;
}

}  // namespace smartshelf
