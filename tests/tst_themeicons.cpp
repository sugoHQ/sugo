// SPDX-License-Identifier: GPL-3.0-or-later
#include <QColor>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QImage>
#include <QTemporaryDir>
#include <QTest>

#include <utility>

#include "ThemeIcons.h"

/// Colours of a tile, each with the shade it is repainted in.
using Shades = QList<std::pair<QString, QString>>;

/// The icons of the desktop's theme, as QML gets them through image://icon/.
class ThemeIconsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        // A one-icon theme: a 16 px PNG, transparent on the left half, green on the right.
        QVERIFY(m_dir.isValid());
        QDir root(m_dir.path());
        QVERIFY(root.mkpath(QStringLiteral("sugotest/16x16/apps")));
        QFile index(root.filePath(QStringLiteral("sugotest/index.theme")));
        QVERIFY(index.open(QIODevice::WriteOnly));
        index.write("[Icon Theme]\nName=sugotest\nDirectories=16x16/apps\n\n[16x16/apps]\nSize=16\nType=Fixed\n");
        index.close();
        QImage half(16, 16, QImage::Format_ARGB32);
        half.fill(Qt::transparent);
        for (int y = 0; y < 16; ++y) {
            for (int x = 8; x < 16; ++x) {
                half.setPixelColor(x, y, Qt::green);
            }
        }
        QVERIFY(half.save(root.filePath(QStringLiteral("sugotest/16x16/apps/sugo-half.png"))));
        m_platformTheme = QIcon::themeName();
        m_platformSearchPaths = QIcon::themeSearchPaths();
        QIcon::setThemeSearchPaths({m_dir.path()});
        QIcon::setThemeName(QStringLiteral("sugotest"));
        QIcon::setFallbackThemeName(QString());
    }

    void exists()
    {
        QVERIFY(ThemeIcons::exists(QStringLiteral("sugo-half")));
        QVERIFY(!ThemeIcons::exists(QStringLiteral("sugo-no-such-icon")));
        QVERIFY(!ThemeIcons::exists(QString()));
    }

    void ownColours()
    {
        ThemeIconProvider provider;
        QSize size;
        const QImage image = provider.requestImage(QStringLiteral("sugo-half"), &size, QSize(32, 32));
        QCOMPARE(size, QSize(32, 32));
        QCOMPARE(image.pixelColor(4, 16).alpha(), 0);
        QCOMPARE(image.pixelColor(24, 16), QColor(Qt::green));
    }

    void tinted()
    {
        // Symbolic use: every visible pixel in the colour asked for, the transparent ones left alone.
        ThemeIconProvider provider;
        QSize size;
        const QImage image = provider.requestImage(QStringLiteral("sugo-half?color=ff0000"), &size, QSize(16, 16));
        QCOMPARE(size, QSize(16, 16));
        QCOMPARE(image.pixelColor(2, 8).alpha(), 0);
        QCOMPARE(image.pixelColor(12, 8), QColor(Qt::red));

        // "aarrggbb", as QML writes a colour that is not opaque.
        const QImage faint = provider.requestImage(QStringLiteral("sugo-half?color=80ffffff"), &size, QSize(16, 16));
        QCOMPARE(faint.pixelColor(12, 8).alpha(), 0x80);
    }

    void defaultSizeAndUnknown()
    {
        ThemeIconProvider provider;
        QSize size;
        QCOMPARE(provider.requestImage(QStringLiteral("sugo-half"), &size, QSize()).size(), QSize(32, 32));
        QVERIFY(provider.requestImage(QStringLiteral("sugo-no-such-icon"), &size, QSize(16, 16)).isNull());
        QVERIFY(size.isEmpty());
    }

    void tileIcons()
    {
        // Sugo's own tiles, as PresetModel::iconSource() hands them over; other names are not tiles.
        QVERIFY(ThemeIcons::isTileIcon(QStringLiteral("qrc:/icons/sugo-focus.svg")));
        QVERIFY(!ThemeIcons::isTileIcon(QStringLiteral("qrc:/icons/sugo-focus.png")));
        QVERIFY(!ThemeIcons::isTileIcon(QStringLiteral("chronometer")));
        QVERIFY(!ThemeIcons::isTileIcon(QString()));

        // Without a colour, or a transparent or invalid one, the tile goes back as it is.
        QCOMPARE(ThemeIcons::tintedTileIcon(QStringLiteral("qrc:/icons/sugo-focus.svg"), QColor()),
                 QStringLiteral("qrc:/icons/sugo-focus.svg"));
        QCOMPARE(ThemeIcons::tintedTileIcon(QStringLiteral("qrc:/icons/sugo-focus.svg"), QColor(0, 0, 0, 0)),
                 QStringLiteral("qrc:/icons/sugo-focus.svg"));
        QCOMPARE(ThemeIcons::tintedTileIcon(QStringLiteral("chronometer"), QColor(Qt::red)),
                 QStringLiteral("chronometer"));
    }

    void repaintedTile_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QColor>("color");
        QTest::addColumn<Shades>("shades");

        QTest::newRow("one gradient") << QStringLiteral("sugo-focus") << QColor(61, 174, 233)
                                      << Shades{{QStringLiteral("#ffa36b"), QStringLiteral("#8ad7ff")},
                                                {QStringLiteral("#ff3d3d"), QStringLiteral("#49c0ff")},
                                                {QStringLiteral("#c2185b"), QStringLiteral("#3495c7")}};
        // The spiral has three stops and the leaf two: each spreads the shades over its own.
        // The opacity of the colour is left out.
        QTest::newRow("two gradients") << QStringLiteral("sugo-tomato") << QColor(230, 126, 34, 128)
                                       << Shades{{QStringLiteral("#ffa36b"), QStringLiteral("#ffaf69")},
                                                 {QStringLiteral("#ff3d3d"), QStringLiteral("#ff8d28")},
                                                 {QStringLiteral("#c2185b"), QStringLiteral("#c56c1d")},
                                                 {QStringLiteral("#8ee88a"), QStringLiteral("#ffaf69")},
                                                 {QStringLiteral("#1f9d55"), QStringLiteral("#c56c1d")}};
    }

    void repaintedTile()
    {
        QFETCH(const QString, name);
        QFETCH(const QColor, color);
        QFETCH(const Shades, shades);

        // Only those colours change: the dark tile and every other byte stay as in the file.
        QFile file(QStringLiteral(":/icons/%1.svg").arg(name));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QString expected = QString::fromUtf8(file.readAll());
        for (const auto &[original, shade] : shades) {
            QCOMPARE(expected.count(original), 1);
            expected.replace(original, shade);
        }

        const QString prefix = QStringLiteral("data:image/svg+xml;base64,");
        const QString url = ThemeIcons::tintedTileIcon(QStringLiteral("qrc:/icons/%1.svg").arg(name), color);
        QVERIFY(url.startsWith(prefix));
        QCOMPARE(QString::fromUtf8(QByteArray::fromBase64(url.mid(prefix.size()).toLatin1())), expected);
    }

    void bundledFallbackTheme()
    {
        // A theme without the menus' icons, as macOS has none at all: the bundled Breeze subset
        // fills in once it is the fallback theme.
        QVERIFY(!ThemeIcons::exists(QStringLiteral("office-chart-bar")));
        ThemeIcons::installFallbackTheme();
        QCOMPARE(QIcon::fallbackThemeName(), ThemeIcons::fallbackThemeName());
        QVERIFY(QIcon::themeSearchPaths().contains(QStringLiteral(":/icons")));
        // Twice changes nothing.
        ThemeIcons::installFallbackTheme();
        QCOMPARE(QIcon::themeSearchPaths().count(QStringLiteral(":/icons")), 1);

        const QStringList names = {
            QStringLiteral("media-playback-start"), QStringLiteral("media-playback-pause"),
            QStringLiteral("media-playback-stop"), QStringLiteral("media-skip-forward"),
            QStringLiteral("chronometer"), QStringLiteral("office-chart-bar"),
            QStringLiteral("configure"), QStringLiteral("application-exit"),
        };
        for (const QString &name : names) {
            QVERIFY2(ThemeIcons::exists(name), qPrintable(name));
            QVERIFY2(!QIcon::fromTheme(name).pixmap(22, 22).isNull(), qPrintable(name));
        }
        // The theme's own icons still come first.
        QVERIFY(ThemeIcons::exists(QStringLiteral("sugo-half")));
        // Drawn: something visible in the middle of the play triangle.
        ThemeIconProvider provider;
        QSize size;
        const QImage play = provider.requestImage(QStringLiteral("media-playback-start"), &size, QSize(16, 16));
        QVERIFY(play.pixelColor(6, 8).alpha() > 0);
    }

    void bundledFallbackUnderThePlatformTheme()
    {
        // As the program runs: the platform's own theme (none on macOS, where Qt's Apple icons
        // answer first) with the bundled one behind it.
        QIcon::setThemeSearchPaths(m_platformSearchPaths);
        QIcon::setThemeName(m_platformTheme);
        ThemeIcons::installFallbackTheme();
        for (const QString &name : {QStringLiteral("chronometer"), QStringLiteral("office-chart-bar"),
                                    QStringLiteral("configure"), QStringLiteral("media-playback-start")}) {
            QVERIFY2(ThemeIcons::exists(name), qPrintable(name));
            QVERIFY2(!QIcon::fromTheme(name).pixmap(16, 16).isNull(), qPrintable(name));
        }
    }

private:
    QTemporaryDir m_dir;
    QString m_platformTheme;
    QStringList m_platformSearchPaths;
};

QTEST_MAIN(ThemeIconsTest)
#include "tst_themeicons.moc"
