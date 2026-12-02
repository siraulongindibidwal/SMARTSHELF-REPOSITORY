// colours/fonts from the SmartShelf website tailwind theme: cream background,
// forest greens, citrus accent, Playfair Display + DM Sans
#pragma once

#include <QColor>
#include <QFont>
#include <QFontDatabase>
#include <QString>

namespace smartshelf::theme {

inline const QColor cream50{0xfd, 0xfb, 0xf6};
inline const QColor cream100{0xfa, 0xf6, 0xec};
inline const QColor cream200{0xf3, 0xec, 0xd8};
inline const QColor forest50{0xee, 0xf5, 0xee};
inline const QColor forest100{0xd6, 0xe8, 0xd8};
inline const QColor forest400{0x4c, 0x8a, 0x54};
inline const QColor forest500{0x35, 0x7a, 0x3d};
inline const QColor forest700{0x22, 0x53, 0x27};
inline const QColor forest800{0x1c, 0x42, 0x1f};
inline const QColor forest900{0x16, 0x35, 0x1a};
inline const QColor citrus50{0xff, 0xf4, 0xe6};
inline const QColor citrus400{0xf2, 0xa1, 0x3c};
inline const QColor citrus500{0xe0, 0x8a, 0x2c};
inline const QColor ink{0x1c, 0x2a, 0x13};
inline const QColor fresh{0x2d, 0x8a, 0x4e};
inline const QColor overripe{0xc6, 0x8a, 0x12};
inline const QColor spoiled{0xb8, 0x3c, 0x2a};
inline const QColor muted{0x5b, 0x6b, 0x55};

// website fonts if installed (or bundled next to the exe), otherwise the closest
// windows fonts
inline QString displayFamily() {
    for (const char* f : {"Playfair Display", "Georgia", "Cambria"})
        if (QFontDatabase::hasFamily(QString::fromLatin1(f))) return QString::fromLatin1(f);
    return QStringLiteral("serif");
}

inline QString bodyFamily() {
    for (const char* f : {"DM Sans", "Segoe UI Variable Text", "Segoe UI"})
        if (QFontDatabase::hasFamily(QString::fromLatin1(f))) return QString::fromLatin1(f);
    return QStringLiteral("sans-serif");
}

inline QFont display(double pointSize, int weight = QFont::Bold) {
    QFont f(displayFamily());
    f.setPointSizeF(pointSize);
    f.setWeight(static_cast<QFont::Weight>(weight));
    return f;
}

inline QFont body(double pointSize, int weight = QFont::Normal) {
    QFont f(bodyFamily());
    f.setPointSizeF(pointSize);
    f.setWeight(static_cast<QFont::Weight>(weight));
    return f;
}

}  // namespace smartshelf::theme
