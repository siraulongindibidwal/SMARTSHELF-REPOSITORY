// SmartShelf, C++/Qt version. runs on the mini PC with 3 local cameras, the SGP40 ESP32
// on USB serial and a YOLO-seg OpenVINO export.
//
//   SmartShelf.exe                  normal touch screen app
//   SmartShelf.exe --check-runtime  check the OpenVINO CPU runtime and exit
//   SmartShelf.exe --check-sensors  list serial ports + 40 s of sensor data
#include "camera.h"
#include "common.h"
#include "detector.h"
#include "gas_monitor.h"
#include "main_window.h"
#include "object_check.h"
#include "theme.h"
#include "scanner.h"
#include "upload_worker.h"

#include <QApplication>
#include <QPalette>
#include <QStyleHints>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QProcess>
#include <QSerialPortInfo>
#include <QThread>

#include <opencv2/imgcodecs.hpp>
#include <openvino/openvino.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

using namespace smartshelf;

namespace {

bool g_checkRuntime = false;
bool g_restarted = false;  // --restarted: launched by a hard refresh

// hard refresh: start the new SmartShelf once this one let go of the cameras and
// serial ports. it waits for the single-instance lock itself
void launchRestartIfRequested() {
    if (!MainWindow::restartRequested()) return;
    QStringList args{QStringLiteral("--restarted")};
    if (MainWindow::restartInCustomerMode()) args << QStringLiteral("--customer-mode");
    if (QProcess::startDetached(QCoreApplication::applicationFilePath(), args, QCoreApplication::applicationDirPath()))
        terminalStatus(QStringLiteral("APP"), QStringLiteral("Hard refresh: new SmartShelf started"));
    else
        terminalStatus(QStringLiteral("ERROR"), QStringLiteral("Hard refresh: could not start SmartShelf again"));
}

// fatal error like the python app did: console + errors log, then "Press Enter"
// in an interactive console, otherwise a message box
void reportFatal(const QString& details) {
    QString logPath, logFailure;
    try {
        logPath = writeErrorLog(details);
    } catch (const std::exception& e) {
        logFailure = QStringLiteral("Could not create the errors log beside the app: %1\n\n").arg(e.what());
    }
    const QString message = QStringLiteral("SmartShelf stopped because of an error.\n\n%1\n\n%2")
                                .arg(details, logPath.isEmpty() ? logFailure : QStringLiteral("Full error saved to:\n") + logPath);
    std::fprintf(stderr, "%s\n", qUtf8Printable(message));
    std::fflush(stderr);
    if (g_checkRuntime) return;  // build check has to fail without waiting for input
#ifdef _WIN32
    if (_isatty(_fileno(stdin))) {
        std::fprintf(stdout, "\nPress Enter to close...");
        std::fflush(stdout);
        std::string ignored;
        std::getline(std::cin, ignored);
        return;
    }
    MessageBoxW(nullptr, reinterpret_cast<LPCWSTR>(message.utf16()), L"SmartShelf error", MB_ICONERROR);
#endif
}

void onTerminate() {
    QString details = QStringLiteral("Unhandled exception");
    if (const auto e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& ex) {
            details += QStringLiteral(": ") + QString::fromUtf8(ex.what());
        } catch (...) {
        }
    }
    reportFatal(details);
    std::abort();
}

#ifdef _WIN32
LONG WINAPI onCrash(EXCEPTION_POINTERS* info) {
    reportFatal(QStringLiteral("Crash: exception code 0x%1 at address 0x%2")
                    .arg(info->ExceptionRecord->ExceptionCode, 8, 16, QLatin1Char('0'))
                    .arg(reinterpret_cast<quintptr>(info->ExceptionRecord->ExceptionAddress), 0, 16));
    return EXCEPTION_EXECUTE_HANDLER;
}

// turn off QuickEdit, selecting text in the console blocks our status writes
void disableConsoleQuickEdit() {
    HANDLE handle = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(handle, &mode))
        SetConsoleMode(handle, (mode | ENABLE_EXTENDED_FLAGS) & ~ENABLE_QUICK_EDIT_MODE);
}
#endif

