#include "detector.h"

#include "common.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>

#include <opencv2/imgproc.hpp>
#include <opencv2/photo.hpp>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace smartshelf {

namespace {

constexpr float kNmsIou = 0.7f;  // ultralytics default
constexpr int kMaxDet = 20;
constexpr float kMaxWh = 7680.f;  // class offset for class-aware NMS

struct Letterbox {
    cv::Mat image;  // 640x640 BGR
    float gain = 1;
    int padLeft = 0;
    int padTop = 0;
};

// python round() (half to even), ultralytics uses it for the padding
int pyRound(double v) { return static_cast<int>(std::nearbyint(v)); }

Letterbox letterbox(const cv::Mat& bgr) {
    const int size = kModelImageSize;
    Letterbox lb;
    const int h = bgr.rows, w = bgr.cols;
    lb.gain = std::min(static_cast<float>(size) / h, static_cast<float>(size) / w);
    const int newW = pyRound(w * lb.gain), newH = pyRound(h * lb.gain);
    const double dw = (size - newW) / 2.0, dh = (size - newH) / 2.0;
    cv::Mat resized;
    if (newW != w || newH != h)
        cv::resize(bgr, resized, cv::Size(newW, newH), 0, 0, cv::INTER_LINEAR);
    else
        resized = bgr;
    const int top = pyRound(dh - 0.1), bottom = pyRound(dh + 0.1);
    const int left = pyRound(dw - 0.1), right = pyRound(dw + 0.1);
    cv::copyMakeBorder(resized, lb.image, top, bottom, left, right, cv::BORDER_CONSTANT,
                       cv::Scalar(114, 114, 114));
    lb.padLeft = left;
    lb.padTop = top;
    return lb;
}

QStringList readNames(const QString& directory, const std::shared_ptr<ov::Model>& model) {
    QStringList names;
    QFile yaml(QDir(directory).filePath(QStringLiteral("metadata.yaml")));
    if (yaml.open(QIODevice::ReadOnly | QIODevice::Text)) {
        static const QRegularExpression entry(QStringLiteral(R"(^\s+(\d+)\s*:\s*(.+?)\s*$)"));
        bool inNames = false;
        const QStringList lines = QString::fromUtf8(yaml.readAll()).split(QLatin1Char('\n'));
        for (const QString& raw : lines) {
            QString line = raw;
            line.remove(QLatin1Char('\r'));
            if (line.startsWith(QLatin1String("names:"))) {
                inNames = true;
                continue;
            }
            if (!inNames) continue;
            const auto m = entry.match(line);
            if (!m.hasMatch()) {
                if (!line.trimmed().isEmpty() && !line.startsWith(QLatin1Char(' '))) break;
                continue;
            }
            const int id = m.captured(1).toInt();
            QString name = m.captured(2);
            if (name.size() >= 2 && (name.front() == QLatin1Char('\'') || name.front() == QLatin1Char('"')))
                name = name.mid(1, name.size() - 2);
            while (names.size() <= id) names << QString();
            names[id] = name.trimmed().toLower();
        }
    }
    if (names.isEmpty()) {
        // ultralytics also puts the labels in the IR runtime info
        try {
            const auto labels = model->get_rt_info<std::string>("model_info", "labels");
            for (const QString& n : QString::fromStdString(labels).split(QLatin1Char(' '), Qt::SkipEmptyParts))
                names << n.toLower();
        } catch (const std::exception&) {
        }
    }
    return names;
}

}  // namespace

QString findModelDirectory() {
    const QString name = QStringLiteral("smartshelf_best_openvino_model");
    const QString candidate = baseDir().filePath(name);
    if (QDir(candidate).exists()) return candidate;
    throw std::runtime_error(("Model folder missing. Checked: " + candidate).toStdString());
}

