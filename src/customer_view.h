// customer mode: full screen, one instruction at a time, same look as the website.
// flow: place fruit -> (move to center) -> hold still -> scanning -> remove fruit ->
// preparing result -> result + QR code -> back to place fruit.
// also: "try again" (rejected scan), "couldn't get your result" (upload failed), "getting ready"
// (no camera / paused). staff get out with the Calibration button, by holding the logo 3s,
// or Esc. Refresh restarts the app straight back into customer mode.
#pragma once

#include "scanner.h"

#include <QPixmap>
#include <QPushButton>
#include <QTimer>
#include <QWidget>

#include <optional>

namespace smartshelf {

struct CustomerInputs {
    QString captureState;  // Scanner::captureState()
    std::optional<double> remaining;
    CaptureOutcome outcome;
    ScannerWarning warning;
    bool gateArmed = true;
    CenterCheck center;    // Scanner::centerCheck()
    std::optional<ObjectVerdict> object;  // Scanner::objectVerdict()
};

class CustomerView : public QWidget {
    Q_OBJECT
public:
    explicit CustomerView(QWidget* parent = nullptr);

    // called every UI tick
    void update(const CustomerInputs& in);
    // clear the last customer's result (when customer mode starts)
    void reset(const CustomerInputs& in);

signals:
    void exitRequested();
    void refreshRequested();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    enum class Step { Place, NotSupported, Center, Hold, Scanning, Remove, Preparing, Result, Retry, ResultFailed, Unavailable };

    void go(Step step);
    void followScanner(const CustomerInputs& in);
    // reads the batch's metadata.json: upload state, and the server result
    // (upload.response.mlr) once it's graded
    void refreshBatch();
    QRect logoRect() const;
    double ui() const;  // 1.0 at 1280x800, smaller on small touch screens
    QPixmap qrFor(const QString& label) const;

    void drawHeader(QPainter& p);
    void drawProgress(QPainter& p, const QRect& area);
    void drawVisual(QPainter& p, const QRect& box);
    void drawResult(QPainter& p, const QRect& area, bool wide, double base);

    Step step_ = Step::Place;
    double stepSince_ = 0;
    double phase_ = 0;  // animation clock, secs
    std::optional<double> remaining_;
    CenterCheck center_;
    ObjectVerdict::Kind objectKind_ = ObjectVerdict::Kind::UnknownItem;  // for the NotSupported visual
    QString label_;      // current customer's fruit
    QString folder_;     // current customer's batch folder
    struct Result {
        bool valid = false;
        QString classification;  // Fresh / Ripe / Overripe / Damaged (older servers send Spoiled)
        int days = 0;
        bool consumable = true;  // only for Damaged
    } result_;               // read from metadata.json
    QString uploadNote_; // e.g. test mode
    QString title_, subtitle_, detail_;
    int seenOutcome_ = 0;
    int seenWarning_ = 0;
    double lastUploadPoll_ = 0;
    double readySince_ = -1;  // when this customer's result got published
    QString cachedUploadState_;
    double holdStarted_ = -1;  // start of the logo hold (exit)
    bool demo_ = false;        // SMARTSHELF_DEMO_STEPS=1 cycles through every screen
    double demoStart_ = 0;

    QPixmap logo_;
    QTimer animation_;
    QPushButton* refreshButton_ = nullptr;  // restarts the app
    QPushButton* staffButton_ = nullptr;    // back to calibration
    void placeHeaderButtons();
};

}  // namespace smartshelf