int checkRuntime() {
    std::printf("Checking executable: %s\n", qUtf8Printable(QCoreApplication::applicationFilePath()));
    const ov::Version version = ov::get_openvino_version();
    std::printf("OpenVINO version: %s\n", version.buildNumber);
    ov::Core core;
    const auto devices = core.get_available_devices();
    std::string list;
    for (const auto& d : devices) list += (list.empty() ? "" : ", ") + d;
    std::printf("OpenVINO devices: [%s]\n", list.c_str());
    if (std::find(devices.begin(), devices.end(), "CPU") == devices.end())
        throw std::runtime_error("OpenVINO CPU runtime is missing from this build");
    // NMS is our own code (no torchvision), check it on a known case
    const Box a{0, 0, 10, 10}, b{1, 1, 9, 9}, c{20, 20, 30, 30};
    if (!(boxIou(a, b) > 0.5 && boxIou(a, c) == 0.0)) throw std::runtime_error("IoU self-test failed");
    std::printf("PASS: OpenVINO CPU discovery and built-in NMS check succeeded.\n");
    return 0;
}

// --analyze <image>: run the model on one photo, print every fruit found + the one
// we'd scan, save <image>_CROPPED.png next to it
int analyzeImage(const QString& path) {
    const cv::Mat image = cv::imread(QDir::toNativeSeparators(path).toStdString(), cv::IMREAD_COLOR);
    if (image.empty()) throw std::runtime_error(("Cannot read image " + path).toStdString());
    Detector model(findModelDirectory());
    const double threshold = config().cropConfidenceThreshold;
    const DetectionResult result = model.predict(image, threshold, true);
    std::printf("%s (%dx%d), crop confidence %.0f%%\n", qUtf8Printable(path), image.cols, image.rows, threshold * 100);
    for (size_t i = 0; i < result.detections.size(); ++i) {
        const Detection& d = result.detections[i];
        std::printf("  [%zu] %-8s %5.1f%%  box (%.0f,%.0f)-(%.0f,%.0f)\n", i, qUtf8Printable(d.label),
                    d.confidence * 100, d.box[0], d.box[1], d.box[2], d.box[3]);
    }
    int ignored = 0;
    const auto selected = selectFruit(result, false, &ignored);
    if (!selected) {
        std::printf("RESULT: no fruit found\n");
        return 2;
    }
    int ledPixels = 0;
    const cv::Mat crop = softCrop(image, result, selected->index, &ledPixels);
    std::printf("LED SPOTS: %d pixel(s) painted out%s\n", ledPixels,
                config().removeLedSpots ? "" : " (REMOVE_LED_SPOTS is off)");
    const QString out = QFileInfo(path).path() + QLatin1Char('/') + QFileInfo(path).completeBaseName() +
                        QStringLiteral("_CROPPED.png");
    cv::imwrite(QDir::toNativeSeparators(out).toStdString(), crop);
    std::printf("RESULT: picked [%d] %s %.1f%%, ignored %d other fruit(s); crop saved to %s\n", selected->index,
                qUtf8Printable(selected->label), selected->confidence * 100, ignored, qUtf8Printable(out));
    ObjectCheck objects(objectCheckDirectory());
    if (objects.available()) {
        const ObjectVerdict v = objects.check(crop, selected->label);
        std::printf("OBJECT CHECK: %s | similarity %.3f (other fruit %.3f) not-fruit %.3f other-fruit %.3f\n",
                    qUtf8Printable(v.describe()), v.similarity, v.otherSimilarity, v.unknownProb, v.fruitProb);
    } else {
        std::printf("OBJECT CHECK: not available (%s)\n", qUtf8Printable(objects.reason()));
    }
    return 0;
}

