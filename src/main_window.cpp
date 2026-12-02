#include "main_window.h"

#include "theme.h"

#include <QApplication>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDir>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QImage>
#include <QKeyEvent>
#include <QMessageBox>
#include <QPainter>
#include <QResizeEvent>
#include <QScroller>
#include <QUrl>
#include <QVBoxLayout>

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <tuple>

namespace smartshelf {

namespace {

QString hex(const QColor& c) { return c.name(QColor::HexRgb); }

QString kioskStyleSheet(bool compact) {
    using namespace theme;
    // named tokens instead of %1 %2..., easier to read
    QString css = QStringLiteral(R"css(
        QWidget#calibration { background: CREAM100; }
        QWidget#calibration QLabel { color: INK; background: transparent; }
        QFrame#card { background: CREAM50; border: 1px solid CREAM200; border-radius: 18px; }
        QLabel#title { color: FOREST900; }
        QLabel#pill { background: FOREST50; color: FOREST700; border-radius: 13px; padding: 4px 12px; }
        QLabel#muted { color: MUTED; }
        QLabel#status { color: CITRUS600; }
        QPushButton { background: FOREST50; color: FOREST800; border: 1px solid FOREST100; border-radius: 12px;
                      min-height: BTN_Hpx; padding: 0 BTN_Ppx; font-weight: 600; }
        QPushButton:pressed { background: FOREST100; }
        QPushButton:disabled { background: CREAM200; color: MUTED; border-color: CREAM200; }
        QPushButton#primary { background: FOREST700; color: CREAM50; border: none; }
        QPushButton#primary:pressed { background: FOREST800; }
        QPushButton#primary:disabled { background: MUTED; color: CREAM50; }
        QPushButton#customer { background: CITRUS500; color: white; border: none; border-radius: CUST_Rpx;
                               min-height: CUST_Hpx; padding: 0 CUST_Ppx; font-weight: 700; }
        QPushButton#customer:pressed { background: CITRUS600; }
        QPushButton#quiet { background: transparent; color: MUTED; border: 1px solid CREAM200; min-height: QUIET_Hpx; }
        QWidget#calibration QLabel#logo { background: FOREST900; border-radius: 12px; padding: 4px; }
        QPushButton#nudge { min-width: NUDGE_Wpx; min-height: NUDGE_Hpx; padding: 0 4px; }
        QScrollArea#side, QScrollArea#side > QWidget > QWidget { background: transparent; border: none; }
        QSlider::groove:horizontal { height: 10px; background: FOREST100; border-radius: 5px; }
        QSlider::sub-page:horizontal { background: FOREST500; border-radius: 5px; }
        QSlider::handle:horizontal { width: 26px; height: 26px; margin: -9px 0; background: FOREST700; border-radius: 13px; }
    )css");
    const std::pair<const char*, QColor> tokens[] = {
        {"CREAM100", cream100},   {"CREAM200", cream200},   {"CREAM50", cream50},       {"FOREST900", forest900},
        {"FOREST800", forest800}, {"FOREST700", forest700}, {"FOREST500", forest500},   {"FOREST100", forest100},
        {"FOREST50", forest50},   {"CITRUS600", QColor(0xc2, 0x71, 0x1d)}, {"CITRUS500", citrus500},
        {"MUTED", muted},         {"INK", ink}};
    for (const auto& [name, color] : tokens) css.replace(QLatin1String(name), hex(color));
    const std::pair<const char*, int> sizes[] = {
        {"BTN_H", compact ? 32 : 42},   {"BTN_P", compact ? 6 : 12},     {"CUST_H", compact ? 38 : 56},
        {"CUST_R", compact ? 19 : 28},  {"CUST_P", compact ? 14 : 28},   {"QUIET_H", compact ? 30 : 40},
        {"NUDGE_W", compact ? 40 : 56}, {"NUDGE_H", compact ? 30 : 36}};
    for (const auto& [name, px] : sizes) css.replace(QLatin1String(name), QString::number(px));
    return css;
}

QFrame* card(QWidget* parent) {
    auto* f = new QFrame(parent);
    f->setObjectName(QStringLiteral("card"));
    return f;
}

}  // namespace

std::vector<QRect> previewLayout(const QRect& area, int count, double aspect) {
    std::vector<QRect> tiles;
    if (count <= 0) return tiles;
    const int gap = 10;
    const int availableW = std::max(6, area.width());
    const int availableH = std::max(6, area.height());
    std::tuple<long long, int, int, int, int> best{-1, 0, 0, 0, 0};
    for (int columns = count; columns >= 1; --columns) {
        const int rows = (count + columns - 1) / columns;
        const int cellW = std::max(1, (availableW - (columns - 1) * gap) / columns);
        const int cellH = std::max(1, (availableH - (rows - 1) * gap) / rows);
        const int tileW = std::max(1, static_cast<int>(std::min<double>(cellW, cellH * aspect)));
        const int tileH = std::max(1, static_cast<int>(tileW / aspect));
        const std::tuple<long long, int, int, int, int> choice{static_cast<long long>(tileW) * tileH, columns, rows,
                                                                tileW, tileH};
        if (choice > best) best = choice;
    }
    const auto [unused, columns, rows, tileW, tileH] = best;
    (void)unused;
    const int y0 = area.top() + (availableH - rows * tileH - (rows - 1) * gap) / 2;
    for (int i = 0; i < count; ++i) {
        const int row = i / columns, col = i % columns;
        const int rowCount = std::min(columns, count - row * columns);
        const int x0 = area.left() + (availableW - rowCount * tileW - (rowCount - 1) * gap) / 2;
        tiles.emplace_back(x0 + col * (tileW + gap), y0 + row * (tileH + gap), tileW, tileH);
    }
    return tiles;
}

