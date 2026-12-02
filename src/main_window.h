// one window, two modes:
// - calibration (staff): camera tiles, system check, thresholds, maintenance, start customer mode
// - customer: full screen step by step guide (CustomerView)
#pragma once

#include "customer_view.h"
#include "scanner.h"

#include <QBoxLayout>
#include <QGridLayout>
#include <QLabel>
#include <QScrollArea>
#include <QPushButton>
#include <QSlider>
#include <QStackedWidget>
#include <QTimer>
#include <QWidget>

#include <vector>

namespace smartshelf {

// rows/cols that give the biggest equal-size tiles
std::vector<QRect> previewLayout(const QRect& area, int count, double aspect = 16.0 / 9.0);

class PreviewWidget : public QWidget {
    Q_OBJECT
public:
    struct Tile {
        QString caption;
        bool ok = false;  // caption colour, live vs problem
        cv::Mat frame;    // full tile, or left half in review
        cv::Mat crop;     // review only, right half
        bool review = false;
        // trigger cam live view: target zone + box. red = off-center, amber = centered/holding,
        // green = aligned
        std::optional<CenterCheck> center;
        std::optional<ObjectVerdict> object;
        // other cameras: what yolo saw in the all-cameras check
        std::optional<CameraView> view;
        QString viewLabel;  // trigger camera's fruit, to compare with
        QString zoneAngle;  // other cameras: draw this camera's target zone and crosshair
    };

    explicit PreviewWidget(QWidget* parent = nullptr);
    void setTiles(std::vector<Tile> tiles);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    std::vector<Tile> tiles_;
};

class MainWindow : public QWidget {
    Q_OBJECT
public:
    MainWindow(Scanner& scanner, CameraList& cameras, GasMonitor& gas, UploadWorker& uploads, Event& stop,
               const QStringList& modelNames);

    void startCustomerMode();
    void startCalibrationMode();
    // hard refresh: close and start a fresh SmartShelf in the same mode
    // (main.cpp does the relaunch)
    void hardRefresh();
    static bool restartRequested() { return restartRequested_; }
    static bool restartInCustomerMode() { return restartInCustomerMode_; }

protected:
    void keyPressEvent(QKeyEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    enum class Level { Ok, Warn, Bad, Off };
    struct Check {
        QLabel* label;
        Level level = Level::Off;
        QString title;
    };

    QWidget* buildCalibration();
    // compact layout for small touch screens (~1024x600 or 800x480)
    void applyDensity(bool compact);
    void tick();
    void tickCalibration();
    void updateChecks(const GasSnapshot& sensors, int liveCameras);
    void setCheck(Check& check, Level level, const QString& value);
    void healthCheck();
    void manualCapture();
    void toggleReview();
    void openFolder(bool errors);
    void findSensor();
    void rearm();
    CustomerInputs customerInputs() const;
    bool customerMode() const;

    Scanner& scanner_;
    CameraList& cameras_;
    GasMonitor& gas_;
    UploadWorker& uploads_;
    Event& stop_;
    QStringList modelNames_;

    QStackedWidget* stack_;
    QWidget* calibration_;
    CustomerView* customer_;

    PreviewWidget* preview_;
    QLabel* stateLabel_;
    QLabel* scoreLabel_;
    QLabel* uploadLabel_;
    QLabel* statusLabel_;
    QPushButton* captureButton_;
    QPushButton* reviewButton_;
    QPushButton* rearmButton_;
    QPushButton* customerButton_;
    QSlider* triggerSlider_;
    QSlider* cropSlider_;
    QLabel* triggerValue_;
    QLabel* cropValue_;
    Check camerasCheck_, modelCheck_, sensorCheck_, serverCheck_, tokenCheck_;
    QLabel* logo_ = nullptr;
    QLabel* brand_ = nullptr;
    QLabel* pill_ = nullptr;
    std::vector<QLabel*> titles_;
    QWidget* sideHost_ = nullptr;
    QScrollArea* sideScroll_ = nullptr;
    QBoxLayout* pageLayout_ = nullptr;
    QBoxLayout* bodyLayout_ = nullptr;
    QBoxLayout* checksLayout_ = nullptr;
    int compact_ = -1;  // -1 = not set yet
    QBoxLayout* sideLayout_ = nullptr;
    QWidget* buttonsHost_ = nullptr;  // side panel, or a row under the camera in compact mode
    QGridLayout* buttonsGrid_ = nullptr;
    std::vector<QPushButton*> buttons_;
    int buttonColumns_ = 0;
    void placeButtons();
    QTimer timer_;

    QString status_ = QStringLiteral("Waiting for available camera frames");
    bool reviewMode_ = false;
    double nextHealth_ = 0.0;
    double reportedStall_ = -1.0;
    static inline bool restartRequested_ = false;
    static inline bool restartInCustomerMode_ = false;
};

}  // namespace smartshelf