int checkSensors() {
    QStringList ports;
    for (const QSerialPortInfo& p : QSerialPortInfo::availablePorts())
        ports << QStringLiteral("('%1', '%2')").arg(p.portName(), p.description());
    std::printf("Windows serial ports: [%s]\n", qUtf8Printable(ports.join(QStringLiteral(", "))));
    std::fflush(stdout);
    Event stop;
    GasMonitor monitor(stop);
    monitor.start();
    for (int i = 0; i < 20; ++i) {
        QThread::sleep(2);
        std::printf("%s\n", QJsonDocument(monitor.snapshot().toJson()).toJson(QJsonDocument::Compact).constData());
        std::fflush(stdout);
    }
    stop.set();
    monitor.join(2);
    return 0;
}

int runScanner(QApplication& app) {
#ifdef _WIN32
    disableConsoleQuickEdit();
#endif
    setupLogging();
    // only one SmartShelf can own the cameras / serial ports
    QLockFile instanceLock(baseDir().filePath(QStringLiteral("smartshelf.lock")));
    instanceLock.setStaleLockTime(0);
    // after a hard refresh the old one might still be finishing an upload
    if (!instanceLock.tryLock(g_restarted ? 60000 : 0))
        throw std::runtime_error("SmartShelf is already running -- close the other window first.");
    terminalStatus(QStringLiteral("APP"), kAppVersion + QStringLiteral(" starting"));
    const QString modelPath = findModelDirectory();
    const Config& c = config();
    if (!QDir().mkpath(c.localSaveDirectory))
        throw std::runtime_error(("Cannot create " + c.localSaveDirectory).toStdString());

    Event stop;
    CameraList cameras;
    GasMonitor gas(stop);
    UploadWorker uploads(stop);
    std::unique_ptr<Detector> model;  // before scanner so it outlives it
    std::unique_ptr<ObjectCheck> objects;
    std::unique_ptr<Scanner> scanner;
    std::unique_ptr<QThread> setupCheck;
    int code = 0;
    std::exception_ptr failure;
    try {
        std::printf("Loading OpenVINO YOLO segmentation model...\n");
        std::fflush(stdout);
        model = std::make_unique<Detector>(modelPath);
        model->predict(cv::Mat::zeros(480, 640, CV_8UC3), c.yoloConfidenceThreshold, true);
        bool matches = false;
        for (const QString& n : model->names()) matches = matches || kFruitLabels.contains(n);
        if (!matches) throw std::invalid_argument("FRUIT_LABELS does not match the model class names");
        for (const auto& [angle, index] : c.cameraIndices) {
            try {
                cameras.emplace_back(angle, std::make_unique<Camera>(index, stop));
            } catch (const std::exception& e) {
                std::printf("Camera unavailable (%s): %s\n", qUtf8Printable(angle), e.what());
            }
        }
        if (cameras.empty()) throw std::runtime_error("No cameras opened. Connect a camera and restart SmartShelf.");
        gas.start();
        setupCheck.reset(QThread::create(checkUploadSetup));
        setupCheck->start();
        uploads.start();
        if (c.objectCheckEnabled) {
            std::printf("Loading object check (CLIP)...\n");
            std::fflush(stdout);
            objects = std::make_unique<ObjectCheck>(objectCheckDirectory());
            terminalStatus(QStringLiteral("SETUP"),
                           objects->available()
                               ? QStringLiteral("Object check ready: only avocados and pears are scanned")
                               : QStringLiteral("Object check NOT available (%1): every detection is scanned").arg(objects->reason()));
        }
        scanner = std::make_unique<Scanner>(*model, cameras, gas, uploads, stop, objects.get());
        scanner->start();

        MainWindow window(*scanner, cameras, gas, uploads, stop, model->names());
        if (qEnvironmentVariableIsEmpty("SMARTSHELF_TEST_SIZE")) window.showMaximized(); else window.show();
        code = app.exec();
        stop.set();
        if (scanner->isRunning()) {
            std::printf("Finishing current capture before exit...\n");
            std::fflush(stdout);
        }
        scanner->join();  // has to finish before the model is destroyed
        scanner.reset();
    } catch (...) {
        failure = std::current_exception();
    }
    // finally
    stop.set();
    if (scanner) {
        scanner->join();
        scanner.reset();
    }
    bool abandoned = false;
    if (uploads.isRunning()) {
        // on shutdown give a running upload a short grace period, anything unfinished
        // gets resent next start (same batch_id)
        std::printf("Waiting up to %.0fs for the current upload...\n", c.shutdownUploadWait);
        std::fflush(stdout);
        uploads.notify();
        uploads.wait(c.shutdownUploadWait);
        abandoned = uploads.isRunning();
    }
    for (auto& [angle, camera] : cameras) camera->join();
    gas.join(2);
    launchRestartIfRequested();  // cameras + serial ports are released by now
    if (abandoned || (setupCheck && setupCheck->isRunning())) {
        // request still in flight, it gets resent next start.
        // exit without destructors so no running thread gets destroyed
        if (failure) {
            try {
                std::rethrow_exception(failure);
            } catch (const std::exception& e) {
                reportFatal(QString::fromUtf8(e.what()));
                code = 1;
            }
        }
        shutdownLogging();
        std::fflush(nullptr);
        std::_Exit(code);
    }
    if (failure) std::rethrow_exception(failure);
    return code;
}

}  // namespace