Detector::Detector(const QString& modelDirectory) {
    const QStringList xmls = QDir(modelDirectory).entryList({QStringLiteral("*.xml")}, QDir::Files);
    if (xmls.isEmpty()) throw std::runtime_error(("No OpenVINO .xml model in " + modelDirectory).toStdString());
    const QString xml = QDir(modelDirectory).filePath(xmls.front());
    auto model = core_.read_model(xml.toStdString());
    names_ = readNames(modelDirectory, model);

    const auto input = model->input();
    if (input.get_partial_shape().is_dynamic())
        model->reshape({{input.get_any_name(), ov::PartialShape{1, 3, kModelImageSize, kModelImageSize}}});
    if (model->input().get_element_type() != ov::element::f32)
        throw std::runtime_error("Model input must be float32 (export with half=False or the default)");

    const auto& outputs = model->outputs();
    for (size_t i = 0; i < outputs.size(); ++i) {
        const auto rank = outputs[i].get_partial_shape().rank().get_length();
        if (rank == 3) detOutput_ = i;
        if (rank == 4) protoOutput_ = i;
    }
    // 1 CPU stream + latency hint, scanner only runs one image at a time
    compiled_ = core_.compile_model(model, "CPU", ov::hint::performance_mode(ov::hint::PerformanceMode::LATENCY));
    request_ = compiled_.create_infer_request();
}

