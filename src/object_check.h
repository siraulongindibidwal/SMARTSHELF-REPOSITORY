// object check: is the thing on the tray actually one of our fruits?
// YOLO only knows pear and avocado, so anything (apple, hand, webcam) comes out as one of
// those. this runs CLIP (ViT-B/32 image encoder, OpenVINO) on the yolo cut-out:
// 1. vs text classes for people / hands / devices / other stuff -> UnknownItem if they clearly win
// 2. nearest neighbour vs our own pear/avocado photos (bank.bin) -> Supported if close enough
// 3. else closest other fruit -> OtherFruit ("not supported yet"), or Unrecognized when CLIP
// still says pear/avocado but it doesn't look like ours (bad light, hand over it)
// files next to the exe: smartshelf_object_check/clip_vision.xml + .bin, classes.json, bank.bin
// (made by tools/object_check/*.py)
#pragma once

#include <QJsonObject>
#include <QString>

#include <opencv2/core.hpp>
#include <openvino/openvino.hpp>

#include <optional>
#include <vector>

namespace smartshelf {

struct ObjectVerdict {
    enum class Kind { Supported, OtherFruit, UnknownItem, Unrecognized };
    Kind kind = Kind::Supported;
    QString label;            // yolo label that was checked
    QString name;             // closest CLIP class, e.g. "apple" / "person"
    double similarity = 0;    // NN cosine to our photos of label
    double otherSimilarity = 0;  // same for the other fruit
    double unknownProb = 0;   // summed prob of the "not a fruit" classes
    double fruitProb = 0;     // prob of the top other fruit
    double at = 0;            // monotonic time

    bool supported() const { return kind == Kind::Supported; }
    QString kindName() const;  // supported / other_fruit / unknown_item / unrecognized
    QString describe() const;  // one line for the logs / calibration screen
    QJsonObject toJson() const;
};

// "an apple", "a mango"
QString withArticle(const QString& noun);

class ObjectCheck {
public:
    // loads from directory. if the folder or a file is missing, available() is false and
    // reason() says why. doesn't throw
    explicit ObjectCheck(const QString& directory);

    bool available() const { return available_; }
    const QString& reason() const { return reason_; }

    // cropBgr = yolo cut-out (softCrop). not thread safe
    ObjectVerdict check(const cv::Mat& cropBgr, const QString& yoloLabel);

private:
    struct TextClass {
        QString name, group;  // group is supported / fruit / unknown
        std::vector<float> embedding;
    };
    bool available_ = false;
    QString reason_;
    ov::Core core_;
    ov::CompiledModel compiled_;
    ov::InferRequest request_;
    std::vector<TextClass> classes_;
    float logitScale_ = 100;
    float mean_[3] = {0.48145466f, 0.4578275f, 0.40821073f};
    float std_[3] = {0.26862954f, 0.26130258f, 0.27577711f};
    int dim_ = 512;
    std::vector<float> bankPear_, bankAvocado_;  // rows of dim_ floats
};

// smartshelf_object_check next to the exe (might not exist)
QString objectCheckDirectory();

}  // namespace smartshelf