PreviewWidget::PreviewWidget(QWidget* parent) : QWidget(parent) {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMinimumSize(320, 180);
}

void PreviewWidget::setTiles(std::vector<Tile> tiles) {
    tiles_ = std::move(tiles);
    update();
}

// returns where the image ended up (empty if nothing drawn)
static QRect drawFitted(QPainter& painter, const cv::Mat& image, const QRect& rect) {
    if (image.empty() || rect.width() <= 0 || rect.height() <= 0) return {};
    const double ratio = std::min(static_cast<double>(rect.width()) / image.cols,
                                  static_cast<double>(rect.height()) / image.rows);
    const int w = std::max(1, static_cast<int>(image.cols * ratio));
    const int h = std::max(1, static_cast<int>(image.rows * ratio));
    // interpolating the preview is cheap, full-res frames aren't touched
    cv::Mat resized;
    cv::resize(image, resized, cv::Size(w, h), 0, 0, cv::INTER_LINEAR);
    const QImage view(resized.data, resized.cols, resized.rows, static_cast<qsizetype>(resized.step),
                      QImage::Format_BGR888);
    const QRect target(rect.left() + (rect.width() - w) / 2, rect.top() + (rect.height() - h) / 2, w, h);
    painter.drawImage(target.topLeft(), view);
    return target;
}

// center gate overlay on the trigger camera's live view
static void drawCenterOverlay(QPainter& painter, const QRect& image, const CenterCheck& center,
                              const std::optional<ObjectVerdict>& object) {
    const Config& c = config();
    if (image.isEmpty() || center.frameSize.width <= 0 || center.frameSize.height <= 0) return;
    painter.save();
    const double sx = static_cast<double>(image.width()) / center.frameSize.width;
    const double sy = static_cast<double>(image.height()) / center.frameSize.height;
    // target zone + centre mark
    const QPointF target(image.left() + c.centerTargetX * image.width(), image.top() + c.centerTargetY * image.height());
    const QRectF zone(target.x() - c.centerTolerance * image.width(), target.y() - c.centerTolerance * image.height(),
                      2 * c.centerTolerance * image.width(), 2 * c.centerTolerance * image.height());
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(QColor(255, 255, 255, 200), 2, Qt::DashLine));
    painter.drawRect(zone);
    painter.drawLine(target + QPointF(-10, 0), target + QPointF(10, 0));
    painter.drawLine(target + QPointF(0, -10), target + QPointF(0, 10));
    if (!center.valid || !center.confident) {
        painter.restore();
        return;
    }
    const bool notOurs = object && !object->supported();
    const QColor color = notOurs || !center.inside ? QColor(0xe5, 0x39, 0x35)  // red: not our fruit / move it
                         : center.aligned ? QColor(0x43, 0xa0, 0x47)            // green: capture allowed
                                          : QColor(0xf2, 0xa1, 0x3c);           // amber: centred, hold still
    const QRectF box(image.left() + center.box[0] * sx, image.top() + center.box[1] * sy,
                     (center.box[2] - center.box[0]) * sx, (center.box[3] - center.box[1]) * sy);
    painter.setPen(QPen(color, 3));
    painter.drawRect(box);
    painter.setBrush(color);
    painter.setPen(Qt::NoPen);
    painter.drawEllipse(box.center(), 5, 5);
    const QString text = notOurs ? object->describe()
                         : !center.inside
                             ? QStringLiteral("Move the fruit to the center  (x %1%, y %2%)")
                                   .arg(static_cast<int>(std::lround(center.dx * 100)))
                                   .arg(static_cast<int>(std::lround(center.dy * 100)))
                         : center.aligned ? QStringLiteral("Centered: capture allowed")
                                          : QStringLiteral("Centered: hold still %1s").arg(fixed(center.holdLeft, 1));
    const QFontMetrics fm = painter.fontMetrics();
    const int tw = std::min(image.width() - 20, fm.horizontalAdvance(text) + 24);
    const QRect banner(image.center().x() - tw / 2, image.bottom() - 40, tw, 28);
    painter.setBrush(QColor(color.red(), color.green(), color.blue(), 225));
    painter.drawRoundedRect(banner, 14, 14);
    painter.setPen(Qt::white);
    painter.drawText(banner, Qt::AlignCenter, fm.elidedText(text, Qt::ElideRight, tw - 12));
    painter.restore();
}

// target zone + crosshair for one of the other cameras (dashed box, same as the trigger camera)
static void drawZone(QPainter& painter, const QRect& image, const QString& angle) {
    const Config& c = config();
    if (image.isEmpty()) return;
    const auto t = c.centerTargetFor(angle);
    const double tol = c.centerToleranceFor(angle);
    const QPointF target(image.left() + t[0] * image.width(), image.top() + t[1] * image.height());
    painter.save();
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(QColor(255, 255, 255, 200), 2, Qt::DashLine));
    painter.drawRect(QRectF(target.x() - tol * image.width(), target.y() - tol * image.height(),
                            2 * tol * image.width(), 2 * tol * image.height()));
    painter.setPen(QPen(QColor(255, 255, 255, 220), 2));
    painter.drawLine(target + QPointF(-10, 0), target + QPointF(10, 0));
    painter.drawLine(target + QPointF(0, -10), target + QPointF(0, 10));
    painter.restore();
}