DetectionResult Detector::predict(const cv::Mat& bgr, double confidence, bool wantMasks) {
    if (bgr.empty() || bgr.type() != CV_8UC3) throw std::invalid_argument("predict needs a BGR image");
    const Letterbox lb = letterbox(bgr);
    const int size = kModelImageSize;

    // HWC BGR uint8 -> NCHW RGB float32 / 255, straight into the tensor
    ov::Tensor input(ov::element::f32, {1, 3, static_cast<size_t>(size), static_cast<size_t>(size)});
    float* data = input.data<float>();
    cv::Mat rgb;
    cv::cvtColor(lb.image, rgb, cv::COLOR_BGR2RGB);
    std::vector<cv::Mat> planes = {cv::Mat(size, size, CV_32F, data), cv::Mat(size, size, CV_32F, data + size * size),
                                   cv::Mat(size, size, CV_32F, data + 2 * size * size)};
    cv::Mat floatImage;
    rgb.convertTo(floatImage, CV_32FC3, 1.0 / 255.0);
    cv::split(floatImage, planes);

    request_.set_input_tensor(input);
    request_.infer();

    // detections: [1, 4 + nc + nm, N] like ultralytics
    ov::Tensor det = request_.get_output_tensor(detOutput_);  // non-const, data<float>() on const is deprecated
    const ov::Shape shape = det.get_shape();
    const int channels = static_cast<int>(shape[1]);
    const int anchors = static_cast<int>(shape[2]);
    int maskDim = 0, protoH = 0, protoW = 0;
    const float* proto = nullptr;
    ov::Tensor protoTensor;
    if (protoOutput_) {
        protoTensor = request_.get_output_tensor(*protoOutput_);
        const ov::Shape ps = protoTensor.get_shape();
        maskDim = static_cast<int>(ps[1]);
        protoH = static_cast<int>(ps[2]);
        protoW = static_cast<int>(ps[3]);
        proto = protoTensor.data<float>();
    }
    const int classes = channels - 4 - maskDim;
    if (classes <= 0) throw std::runtime_error("Unexpected YOLO output shape");
    const float* out = det.data<float>();
    auto at = [&](int c, int a) { return out[static_cast<size_t>(c) * anchors + a]; };

    struct Candidate {
        Box box;  // letterboxed xyxy
        float conf;
        int cls;
        int anchor;
    };
    std::vector<Candidate> candidates;
    for (int a = 0; a < anchors; ++a) {
        int best = 0;
        float score = at(4, a);
        for (int c = 1; c < classes; ++c) {
            const float s = at(4 + c, a);
            if (s > score) {
                score = s;
                best = c;
            }
        }
        if (score <= confidence) continue;
        const float cx = at(0, a), cy = at(1, a), w = at(2, a), h = at(3, a);
        candidates.push_back({{cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2}, score, best, a});
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate& x, const Candidate& y) { return x.conf > y.conf; });
    if (candidates.size() > 30000) candidates.resize(30000);

    // class-aware NMS, different classes never suppress each other
    std::vector<Candidate> kept;
    for (const Candidate& c : candidates) {
        bool suppressed = false;
        for (const Candidate& k : kept) {
            if (k.cls != c.cls) continue;
            if (boxIou(k.box, c.box) > kNmsIou) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) kept.push_back(c);
        if (static_cast<int>(kept.size()) >= kMaxDet) break;
    }

    DetectionResult result;
    result.frameSize = bgr.size();
    const float frameW = static_cast<float>(bgr.cols), frameH = static_cast<float>(bgr.rows);
    // same as ultralytics scale_boxes (pad recomputed from gain)
    const float padX = static_cast<float>(pyRound((size - frameW * lb.gain) / 2 - 0.1));
    const float padY = static_cast<float>(pyRound((size - frameH * lb.gain) / 2 - 0.1));
    for (const Candidate& c : kept) {
        Detection d;
        d.box = {std::clamp((c.box[0] - padX) / lb.gain, 0.f, frameW),
                 std::clamp((c.box[1] - padY) / lb.gain, 0.f, frameH),
                 std::clamp((c.box[2] - padX) / lb.gain, 0.f, frameW),
                 std::clamp((c.box[3] - padY) / lb.gain, 0.f, frameH)};
        d.confidence = c.conf;
        d.classId = c.cls;
        d.label = c.cls < names_.size() ? names_.at(c.cls) : QString::number(c.cls);
        d.coeffs.resize(maskDim);
        for (int m = 0; m < maskDim; ++m) d.coeffs[m] = at(4 + classes + m, c.anchor);
        result.detections.push_back(std::move(d));
    }

    if (wantMasks && proto) {
        // like process_mask_native: logits at proto res, strip letterbox pad, bilinear
        // upsample to the frame, zero outside the box, > 0
        const cv::Mat protoMat(maskDim, protoH * protoW, CV_32F, const_cast<float*>(proto));
        const float g = std::min(static_cast<float>(protoH) / frameH, static_cast<float>(protoW) / frameW);
        const int padW = static_cast<int>((protoW - frameW * g) / 2);
        const int padH = static_cast<int>((protoH - frameH * g) / 2);
        const cv::Rect inner(padW, padH, protoW - 2 * padW, protoH - 2 * padH);
        for (const Detection& d : result.detections) {
            const cv::Mat coeffs(1, maskDim, CV_32F, const_cast<float*>(d.coeffs.data()));
            const cv::Mat product = coeffs * protoMat;  // 1 x (protoH*protoW)
            const cv::Mat logits = product.reshape(1, protoH);
            cv::Mat full;
            cv::resize(logits(inner), full, bgr.size(), 0, 0, cv::INTER_LINEAR);
            cv::Mat mask = cv::Mat::zeros(bgr.size(), CV_8U);
            // crop_mask keeps x1 <= c < x2, same for rows
            const int x1 = std::clamp(static_cast<int>(std::ceil(d.box[0])), 0, bgr.cols);
            const int y1 = std::clamp(static_cast<int>(std::ceil(d.box[1])), 0, bgr.rows);
            const int x2 = std::clamp(static_cast<int>(std::ceil(d.box[2])), 0, bgr.cols);
            const int y2 = std::clamp(static_cast<int>(std::ceil(d.box[3])), 0, bgr.rows);
            if (x2 > x1 && y2 > y1) {
                const cv::Rect roi(x1, y1, x2 - x1, y2 - y1);
                const cv::Mat positive = full(roi) > 0.0f;  // 255 / 0
                cv::Mat target = mask(roi);                   // view, written in place
                positive.convertTo(target, CV_8U, 1.0 / 255.0);
            }
            result.masks.push_back(mask);
        }
    }
    return result;
}

