#pragma once

// The font a layout is measured with. A node's size follows the font, so a layout checked with the system font passes on one
// machine and fails on the next (with no fonts installed at all, as in a container, every text is far wider). This one ships
// with Fugue (share/fonts/README.FugueTestSans.md) and stands in as the application font, with no system font merged in and no
// hinting. `fugue layout check` and test_template_overlap measure with it.

#include <QFont>
#include <QString>

namespace fugue {

// The application font swapped for the bundled one for the life of the object. Needs a QGuiApplication.
class LayoutFont {
public:
    // `stretch` is QFont's, in percent.
    explicit LayoutFont(int stretch = QFont::Unstretched);
    ~LayoutFont();
    LayoutFont(const LayoutFont &) = delete;
    LayoutFont &operator=(const LayoutFont &) = delete;

    // Empty when it is the bundled font that measures, else why not.
    static QString error();

private:
    QFont m_saved;
};

} // namespace fugue