// all-cameras check overlay on the other cameras' live views
static void drawViewOverlay(QPainter& painter, const QRect& image, const CameraView& view, const QString& expected) {
    if (image.isEmpty()) return;
    painter.save();
    const bool agrees = view.seen && (expected.isEmpty() || view.label == expected);
    const bool centered = !view.seen || !config().centerGateEnabled || !config().centerAllCameras || view.center.inside;
    const QColor color = agrees && centered ? QColor(0x43, 0xa0, 0x47) : QColor(0xe5, 0x39, 0x35);
    if (view.seen && view.frameSize.width > 0 && view.frameSize.height > 0) {
        const double sx = static_cast<double>(image.width()) / view.frameSize.width;
        const double sy = static_cast<double>(image.height()) / view.frameSize.height;
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(color, 3));
        painter.drawRect(QRectF(image.left() + view.box[0] * sx, image.top() + view.box[1] * sy,
                                (view.box[2] - view.box[0]) * sx, (view.box[3] - view.box[1]) * sy));
    }
    const QString text = !view.seen ? QStringLiteral("No fruit seen by this camera")
                         : !agrees  ? QStringLiteral("Sees %1, not %2").arg(view.label, expected)
                         : !centered
                             ? QStringLiteral("Off-center here  (x %1%, y %2%)")
                                   .arg(static_cast<int>(std::lround(view.center.dx * 100)))
                                   .arg(static_cast<int>(std::lround(view.center.dy * 100)))
                             : QStringLiteral("%1 %2").arg(view.label.toUpper(), percent(view.confidence));
    const QFontMetrics fm = painter.fontMetrics();
    const int tw = std::min(image.width() - 20, fm.horizontalAdvance(text) + 24);
    const QRect banner(image.center().x() - tw / 2, image.bottom() - 40, tw, 28);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(color.red(), color.green(), color.blue(), 225));
    painter.drawRoundedRect(banner, 14, 14);
    painter.setPen(Qt::white);
    painter.drawText(banner, Qt::AlignCenter, fm.elidedText(text, Qt::ElideRight, tw - 12));
    painter.restore();
}

void PreviewWidget::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(theme::forest900);
    painter.drawRoundedRect(rect(), 18, 18);
    const auto rects = previewLayout(rect().adjusted(12, 12, -12, -12), static_cast<int>(tiles_.size()));
    painter.setFont(theme::body(10, QFont::DemiBold));
    for (size_t i = 0; i < tiles_.size(); ++i) {
        const Tile& tile = tiles_[i];
        const QRect r = rects[i];
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0, 0, 0, 90));
        painter.drawRoundedRect(r, 10, 10);
        if (tile.review) {
            const int half = std::max(1, (r.width() - 4) / 2);
            drawFitted(painter, tile.frame, QRect(r.left(), r.top(), half, r.height()));
            drawFitted(painter, tile.crop, QRect(r.left() + half + 4, r.top(), half, r.height()));
        } else {
            const QRect drawn = drawFitted(painter, tile.frame, r);
            if (!tile.zoneAngle.isEmpty()) drawZone(painter, drawn, tile.zoneAngle);
            if (tile.center) drawCenterOverlay(painter, drawn, *tile.center, tile.object);
            else if (tile.view) drawViewOverlay(painter, drawn, *tile.view, tile.viewLabel);
        }
        // caption pill
        const QString text = painter.fontMetrics().elidedText(tile.caption, Qt::ElideRight, r.width() - 40);
        const int pw = painter.fontMetrics().horizontalAdvance(text) + 22;
        const QRect pill(r.left() + 10, r.top() + 10, pw, 26);
        painter.setBrush(QColor(22, 53, 26, 210));
        painter.drawRoundedRect(pill, 13, 13);
        painter.setBrush(tile.ok ? QColor(0x7b, 0xd3, 0x8a) : theme::citrus400);
        painter.drawEllipse(QPoint(pill.left() + 11, pill.center().y() + 1), 4, 4);
        painter.setPen(theme::cream50);
        painter.drawText(pill.adjusted(18, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, text);
    }
}

MainWindow::MainWindow(Scanner& scanner, CameraList& cameras, GasMonitor& gas, UploadWorker& uploads, Event& stop,
                       const QStringList& modelNames)
    : scanner_(scanner), cameras_(cameras), gas_(gas), uploads_(uploads), stop_(stop), modelNames_(modelNames) {
    setWindowTitle(QStringLiteral("SmartShelf"));
    setWindowIcon(QIcon(QStringLiteral(":/assets/logo-mark.png")));
    setStyleSheet(kioskStyleSheet(false));

    stack_ = new QStackedWidget(this);
    calibration_ = buildCalibration();
    customer_ = new CustomerView(this);
    stack_->addWidget(calibration_);
    stack_->addWidget(customer_);
    connect(customer_, &CustomerView::exitRequested, this, &MainWindow::startCalibrationMode);
    connect(customer_, &CustomerView::refreshRequested, this, &MainWindow::hardRefresh);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->addWidget(stack_);

    for (QWidget* w : findChildren<QWidget*>()) w->setFocusPolicy(Qt::NoFocus);  // keys go to the window
    setFocusPolicy(Qt::StrongFocus);
    // SMARTSHELF_TEST_SIZE=1024x600 fakes a small touch screen for testing
    const QStringList testSize = qEnvironmentVariable("SMARTSHELF_TEST_SIZE").split(QLatin1Char('x'));
    if (testSize.size() == 2 && testSize[0].toInt() > 0 && testSize[1].toInt() > 0)
        setFixedSize(testSize[0].toInt(), testSize[1].toInt());
    else
        resize(1280, 820);
    applyDensity(width() < 1180 || height() < 720);
    placeButtons();

    connect(&timer_, &QTimer::timeout, this, &MainWindow::tick);
    timer_.start(static_cast<int>(1000 / config().previewFps));
    if (config().startInCustomerMode) QTimer::singleShot(0, this, [this] { startCustomerMode(); });
}

