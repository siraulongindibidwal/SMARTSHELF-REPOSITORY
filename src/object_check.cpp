#include "object_check.h"

#include "common.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>

namespace smartshelf {

QString objectCheckDirectory() { return baseDir().filePath(QStringLiteral("smartshelf_object_check")); }

QString withArticle(const QString& noun) {
    if (noun.isEmpty()) return noun;
    const QChar f = noun.front().toLower();
    const bool vowel = f == QLatin1Char('a') || f == QLatin1Char('e') || f == QLatin1Char('i') ||
                       f == QLatin1Char('o') || f == QLatin1Char('u');
    if (noun == QLatin1String("grapes")) return noun;
    return (vowel ? QStringLiteral("an ") : QStringLiteral("a ")) + noun;
}

QString ObjectVerdict::kindName() const {
    switch (kind) {
        case Kind::Supported: return QStringLiteral("supported");
        case Kind::OtherFruit: return QStringLiteral("other_fruit");
        case Kind::UnknownItem: return QStringLiteral("unknown_item");
        case Kind::Unrecognized: return QStringLiteral("unrecognized");
    }
    return QString();
}

QString ObjectVerdict::describe() const {
    const QString numbers = QStringLiteral("match %1 · not-fruit %2%").arg(fixed(similarity, 2)).arg(
        static_cast<int>(std::lround(unknownProb * 100)));
    switch (kind) {
        case Kind::Supported: return QStringLiteral("Recognized %1 (%2)").arg(label, numbers);
        case Kind::OtherFruit:
            return QStringLiteral("Not supported yet: %1 (%2)").arg(name.isEmpty() ? QStringLiteral("other fruit") : name, numbers);
        case Kind::UnknownItem: return QStringLiteral("Unknown item: looks like %1 (%2)").arg(withArticle(name), numbers);
        case Kind::Unrecognized: return QStringLiteral("Not recognized clearly (%1)").arg(numbers);
    }
    return QString();
}

QJsonObject ObjectVerdict::toJson() const {
    auto r3 = [](double v) { return std::round(v * 1000) / 1000; };
    return QJsonObject{{QStringLiteral("verdict"), kindName()},
                       {QStringLiteral("label"), label},
                       {QStringLiteral("closest"), name},
                       {QStringLiteral("similarity"), r3(similarity)},
                       {QStringLiteral("other_fruit_similarity"), r3(otherSimilarity)},
                       {QStringLiteral("not_fruit_probability"), r3(unknownProb)},
                       {QStringLiteral("other_fruit_probability"), r3(fruitProb)}};
}

ObjectCheck::ObjectCheck(const QString& directory) {
    try {
        const QDir dir(directory);
        const QString xml = dir.filePath(QStringLiteral("clip_vision.xml"));
        const QString onnx = dir.filePath(QStringLiteral("clip_vision.onnx"));
        const QString model = QFile::exists(xml) ? xml : onnx;
        if (!QFile::exists(model)) {
            reason_ = QStringLiteral("model not found in ") + directory;
            return;
        }
        const QJsonObject meta = readJson(dir.filePath(QStringLiteral("classes.json")));
        logitScale_ = static_cast<float>(meta.value(QStringLiteral("logit_scale")).toDouble(100));
        const QJsonArray mean = meta.value(QStringLiteral("mean")).toArray();
        const QJsonArray sd = meta.value(QStringLiteral("std")).toArray();
        for (int i = 0; i < 3 && mean.size() == 3 && sd.size() == 3; ++i) {
            mean_[i] = static_cast<float>(mean.at(i).toDouble());
            std_[i] = static_cast<float>(sd.at(i).toDouble());
        }
        for (const QJsonValue& v : meta.value(QStringLiteral("classes")).toArray()) {
            const QJsonObject o = v.toObject();
            TextClass c{o.value(QStringLiteral("name")).toString(), o.value(QStringLiteral("group")).toString(), {}};
            for (const QJsonValue& x : o.value(QStringLiteral("embedding")).toArray())
                c.embedding.push_back(static_cast<float>(x.toDouble()));
            classes_.push_back(std::move(c));
        }
        if (classes_.empty()) throw std::runtime_error("classes.json has no classes");
        dim_ = static_cast<int>(classes_.front().embedding.size());

        const QJsonObject bank = meta.value(QStringLiteral("bank")).toObject();
        const int pears = bank.value(QStringLiteral("pear")).toInt(), avocados = bank.value(QStringLiteral("avocado")).toInt();
        QFile bin(dir.filePath(bank.value(QStringLiteral("file")).toString(QStringLiteral("bank.bin"))));
        if (!bin.open(QIODevice::ReadOnly)) throw std::runtime_error("bank.bin missing");
        const QByteArray raw = bin.readAll();
        const qsizetype need = static_cast<qsizetype>(pears + avocados) * dim_ * static_cast<qsizetype>(sizeof(float));
        if (pears <= 0 || avocados <= 0 || raw.size() != need) throw std::runtime_error("bank.bin size does not match classes.json");
        const float* f = reinterpret_cast<const float*>(raw.constData());
        bankPear_.assign(f, f + static_cast<size_t>(pears) * dim_);
        bankAvocado_.assign(f + static_cast<size_t>(pears) * dim_, f + static_cast<size_t>(pears + avocados) * dim_);

        compiled_ = core_.compile_model(QDir::toNativeSeparators(model).toStdString(), "CPU",
                                        ov::hint::performance_mode(ov::hint::PerformanceMode::LATENCY));
        request_ = compiled_.create_infer_request();
        available_ = true;
    } catch (const std::exception& e) {
        reason_ = QString::fromUtf8(e.what());
        available_ = false;
    }
}

ObjectVerdict ObjectCheck::check(const cv::Mat& cropBgr, const QString& yoloLabel) {
    const Config& c = config();
    ObjectVerdict v;
    v.label = yoloLabel;
    v.at = monotonic();
    if (!available_ || cropBgr.empty()) return v;  // can't check -> never block the scan

    // pad to square (keeps the whole object), 224x224, CLIP normalisation, NCHW
    const int side = std::max(cropBgr.cols, cropBgr.rows);
    cv::Mat square(side, side, CV_8UC3, cv::Scalar(0, 0, 0));
    cropBgr.copyTo(square(cv::Rect((side - cropBgr.cols) / 2, (side - cropBgr.rows) / 2, cropBgr.cols, cropBgr.rows)));
    cv::Mat resized;
    cv::resize(square, resized, cv::Size(224, 224), 0, 0, cv::INTER_CUBIC);
    ov::Tensor input = request_.get_input_tensor();
    float* x = input.data<float>();
    const int plane = 224 * 224;
    for (int y = 0; y < 224; ++y) {
        const cv::Vec3b* row = resized.ptr<cv::Vec3b>(y);
        for (int xx = 0; xx < 224; ++xx) {
            const cv::Vec3b& p = row[xx];  // B, G, R
            const int i = y * 224 + xx;
            x[i] = (p[2] / 255.0f - mean_[0]) / std_[0];
            x[plane + i] = (p[1] / 255.0f - mean_[1]) / std_[1];
            x[2 * plane + i] = (p[0] / 255.0f - mean_[2]) / std_[2];
        }
    }
    request_.infer();
    const ov::Tensor out = request_.get_output_tensor();
    const float* embedding = out.data<const float>();
    std::vector<float> e(embedding, embedding + dim_);
    double norm = 0;
    for (float a : e) norm += double(a) * a;
    norm = std::sqrt(std::max(norm, 1e-12));
    for (float& a : e) a = static_cast<float>(a / norm);

    auto nearest = [&](const std::vector<float>& bank) {
        double best = -1;
        for (size_t r = 0; r + dim_ <= bank.size(); r += dim_) {
            double s = 0;
            for (int k = 0; k < dim_; ++k) s += double(bank[r + k]) * e[k];
            best = std::max(best, s);
        }
        return best;
    };
    const bool avocado = yoloLabel.compare(QLatin1String("avocado"), Qt::CaseInsensitive) == 0;
    v.similarity = nearest(avocado ? bankAvocado_ : bankPear_);
    v.otherSimilarity = nearest(avocado ? bankPear_ : bankAvocado_);

    // zero-shot text classes: softmax over all of them, summed per group
    std::vector<double> logits;
    for (const TextClass& t : classes_) {
        double s = 0;
        for (int k = 0; k < dim_; ++k) s += double(t.embedding[k]) * e[k];
        logits.push_back(logitScale_ * s);
    }
    const double mx = *std::max_element(logits.begin(), logits.end());
    double sum = 0;
    for (double& l : logits) sum += (l = std::exp(l - mx));
    double supported = 0;
    double bestUnknown = -1, bestFruit = -1;
    QString unknownName, fruitName;
    for (size_t i = 0; i < classes_.size(); ++i) {
        const double p = logits[i] / sum;
        if (classes_[i].group == QLatin1String("unknown")) {
            v.unknownProb += p;
            if (p > bestUnknown) bestUnknown = p, unknownName = classes_[i].name;
        } else if (classes_[i].group == QLatin1String("fruit")) {
            if (p > bestFruit) bestFruit = p, fruitName = classes_[i].name;
        } else {
            supported += p;
        }
    }
    v.fruitProb = std::max(0.0, bestFruit);

    (void)supported;
    if (v.unknownProb >= c.objectUnknownProbability) {
        // 1. clearly not a fruit (person, leg, webcam...)
        v.kind = ObjectVerdict::Kind::UnknownItem;
        v.name = unknownName;
    } else if (v.fruitProb >= c.objectOtherFruitProbability && v.similarity < c.objectSureSimilarity) {
        // 2. clearly another fruit (limes look a lot like avocados), unless it's really
        //    close to our own photos
        v.kind = ObjectVerdict::Kind::OtherFruit;
        v.name = fruitName;
    } else if (v.similarity >= c.objectMinSimilarity) {
        // 3. looks like our pears / avocados
        v.kind = ObjectVerdict::Kind::Supported;
        v.name = yoloLabel;
    } else if (v.fruitProb >= 0.5) {
        // 4. probably another fruit
        v.kind = ObjectVerdict::Kind::OtherFruit;
        v.name = fruitName;
    } else {
        // 5. doesn't look like ours but not clearly anything else either (dim light, hand
        //    over it), so don't call it "apple"
        v.kind = ObjectVerdict::Kind::Unrecognized;
        v.name = yoloLabel;
    }
    return v;
}

}  // namespace smartshelf
