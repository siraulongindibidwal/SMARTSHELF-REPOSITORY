// YOLO seg on OpenVINO, replaces ultralytics YOLO(...).predict
// copies what ultralytics does for a -seg export with imgsz=640, rect=False, retina_masks=True:
// letterbox (gray 114), RGB/255 NCHW, class-aware NMS at IoU 0.7, max_det,
// masks at full frame res (proto logits cropped to the box, > 0)
#pragma once

#include <QString>
#include <QStringList>

#include <opencv2/core.hpp>
#include <openvino/openvino.hpp>

#include <array>
#include <optional>
#include <vector>

namespace smartshelf {

using Box = std::array<float, 4>;  // x1, y1, x2, y2

struct Detection {
    Box box{};  // in original frame pixels
    float confidence = 0;
    int classId = 0;
    QString label;              // lowercase class name
    std::vector<float> coeffs;
};

struct DetectionResult {
    std::vector<Detection> detections;  // highest confidence first
    // only filled if masks were asked for: one 0/1 CV_8U mask per detection,
    // full frame size
    std::vector<cv::Mat> masks;
    cv::Size frameSize;
};

class Detector {
public:
    // folder with the OpenVINO export (*.xml, *.bin, metadata.yaml)
    explicit Detector(const QString& modelDirectory);

    // not thread safe, only the scanner thread calls it
    DetectionResult predict(const cv::Mat& bgr, double confidence, bool masks = false);
    const QStringList& names() const { return names_; }

private:
    QStringList names_;
    ov::Core core_;
    ov::CompiledModel compiled_;
    ov::InferRequest request_;
    size_t detOutput_ = 0;
    std::optional<size_t> protoOutput_;
};

struct SelectedFruit {
    int index;
    QString label;
    double confidence;
};

// picks the fruit to scan: big (close to the camera) and near the middle, where the tray is.
// duplicate boxes and other fruit in view are skipped, ignoredFruits = how many we skipped.
// with rejectMultiple it throws std::invalid_argument on a second fruit instead (old python behaviour,
// the scanner doesn't use it)
std::optional<SelectedFruit> selectFruit(const DetectionResult& result, bool rejectMultiple = false,
                                         int* ignoredFruits = nullptr);

// soft-edged crop of the fruit (blurred mask as alpha), resized to 640x640.
// throws std::invalid_argument if the mask is missing/empty.
// with REMOVE_LED_SPOTS the LED spots get painted out first, ledPixels = how many px
cv::Mat softCrop(const cv::Mat& frame, const DetectionResult& result, int index, int* ledPixels = nullptr);

// paints out small bright saturated red spots (LED + glow) in a BGR image.
// spots bigger than maxArea px are left alone. returns pixels painted
int paintOutLedSpots(cv::Mat& bgr, double maxArea);

double boxIou(const Box& a, const Box& b);

// looks for smartshelf_best_openvino_model next to the exe
QString findModelDirectory();

}  // namespace smartshelf