QWidget* MainWindow::buildCalibration() {
    Config& c = config();
    auto* page = new QWidget(this);
    page->setObjectName(QStringLiteral("calibration"));
    page->setAttribute(Qt::WA_StyledBackground);
    page->setFont(theme::body(11));

    // header: logo, mode pill, exit, start customer mode
    auto* header = new QHBoxLayout;
    auto* logo = new QLabel(page);
    logo->setObjectName(QStringLiteral("logo"));  // white line art: shown on a forest badge
    logo_ = logo;
    auto* brand = new QLabel(page);
    brand_ = brand;
    brand->setTextFormat(Qt::RichText);
    brand->setText(QStringLiteral("<span style='color:%1'>Smart</span><span style='color:%2'>Shelf</span>")
                       .arg(hex(theme::forest900), hex(theme::citrus500)));
    auto* pill = new QLabel(QStringLiteral("CALIBRATION & SYSTEM CHECK"), page);
    pill_ = pill;
    pill->setObjectName(QStringLiteral("pill"));
    auto* exitButton = new QPushButton(QStringLiteral("Exit app"), page);
    exitButton->setObjectName(QStringLiteral("quiet"));
    connect(exitButton, &QPushButton::clicked, this, &QWidget::close);
    customerButton_ = new QPushButton(QStringLiteral("Start customer mode  ›"), page);
    customerButton_->setObjectName(QStringLiteral("customer"));
    connect(customerButton_, &QPushButton::clicked, this, &MainWindow::startCustomerMode);
    header->addWidget(logo);
    header->addWidget(brand);
    header->addSpacing(12);
    header->addWidget(pill, 0, Qt::AlignVCenter);
    header->addStretch(1);
    header->addWidget(exitButton);
    header->addSpacing(8);
    header->addWidget(customerButton_);

    // system check chips
    auto* checks = card(page);
    auto* checksRow = new QHBoxLayout(checks);
    checksLayout_ = checksRow;
    checksRow->setContentsMargins(14, 12, 14, 12);
    checksRow->setSpacing(10);
    auto addCheck = [&](Check& check, const QString& title) {
        check.title = title;
        check.label = new QLabel(checks);
        check.label->setTextFormat(Qt::RichText);
        check.label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        checksRow->addWidget(check.label, 1);
        setCheck(check, Level::Off, QStringLiteral("checking..."));
    };
    addCheck(camerasCheck_, QStringLiteral("Cameras"));
    addCheck(modelCheck_, QStringLiteral("YOLO model"));
    addCheck(sensorCheck_, QStringLiteral("SGP40 sensor"));
    addCheck(serverCheck_, QStringLiteral("Modal server"));
    addCheck(tokenCheck_, QStringLiteral("Publish token"));

    // live view + right panel
    preview_ = new PreviewWidget(page);

    auto* side = new QVBoxLayout;
    sideLayout_ = side;
    side->setSpacing(10);
    auto* statusCard = card(page);
    auto* statusBox = new QVBoxLayout(statusCard);
    statusBox->setContentsMargins(16, 10, 16, 10);
    statusBox->setSpacing(4);
    auto* statusTitle = new QLabel(QStringLiteral("Scanner"), statusCard);
    statusTitle->setObjectName(QStringLiteral("title"));
    titles_.push_back(statusTitle);
    stateLabel_ = new QLabel(statusCard);
    scoreLabel_ = new QLabel(statusCard);
    uploadLabel_ = new QLabel(statusCard);
    uploadLabel_->setObjectName(QStringLiteral("muted"));
    uploadLabel_->setWordWrap(true);
    statusLabel_ = new QLabel(statusCard);
    statusLabel_->setObjectName(QStringLiteral("status"));
    statusLabel_->setWordWrap(true);
    for (QLabel* l : {stateLabel_, scoreLabel_, uploadLabel_, statusLabel_})
        l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    statusBox->addWidget(statusTitle);
    statusBox->addWidget(stateLabel_);
    statusBox->addWidget(scoreLabel_);
    statusBox->addWidget(uploadLabel_);
    statusBox->addWidget(statusLabel_);

    // thresholds, big +/- buttons for touch
    auto* tuneCard = card(page);
    auto* tuneBox = new QVBoxLayout(tuneCard);
    tuneBox->setContentsMargins(16, 10, 16, 12);
    tuneBox->setSpacing(6);
    auto* tuneTitle = new QLabel(QStringLiteral("Detection thresholds"), tuneCard);
    tuneTitle->setObjectName(QStringLiteral("title"));
    titles_.push_back(tuneTitle);
    tuneBox->addWidget(tuneTitle);
    auto makeSlider = [&](const QString& title, double value, QSlider*& slider, QLabel*& valueLabel, auto onChange) {
        auto* label = new QLabel(title, tuneCard);
        label->setObjectName(QStringLiteral("muted"));
        valueLabel = new QLabel(tuneCard);
        titles_.push_back(valueLabel);  // resized with the titles (bold body font)
        auto* top = new QHBoxLayout;
        top->addWidget(label);
        top->addStretch(1);
        top->addWidget(valueLabel);
        slider = new QSlider(Qt::Horizontal, tuneCard);
        slider->setRange(1, 100);  // min 1%
        slider->setValue(static_cast<int>(std::lround(value * 100)));
        auto* minus = new QPushButton(QStringLiteral("− 5"), tuneCard);
        auto* plus = new QPushButton(QStringLiteral("+ 5"), tuneCard);
        minus->setObjectName(QStringLiteral("nudge"));
        plus->setObjectName(QStringLiteral("nudge"));
        QSlider* s = slider;
        connect(minus, &QPushButton::clicked, this, [s] { s->setValue(std::clamp(s->value() - 5, 1, 100)); });
        connect(plus, &QPushButton::clicked, this, [s] { s->setValue(std::clamp(s->value() + 5, 1, 100)); });
        QLabel* v = valueLabel;
        auto refresh = [v](int x) { v->setText(QStringLiteral("%1%").arg(x)); };
        refresh(slider->value());
        connect(slider, &QSlider::valueChanged, this, [refresh, onChange](int x) {
            refresh(x);
            onChange(x);
        });
        auto* row = new QHBoxLayout;
        row->addWidget(minus);
        row->addWidget(slider, 1);
        row->addWidget(plus);
        tuneBox->addLayout(top);
        tuneBox->addLayout(row);
    };
    makeSlider(QStringLiteral("Trigger confidence"), c.yoloConfidenceThreshold, triggerSlider_, triggerValue_,
               [this](int v) {
                   config().yoloConfidenceThreshold = std::max(1, v) / 100.0;
                   scanner_.thresholdChanged();
               });
    makeSlider(QStringLiteral("Crop confidence"), c.cropConfidenceThreshold, cropSlider_, cropValue_,
               [](int v) { config().cropConfidenceThreshold = std::max(1, v) / 100.0; });

    // maintenance buttons
    buttonsHost_ = new QWidget(page);
    auto* grid = new QGridLayout(buttonsHost_);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(6);
    buttonsGrid_ = grid;
    auto addButton = [&](int index, const QString& text, auto handler) {
        auto* b = new QPushButton(text, buttonsHost_);
        connect(b, &QPushButton::clicked, this, handler);
        grid->addWidget(b, index / 2, index % 2);
        buttons_.push_back(b);
        return b;
    };
    captureButton_ = addButton(0, QStringLiteral("Manual capture"), [this] { manualCapture(); });
    captureButton_->setObjectName(QStringLiteral("primary"));
    reviewButton_ = addButton(1, QStringLiteral("Review crops"), [this] { toggleReview(); });
    rearmButton_ = addButton(2, QStringLiteral("Re-arm"), [this] { rearm(); });
    addButton(3, QStringLiteral("Find sensor"), [this] { findSensor(); });
    addButton(4, QStringLiteral("Retry uploads"), [this] { uploads_.request(QStringLiteral("retry")); });
    addButton(5, QStringLiteral("Cancel pending"), [this] { uploads_.request(QStringLiteral("cancel")); });
    addButton(6, QStringLiteral("Capture folder"), [this] { openFolder(false); });
    addButton(7, QStringLiteral("Error logs"), [this] { openFolder(true); });

    side->addWidget(statusCard);
    side->addWidget(tuneCard);
    side->addWidget(buttonsHost_);
    side->addStretch(1);

    auto* body = new QHBoxLayout;
    bodyLayout_ = body;
    body->addWidget(preview_, 1);
    // side panel scrolls (finger drag) if it doesn't fit
    auto* sideHost = new QWidget;
    sideHost->setLayout(side);
    side->setContentsMargins(0, 0, 0, 0);
    sideHost_ = sideHost;
    sideScroll_ = new QScrollArea(page);
    sideScroll_->setObjectName(QStringLiteral("side"));
    sideScroll_->setWidget(sideHost);
    sideScroll_->setWidgetResizable(true);
    sideScroll_->setFrameShape(QFrame::NoFrame);
    sideScroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sideScroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    QScroller::grabGesture(sideScroll_->viewport(), QScroller::LeftMouseButtonGesture);
    body->addWidget(sideScroll_);

    auto* layout = new QVBoxLayout(page);
    pageLayout_ = layout;
    layout->addLayout(header);
    layout->addWidget(checks);
    layout->addLayout(body, 1);
    return page;
}