double boxIou(const Box& a, const Box& b) {
    const double ix = std::max(0.0, static_cast<double>(std::min(a[2], b[2]) - std::max(a[0], b[0])));
    const double iy = std::max(0.0, static_cast<double>(std::min(a[3], b[3]) - std::max(a[1], b[1])));
    const double inter = ix * iy;
    const double uni = static_cast<double>(a[2] - a[0]) * (a[3] - a[1]) +
                       static_cast<double>(b[2] - b[0]) * (b[3] - b[1]) - inter;
    return uni > 0 ? inter / uni : 0.0;
}

std::optional<SelectedFruit> selectFruit(const DetectionResult& result, bool rejectMultiple, int* ignoredFruits) {
    if (ignoredFruits) *ignoredFruits = 0;
    struct C {
        double conf;
        int index;
        QString label;
        Box box;
    };
    std::vector<C> candidates;
    for (int i = 0; i < static_cast<int>(result.detections.size()); ++i) {
        const Detection& d = result.detections[i];
        if (kFruitLabels.contains(d.label)) candidates.push_back({d.confidence, i, d.label, d.box});
    }
    if (candidates.empty()) return std::nullopt;
    std::stable_sort(candidates.begin(), candidates.end(), [](const C& x, const C& y) { return x.conf > y.conf; });
    const C& best = candidates.front();
    // boxes overlapping the best one are the same fruit (yolo dupes, sometimes even the
    // other class). only a separate, fairly confident box counts as a second fruit
    auto separateFruit = [&best](const C& c) {
        return boxIou(best.box, c.box) < config().duplicateIou && c.conf >= std::max(config().secondFruitMinConfidence, 0.5 * best.conf);
    };
    if (rejectMultiple) {
        for (size_t i = 1; i < candidates.size(); ++i)
            if (separateFruit(candidates[i]))
                throw std::invalid_argument("Multiple fruits detected; place only one fruit in the station");
        return SelectedFruit{best.index, best.label, best.conf};
    }
    // main fruit = the one on the tray: big (close to camera) and near the centre.
    // only confident boxes compete so a faint false detection can't win on size alone
    auto area = [](const Box& b) { return double(b[2] - b[0]) * double(b[3] - b[1]); };
    const double fw = std::max(1, result.frameSize.width), fh = std::max(1, result.frameSize.height);
    auto score = [&](const C& c) {
        const double cx = (c.box[0] + c.box[2]) / 2.0 / fw - 0.5;  // -0.5 .. 0.5
        const double cy = (c.box[1] + c.box[3]) / 2.0 / fh - 0.5;
        const double offCentre = std::min(1.0, std::sqrt(cx * cx + cy * cy) / 0.7071);
        return area(c.box) * (1.0 - 0.6 * offCentre);
    };
    const double minConf = std::max(config().secondFruitMinConfidence, 0.5 * best.conf);
    const C* pick = &best;
    for (const C& c : candidates)
        if ((c.conf >= minConf || &c == &best) && score(c) > score(*pick)) pick = &c;
    // count the separate fruits we skipped (dupes of the pick don't count)
    int ignored = 0;
    for (const C& c : candidates)
        if (&c != pick && c.conf >= minConf && boxIou(pick->box, c.box) < config().duplicateIou) ++ignored;
    if (ignoredFruits) *ignoredFruits = ignored;
    return SelectedFruit{pick->index, pick->label, pick->conf};
}