int main(int argc, char* argv[]) {
    std::set_terminate(onTerminate);
#ifdef _WIN32
    SetUnhandledExceptionFilter(onCrash);
#endif
    bool checkSensorsMode = false;
    QString analyzePath;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--check-runtime") g_checkRuntime = true;
        if (arg == "--check-sensors") checkSensorsMode = true;
        if (arg == "--restarted") g_restarted = true;
        if (arg == "--analyze" && i + 1 < argc) analyzePath = QString::fromLocal8Bit(argv[++i]);
    }
    // outside the try so reportFatal can still find the exe folder (errors\ log)
    // if startup fails
    const bool consoleOnly = g_checkRuntime || checkSensorsMode || !analyzePath.isEmpty();
    std::unique_ptr<QCoreApplication> app = consoleOnly ? std::make_unique<QCoreApplication>(argc, argv)
                                                        : std::make_unique<QApplication>(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("SmartShelf"));
    if (!consoleOnly) {
        QApplication::setStyle(QStringLiteral("Fusion"));
        QApplication::styleHints()->setColorScheme(Qt::ColorScheme::Light);
        QPalette palette;
        palette.setColor(QPalette::Window, theme::cream100);
        palette.setColor(QPalette::Base, theme::cream50);
        palette.setColor(QPalette::AlternateBase, theme::cream200);
        palette.setColor(QPalette::Button, theme::forest50);
        palette.setColor(QPalette::WindowText, theme::ink);
        palette.setColor(QPalette::Text, theme::ink);
        palette.setColor(QPalette::ButtonText, theme::forest800);
        palette.setColor(QPalette::Highlight, theme::forest700);
        palette.setColor(QPalette::HighlightedText, theme::cream50);
        palette.setColor(QPalette::ToolTipBase, theme::cream50);
        palette.setColor(QPalette::ToolTipText, theme::ink);
        QApplication::setPalette(palette);
        QApplication::setFont(theme::body(11));
    }
    try {
        loadConfig();
        for (int i = 1; i < argc; ++i)  // hard refresh from customer mode, go straight back into it
            if (std::string(argv[i]) == "--customer-mode") config().startInCustomerMode = true;
        if (!analyzePath.isEmpty()) return analyzeImage(analyzePath);
        if (consoleOnly) return g_checkRuntime ? checkRuntime() : checkSensors();
        std::printf("Configuration: %s\n", qUtf8Printable(QDir::toNativeSeparators(config().configPath)));
        std::fflush(stdout);
        const int code = runScanner(*static_cast<QApplication*>(app.get()));
        shutdownLogging();
        return code;
    } catch (const std::exception& e) {
        reportFatal(QString::fromUtf8(e.what()));
        shutdownLogging();
        return 1;
    }
}