void MainWindow::applyDensity(bool compact) {
    if (compact_ == int(compact)) return;
    compact_ = int(compact);
    setStyleSheet(kioskStyleSheet(compact));
    const double f = compact ? 0.78 : 1.0;  // font scale
    calibration_->setFont(theme::body(11 * f));
    const int logoSide = compact ? 30 : 40;
    logo_->setPixmap(QPixmap(QStringLiteral(":/assets/logo-mark.png"))
                         .scaled(logoSide, logoSide, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    brand_->setFont(theme::display(20 * f));
    pill_->setFont(theme::body(9 * f, QFont::Bold));
    pill_->setVisible(!compact || width() > 900);
    customerButton_->setFont(theme::body(13 * f, QFont::Bold));
    customerButton_->setText(compact ? QStringLiteral("Start customer mode \u203A")
                                     : QStringLiteral("Start customer mode  \u203A"));
    for (QLabel* t : titles_)
        t->setFont(t->objectName() == QLatin1String("title") ? theme::display(15 * f) : theme::body(12 * f, QFont::Bold));
    stateLabel_->setFont(theme::body(13 * f, QFont::Bold));
    for (Check* c : {&camerasCheck_, &modelCheck_, &sensorCheck_, &serverCheck_, &tokenCheck_})
        c->label->setMinimumHeight(compact ? 38 : 52);
    checksLayout_->setContentsMargins(compact ? 6 : 14, compact ? 6 : 12, compact ? 6 : 14, compact ? 6 : 12);
    checksLayout_->setSpacing(compact ? 6 : 10);
    sideScroll_->setFixedWidth(compact ? 290 : 400);
    bodyLayout_->setSpacing(compact ? 8 : 14);
    pageLayout_->setContentsMargins(compact ? 8 : 20, compact ? 6 : 12, compact ? 8 : 20, compact ? 8 : 14);
    pageLayout_->setSpacing(compact ? 6 : 12);
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    applyDensity(width() < 1180 || height() < 720);
    placeButtons();
}

void MainWindow::placeButtons() {
    // normal: 2 columns in the side panel. compact: 1 row of 8 (or 2 rows of 4) under the
    // camera so all buttons fit without scrolling
    const bool compact = compact_ == 1;
    const int columns = !compact ? 2 : (width() >= 980 ? 8 : 4);
    if (columns == buttonColumns_) return;
    const bool wasCompact = buttonColumns_ > 2;
    buttonColumns_ = columns;
    for (QPushButton* b : buttons_) buttonsGrid_->removeWidget(b);
    for (int i = 0; i < static_cast<int>(buttons_.size()); ++i)
        buttonsGrid_->addWidget(buttons_[i], i / columns, i % columns);
    if (compact && !wasCompact) {
        sideLayout_->removeWidget(buttonsHost_);
        buttonsHost_->setParent(calibration_);
        pageLayout_->addWidget(buttonsHost_);
    } else if (!compact && wasCompact) {
        pageLayout_->removeWidget(buttonsHost_);
        buttonsHost_->setParent(sideHost_);
        sideLayout_->insertWidget(2, buttonsHost_);
    }
    buttonsHost_->show();
}

void MainWindow::setCheck(Check& check, Level level, const QString& value) {
    check.level = level;
    QColor dot, bg, fg;
    switch (level) {
        case Level::Ok: dot = theme::fresh; bg = theme::forest50; fg = theme::forest800; break;
        case Level::Warn: dot = theme::citrus500; bg = theme::citrus50; fg = QColor(0x8a, 0x4f, 0x12); break;
        case Level::Bad: dot = theme::spoiled; bg = QColor(0xfb, 0xe9, 0xe6); fg = QColor(0x8c, 0x2a, 0x1c); break;
        case Level::Off: dot = theme::muted; bg = theme::cream200; fg = theme::muted; break;
    }
    check.label->setStyleSheet(QStringLiteral("background:%1; border-radius:12px; padding:%2;")
                                   .arg(hex(bg), compact_ == 1 ? QStringLiteral("4px 8px") : QStringLiteral("8px 12px")));
    check.label->setText(QStringLiteral("<span style='color:%1; font-size:15px'>●</span>&nbsp;"
                                        "<b style='color:%2'>%3</b><br><span style='color:%2'>%4</span>")
                             .arg(hex(dot), hex(fg), check.title.toHtmlEscaped(), value.toHtmlEscaped()));
}

void MainWindow::updateChecks(const GasSnapshot& sensors, int liveCameras) {
    const int configured = static_cast<int>(config().cameraIndices.size());
    const int opened = static_cast<int>(cameras_.size());
    // server identifies photos by these names, anything else gets rejected
    static const QStringList serverAngles = {QStringLiteral("left"), QStringLiteral("middle"), QStringLiteral("right")};
    QStringList badNames;
    for (const auto& [angle, index] : config().cameraIndices)
        if (!serverAngles.contains(angle.toLower())) badNames << angle;
    if (config().enableUpload && !badNames.isEmpty()) {
        setCheck(camerasCheck_, Level::Bad,
                 QStringLiteral("rename %1 to left/middle/right").arg(badNames.join(QStringLiteral(", "))));
    } else {
        setCheck(camerasCheck_,
                 liveCameras == 0 ? Level::Bad : liveCameras < configured ? Level::Warn : Level::Ok,
                 QStringLiteral("%1 of %2 live%3").arg(liveCameras).arg(configured)
                     .arg(configured < 3 ? QStringLiteral(" (test setup)") : QString()));
    }
    (void)opened;
    QStringList names;
    for (const QString& n : modelNames_) names << n.toUpper();
    const QString objectStatus = scanner_.objectCheckStatus();
    setCheck(modelCheck_, objectStatus.contains(QLatin1String("missing")) ? Level::Warn : Level::Ok,
             names.join(QStringLiteral(", ")) + QStringLiteral(" · ") + objectStatus);
    const QString& s = sensors.sgp40State;
    const Level sensorLevel = s == QLatin1String("READY") ? Level::Ok
                              : (s == QLatin1String("WARMING_UP") || s == QLatin1String("CONNECTED") ||
                                 s == QLatin1String("CONNECTING"))
                                  ? Level::Warn
                                  : Level::Bad;
    QString sensorText = s;
    if (!sensors.sgp40Port.isEmpty()) sensorText += QStringLiteral(" on ") + sensors.sgp40Port;
    if (sensors.sgp40Port.isEmpty()) {
        // not found yet, show what the serial ports are printing
        for (auto it = sensors.portStatus.cbegin(); it != sensors.portStatus.cend(); ++it) {
            const QString& v = it.value();
            if (v.startsWith(QLatin1String("says: ")) || v.startsWith(QLatin1String("not SmartShelf")) ||
                v.startsWith(QLatin1String("no data")) || v.startsWith(QLatin1String("probing"))) {
                sensorText = it.key() + QStringLiteral(": ") + v;
                break;
            }
        }
    }
    if (sensors.deltaPeak) sensorText += QStringLiteral(" · DELTA %1").arg(fixed(*sensors.deltaPeak, 1));
    if (sensorLevel != Level::Ok && config().sgpMissingAsZero) {
        sensorText += QStringLiteral(" · sending 0");
        setCheck(sensorCheck_, Level::Warn, sensorText);  // scans still publish
    } else {
        setCheck(sensorCheck_, sensorLevel, sensorText);
    }
    sensorCheck_.label->setToolTip(sensorText);
    const UploadSetupStatus up = uploadSetupStatus();
    if (!config().enableUpload) {
        setCheck(serverCheck_, Level::Warn, QStringLiteral("uploads turned off"));
        setCheck(tokenCheck_, Level::Off, QStringLiteral("not needed"));
    } else {
        setCheck(serverCheck_, !up.checked ? Level::Off : up.reachable ? Level::Ok : Level::Bad,
                 !up.checked ? QStringLiteral("checking...") : up.reachable ? QStringLiteral("reachable")
                                                                          : QStringLiteral("not reachable"));
        const bool token = !publishToken().first.isEmpty();
        setCheck(tokenCheck_, token ? Level::Ok : Level::Bad, token ? QStringLiteral("found") : QStringLiteral("missing"));
    }
}

bool MainWindow::customerMode() const { return stack_->currentWidget() == customer_; }

CustomerInputs MainWindow::customerInputs() const {
    CustomerInputs in;
    in.captureState = scanner_.isRunning() ? scanner_.captureState() : QStringLiteral("STOPPED");
    in.remaining = scanner_.gateRemaining(monotonic());
    in.outcome = scanner_.lastOutcome();
    in.warning = scanner_.lastWarning();
    in.gateArmed = scanner_.gateArmed();
    in.center = scanner_.centerCheck();
    in.object = scanner_.objectVerdict();
    return in;
}

void MainWindow::startCustomerMode() {
    QStringList failing;
    for (const Check* c : {&camerasCheck_, &modelCheck_, &sensorCheck_, &serverCheck_, &tokenCheck_})
        if (c->level == Level::Bad) failing << c->title;
    if (!failing.isEmpty() && isVisible()) {
        const auto answer = QMessageBox::question(
            this, QStringLiteral("Start customer mode?"),
            QStringLiteral("These checks are not passing:\n\n  • %1\n\nCustomers may not get a result. Start anyway?")
                .arg(failing.join(QStringLiteral("\n  • "))),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) return;
    }
    if (reviewMode_) toggleReview();
    customer_->reset(customerInputs());
    stack_->setCurrentWidget(customer_);
    if (qEnvironmentVariableIsEmpty("SMARTSHELF_TEST_SIZE")) showFullScreen();
    terminalStatus(QStringLiteral("APP"), QStringLiteral("Customer mode started"));
}

void MainWindow::startCalibrationMode() {
    stack_->setCurrentWidget(calibration_);
    if (qEnvironmentVariableIsEmpty("SMARTSHELF_TEST_SIZE")) {
        showNormal();
        showMaximized();
    }
    terminalStatus(QStringLiteral("APP"), QStringLiteral("Calibration mode"));
}

void MainWindow::hardRefresh() {
    if (restartRequested_) return;  // already restarting
    restartRequested_ = true;
    restartInCustomerMode_ = customerMode();
    terminalStatus(QStringLiteral("APP"), QStringLiteral("Hard refresh: restarting SmartShelf"));
    close();  // main.cpp shuts everything down then starts the new copy
}

void MainWindow::tick() {
    if (stop_.isSet()) {
        close();
        return;
    }
    if (monotonic() >= nextHealth_) healthCheck();
    QString message;
    while (scanner_.popMessage(message)) status_ = message;
    if (customerMode())
        customer_->update(customerInputs());
    else
        tickCalibration();
}

void MainWindow::tickCalibration() {
    const Config& c = config();
    const double now = monotonic();
    const FrameList available = scanner_.availableFrames();
    auto findFrame = [&available](const QString& angle) -> const FrameSnapshot* {
        for (const auto& [a, s] : available)
            if (a == angle) return &s;
        return nullptr;
    };
    const auto review = reviewMode_ ? scanner_.lastCapture() : nullptr;
    const auto liveStatus = scanner_.angleStatus();
    std::vector<PreviewWidget::Tile> tiles;
    if (review) {
        for (const auto& [angle, snap] : review->frames) {
            PreviewWidget::Tile t;
            t.review = true;
            t.frame = snap.frame;
            const auto crop = review->crops.find(angle);
            if (crop != review->crops.end()) t.crop = crop->second;
            t.ok = crop != review->crops.end();
            const auto st = review->angleStatus.find(angle);
            t.caption = angle + QStringLiteral(" · ") +
                        (st != review->angleStatus.end() ? st->second : QStringLiteral("no crop"));
            tiles.push_back(std::move(t));
        }
    } else {
        for (const auto& [angle, camera] : cameras_) {
            PreviewWidget::Tile t;
            const FrameSnapshot* snap = findFrame(angle);
            if (snap && now - snap->timestamp <= c.maxFrameAge) t.frame = snap->frame;
            t.ok = snap != nullptr;
            if (c.centerGateEnabled && !t.frame.empty()) {
                const CenterCheck center = scanner_.centerCheck();
                if (center.angle == angle && !scanner_.busy()) {
                    t.center = center;
                    t.object = scanner_.objectVerdict();
                }
            }
            if (c.centerGateEnabled && c.centerAllCameras && !t.frame.empty() && angle != c.triggerAngle)
                t.zoneAngle = angle;
            if (c.allCamerasCheck && !t.frame.empty() && !t.center && !scanner_.busy()) {
                const CamerasCheck cams = scanner_.camerasCheck();
                const auto view = cams.views.find(angle);
                if (cams.valid && view != cams.views.end()) {
                    t.view = view->second;
                    t.viewLabel = cams.label;
                }
            }
            const auto st = liveStatus.find(angle);
            t.caption = angle + QStringLiteral(" · ") +
                        (st != liveStatus.end() ? st->second
                         : snap                 ? QStringLiteral("live")
                                                : QStringLiteral("no fresh frame"));
            tiles.push_back(std::move(t));
        }
    }
    preview_->setTiles(std::move(tiles));

    const GasSnapshot sensors = gas_.snapshot();
    updateChecks(sensors, static_cast<int>(available.size()));

    QString state = scanner_.captureState();
    if (!scanner_.isRunning()) state = QStringLiteral("WORKER STOPPED - SEE ERRORS");
    const auto remaining = scanner_.gateRemaining(monotonic());
    if (state == QLatin1String("UNKNOWN_ITEM") || state == QLatin1String("UNSUPPORTED_FRUIT") ||
        state == QLatin1String("UNRECOGNIZED")) {
        const auto object = scanner_.objectVerdict();
        state = QStringLiteral("NOT SCANNED · ") + (object ? object->describe() : state);
    }
    const CamerasCheck sideCams = scanner_.camerasCheck();
    if (state == QLatin1String("OFF_CENTER") && sideCams.valid && sideCams.offCenter) {
        state = QStringLiteral("OFF CENTER · fruit ") + sideCams.problem;
    } else if (state == QLatin1String("OFF_CENTER") || state == QLatin1String("CENTERING")) {
        const CenterCheck center = scanner_.centerCheck();
        state = state == QLatin1String("OFF_CENTER")
                    ? QStringLiteral("OFF CENTER · move the fruit to the middle (x %1%, y %2%; limit ±%3)")
                          .arg(static_cast<int>(std::lround(center.dx * 100)))
                          .arg(static_cast<int>(std::lround(center.dy * 100)))
                          .arg(percent(c.centerTolerance))
                    : QStringLiteral("CENTERED · hold still %1s").arg(fixed(center.holdLeft, 1));
    }
    if (state == QLatin1String("NOT_ALL_CAMERAS")) {
        const CamerasCheck cams = scanner_.camerasCheck();
        state = QStringLiteral("NOT ALL CAMERAS · fruit ") +
                (cams.problem.isEmpty() ? QStringLiteral("not seen by every camera") : cams.problem);
    }
    if (state == QLatin1String("STABILIZING") && remaining)
        state = *remaining > 0 ? QStringLiteral("STABILIZING · capture in %1s").arg(fixed(*remaining, 1))
                               : QStringLiteral("VERIFYING");
    stateLabel_->setText(state);
    const bool busy = scanner_.busy();
    captureButton_->setEnabled(!busy);
    captureButton_->setText(busy ? QStringLiteral("Processing...") : QStringLiteral("Manual capture"));
    rearmButton_->setEnabled(!busy);
    const auto score = scanner_.triggerScore();
    scoreLabel_->setText(QStringLiteral("YOLO score: %1   (trigger %2 · crop %3)")
                             .arg(score ? percent(*score) : QStringLiteral("--"), percent(c.yoloConfidenceThreshold),
                                  percent(c.cropConfidenceThreshold)));
    uploadLabel_->setText(uploads_.summary());
    statusLabel_->setText(status_);
}

void MainWindow::healthCheck() {
    const double now = monotonic();
    const double age = now - scanner_.progressAt();
    const bool alive = scanner_.isRunning();
    terminalStatus(QStringLiteral("HEALTH"), QStringLiteral("UI running; mode=%1; worker_alive=%2; stage=%3; progress_age=%4s")
                                                 .arg(customerMode() ? QStringLiteral("customer") : QStringLiteral("calibration"),
                                                      alive ? QStringLiteral("True") : QStringLiteral("False"),
                                                      scanner_.stage(), fixed(age, 0)));
    nextHealth_ = now + 10;
    if ((age > 30 || !alive) && reportedStall_ != scanner_.progressAt()) {
        try {
            writeErrorLog(QStringLiteral("Worker slow/stalled: %1; %2s\n%3")
                              .arg(scanner_.stage(), fixed(age, 1),
                                   alive ? QStringLiteral("(stack not available in the C++ build)")
                                         : QStringLiteral("Worker exited")));
        } catch (const std::exception& e) {
            terminalStatus(QStringLiteral("ERROR"), QStringLiteral("Cannot write diagnostic: ") + e.what());
        }
        reportedStall_ = scanner_.progressAt();
    }
}

void MainWindow::manualCapture() {
    if (!scanner_.busy()) scanner_.requestManual();
}

void MainWindow::toggleReview() {
    reviewMode_ = !reviewMode_;
    reviewButton_->setText(reviewMode_ ? QStringLiteral("Live view") : QStringLiteral("Review crops"));
    scanner_.status(reviewMode_ ? QStringLiteral("Review: original LEFT / crop RIGHT")
                                : QStringLiteral("Live camera views"));
}

void MainWindow::openFolder(bool errors) {
    QString destination;
    if (errors) {
        destination = baseDir().filePath(QStringLiteral("errors"));
    } else {
        const auto last = scanner_.lastCapture();
        destination = last ? last->folder : config().localSaveDirectory;
    }
    if (!QDir().mkpath(destination) || !QDesktopServices::openUrl(QUrl::fromLocalFile(destination)))
        scanner_.status(QStringLiteral("Cannot open folder: ") + destination);
}

void MainWindow::findSensor() {
    gas_.requestRescan();
    scanner_.status(QStringLiteral("Searching for sensor again"));
}

void MainWindow::rearm() {
    if (!scanner_.busy()) scanner_.rearm();
}

void MainWindow::keyPressEvent(QKeyEvent* event) {
    if (customerMode()) {
        // customers can't get to staff stuff, Esc goes back to calibration
        if (event->key() == Qt::Key_Escape) startCalibrationMode();
        return;
    }
    switch (event->key()) {
        case Qt::Key_Q: close(); break;
        case Qt::Key_C: manualCapture(); break;
        case Qt::Key_S: findSensor(); break;
        case Qt::Key_V: toggleReview(); break;
        case Qt::Key_O: openFolder(false); break;
        case Qt::Key_L: openFolder(true); break;
        case Qt::Key_R: uploads_.request(QStringLiteral("retry")); break;
        case Qt::Key_X: uploads_.request(QStringLiteral("cancel")); break;
        case Qt::Key_A: rearm(); break;
        case Qt::Key_K: startCustomerMode(); break;
        case Qt::Key_F11: isFullScreen() ? showMaximized() : showFullScreen(); break;
        default: QWidget::keyPressEvent(event);
    }
}

void MainWindow::closeEvent(QCloseEvent* event) {
    timer_.stop();
    stop_.set();
    event->accept();
}

}  // namespace smartshelf