int paintOutLedSpots(cv::Mat& bgr, double maxArea) {
    if (bgr.empty() || bgr.type() != CV_8UC3) return 0;
    cv::Mat hsv;
    cv::cvtColor(bgr, hsv, cv::COLOR_BGR2HSV);
    // bright saturated red. opencv hue is 0-180 and red wraps around 0
    cv::Mat low, high, red;
    cv::inRange(hsv, cv::Scalar(0, 110, 170), cv::Scalar(10, 255, 255), low);
    cv::inRange(hsv, cv::Scalar(170, 110, 170), cv::Scalar(180, 255, 255), high);
    red = low | high;
    if (cv::countNonZero(red) == 0) return 0;
    // LED centre is blown out (almost white), count it if it's right next to the red glow
    cv::Mat white, nearRed;
    cv::inRange(hsv, cv::Scalar(0, 0, 245), cv::Scalar(180, 70, 255), white);
    cv::dilate(red, nearRed, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));
    const cv::Mat core = white & nearRed;
    red |= core;
    // very bright pure red = LED, not the fruit. reddish avocado skin stays under V ~210
    // on our station cameras, and glare next to orange skin is white not red
    cv::Mat hotLow, hotHigh;
    cv::inRange(hsv, cv::Scalar(0, 150, 235), cv::Scalar(6, 255, 255), hotLow);
    cv::inRange(hsv, cv::Scalar(172, 150, 235), cv::Scalar(180, 255, 255), hotHigh);
    const cv::Mat hot = hotLow | hotHigh;

    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(red, labels, stats, centroids, 8, CV_32S);
    std::vector<int> hotCount(n, 0);
    for (int y = 0; y < labels.rows; ++y) {
        const int* l = labels.ptr<int>(y);
        const uchar* h = hot.ptr<uchar>(y);
        for (int x = 0; x < labels.cols; ++x)
            if (l[x] > 0 && h[x]) ++hotCount[l[x]];
    }
    cv::Mat paint = cv::Mat::zeros(red.size(), CV_8U);
    for (int i = 1; i < n; ++i) {
        const int area = stats.at<int>(i, cv::CC_STAT_AREA);
        if (area >= 12 && area <= maxArea && hotCount[i] >= 5) paint.setTo(255, labels == i);
    }
    if (cv::countNonZero(paint) == 0) return 0;
    // include the soft edge of the glow
    cv::dilate(paint, paint, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
    cv::Mat out;
    cv::inpaint(bgr, paint, out, 5, cv::INPAINT_TELEA);
    bgr = out;
    return cv::countNonZero(paint);
}

