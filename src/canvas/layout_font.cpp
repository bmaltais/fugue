#include "canvas/layout_font.h"

#include <QFontDatabase>
#include <QFontInfo>
#include <QGuiApplication>

namespace fugue {

namespace {

const QString kFamily = QStringLiteral("Fugue Test Sans");

} // namespace

LayoutFont::LayoutFont(int stretch) : m_saved(QGuiApplication::font()) {
    static const int added = QFontDatabase::addApplicationFont(QStringLiteral(":/fugue/layout/FugueTestSans-Regular.ttf"));
    Q_UNUSED(added) // error() says whether it measures
    QFont font(kFamily);
    font.setStyleStrategy(QFont::NoFontMerging);
    font.setHintingPreference(QFont::PreferNoHinting);
    font.setStretch(stretch);
    QGuiApplication::setFont(font);
}

LayoutFont::~LayoutFont() {
    QGuiApplication::setFont(m_saved);
}

QString LayoutFont::error() {
    const QString family = QFontInfo(QGuiApplication::font()).family();
    return family == kFamily ? QString() : QStringLiteral("the layout font did not load: %1 would measure instead").arg(family);
}

} // namespace fugue