cv::Mat softCrop(const cv::Mat& frame, const DetectionResult& result, int index, int* ledPixels) {
    if (ledPixels) *ledPixels = 0;
    if (index < 0 || index >= static_cast<int>(result.masks.size()))
        throw std::invalid_argument("No segmentation mask; use a trained YOLO segmentation export");
    cv::Mat binary = result.masks[index].clone();  // clone, edited below
    if (binary.size() != frame.size())
        throw std::invalid_argument("Mask dimensions do not match the frame with retina_masks=True");
    // 1. cut every other fruit (not dupes of this one) out of the mask with a small margin,
    // so a neighbouring / background fruit touching it doesn't end up in the crop
    if (index < static_cast<int>(result.detections.size())) {
        const Box& mine = result.detections[index].box;
        const cv::Mat grow = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(15, 15));
        for (int j = 0; j < static_cast<int>(result.masks.size()) && j < static_cast<int>(result.detections.size()); ++j) {
            const Detection& other = result.detections[j];
            if (j == index || !kFruitLabels.contains(other.label) || boxIou(mine, other.box) >= config().duplicateIou) continue;
            cv::Mat otherMask;
            cv::dilate(result.masks[j], otherMask, grow);
            binary.setTo(0, otherMask);
        }
    }
    // 2. keep only the biggest connected blob, drops specks (reflections, edge of a
    // neighbouring fruit inside the box)
    {
        cv::Mat labels, stats, centroids;
        const int n = cv::connectedComponentsWithStats(binary, labels, stats, centroids, 8, CV_32S);
        if (n > 2) {
            int largest = 1;
            for (int i = 2; i < n; ++i)
                if (stats.at<int>(i, cv::CC_STAT_AREA) > stats.at<int>(largest, cv::CC_STAT_AREA)) largest = i;
            cv::Mat keep = labels == largest;  // 255 / 0
            keep.convertTo(binary, CV_8U, 1.0 / 255.0);
        }
    }
    // 3. fill small holes (glare, sticker) so the freshness model sees the whole surface.
    // big openings are left alone
    {
        std::vector<std::vector<cv::Point>> contours;
        std::vector<cv::Vec4i> hierarchy;
        cv::findContours(binary.clone(), contours, hierarchy, cv::RETR_CCOMP, cv::CHAIN_APPROX_SIMPLE);
        const double total = cv::countNonZero(binary);
        for (int i = 0; i < static_cast<int>(contours.size()); ++i)
            if (hierarchy[i][3] >= 0 && cv::contourArea(contours[i]) < 0.10 * total)
                cv::drawContours(binary, contours, i, cv::Scalar(1), cv::FILLED);
    }
    const cv::Rect bounds = cv::boundingRect(binary);
    if (bounds.width == 0 || bounds.height == 0) throw std::invalid_argument("Empty fruit mask");

    const int kernel = config().maskBlurKernel;
    const int radius = kernel / 2;
    const int H = binary.rows, W = binary.cols;
    // keep alpha as float after the blur, thresholding again kills the soft edge.
    // only pixels within the mask bounds + blur radius can contribute
    const int roiY0 = std::max(0, bounds.y - radius), roiY1 = std::min(H, bounds.y + bounds.height + radius);
    const int roiX0 = std::max(0, bounds.x - radius), roiX1 = std::min(W, bounds.x + bounds.width + radius);
    // one extra halo so real image edges still get the same reflect border as a full-frame blur
    const int outY0 = std::max(0, roiY0 - radius), outY1 = std::min(H, roiY1 + radius);
    const int outX0 = std::max(0, roiX0 - radius), outX1 = std::min(W, roiX1 + radius);
    cv::Mat alpha;
    binary(cv::Rect(outX0, outY0, outX1 - outX0, outY1 - outY0)).convertTo(alpha, CV_32F);
    if (kernel > 1) cv::GaussianBlur(alpha, alpha, cv::Size(kernel, kernel), 0);
    alpha = alpha(cv::Rect(roiX0 - outX0, roiY0 - outY0, roiX1 - roiX0, roiY1 - roiY0));

    cv::Mat source = frame(cv::Rect(roiX0, roiY0, roiX1 - roiX0, roiY1 - roiY0));
    if (config().removeLedSpots) {
        // the board's red LED (or its glow on the fruit) looks like a defect to the freshness
        // model, so paint it out
        cv::Mat cleaned = source.clone();
        const int painted = paintOutLedSpots(cleaned, config().ledMaxSpotShare * cv::countNonZero(binary));
        if (painted > 0) source = cleaned;
        if (ledPixels) *ledPixels = painted;
    }
    cv::Mat region;
    source.convertTo(region, CV_32FC3);
    cv::Mat alpha3;
    cv::merge(std::vector<cv::Mat>{alpha, alpha, alpha}, alpha3);
    cv::Mat product = region.mul(alpha3);
    // same as numpy astype(uint8) (truncates), values already 0..255
    cv::Mat crop(product.size(), CV_8UC3);
    product.forEach<cv::Vec3f>([&crop](const cv::Vec3f& p, const int* pos) {
        crop.at<cv::Vec3b>(pos[0], pos[1]) = cv::Vec3b(static_cast<uchar>(p[0]), static_cast<uchar>(p[1]),
                                                       static_cast<uchar>(p[2]));
    });
    // keep the 640x640 resize from the original app, backend expects it
    const bool shrinking = crop.cols >= kProcessedImageSize && crop.rows >= kProcessedImageSize;
    cv::Mat out;
    cv::resize(crop, out, cv::Size(kProcessedImageSize, kProcessedImageSize), 0, 0,
               shrinking ? cv::INTER_AREA : cv::INTER_CUBIC);
    return out;
}

}  // namespace smartshelf
