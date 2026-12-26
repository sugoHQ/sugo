// SPDX-License-Identifier: GPL-3.0-or-later
#include <QSignalSpy>
#include <QTest>

#include <memory>

#include "FakeShortcuts.h"
#include "ShortcutsFocusInhibitor.h"

namespace
{
const QString kOn = QStringLiteral("Sugo Focus On");
const QString kOff = QStringLiteral("Sugo Focus Off");
const QString kRunOn = QStringLiteral("run|Sugo Focus On|");
const QString kRunOff = QStringLiteral("run|Sugo Focus Off|");
} // namespace

/// The macOS Focus through two shortcuts, driven against a fake `shortcuts` program.
class ShortcutsFocusInhibitorTest : public QObject
{
    Q_OBJECT

private:
    std::unique_ptr<FakeShortcuts> fake;
    std::unique_ptr<ShortcutsFocusInhibitor> inhibitor;

    /// Names set, list read: ready to silence.
    bool makeReady()
    {
        fake->setList({QStringLiteral("Other"), kOn, kOff});
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->setShortcutNames(kOn, kOff);
        return listed.wait(5000) && inhibitor->isAvailable();
    }

    bool waitForInhibited(bool inhibited)
    {
        return QTest::qWaitFor([&]() { return inhibitor->isInhibited() == inhibited; }, 5000);
    }

private Q_SLOTS:
    void init()
    {
        fake = std::make_unique<FakeShortcuts>();
        QVERIFY(fake->isValid());
        inhibitor = std::make_unique<ShortcutsFocusInhibitor>(fake->program());
        inhibitor->setTimeoutsForTesting(2000, 2000);
    }

    void cleanup()
    {
        inhibitor.reset();
        fake.reset();
    }

    void parsesTheListOutput()
    {
        QCOMPARE(ShortcutsFocusInhibitor::parseShortcutList("b\n  A \n\nb\r\nc"),
                 (QStringList{QStringLiteral("A"), QStringLiteral("b"), QStringLiteral("c")}));
        QVERIFY(ShortcutsFocusInhibitor::parseShortcutList("").isEmpty());
    }

    void parsesTheIdentifiers()
    {
        const QHash<QString, QString> ids = ShortcutsFocusInhibitor::parseShortcutIdentifiers(
            "-Focus On (9A5ED166-E259-42AE-A9EA-B87D85B90E59)\n"
            "  Notes (draft) (2cde1111-0804-421f-92f3-84d753d89044)  \r\n"
            "No identifier\n"
            "\n"
            "-Focus On (11111111-2222-3333-4444-555555555555)\n");
        QCOMPARE(ids.size(), 2);
        QCOMPARE(ids.value(QStringLiteral("-Focus On")), QStringLiteral("9A5ED166-E259-42AE-A9EA-B87D85B90E59")); // the first
        QCOMPARE(ids.value(QStringLiteral("Notes (draft)")), QStringLiteral("2cde1111-0804-421f-92f3-84d753d89044"));
        QVERIFY(ShortcutsFocusInhibitor::parseShortcutIdentifiers("").isEmpty());

        QCOMPARE(ShortcutsFocusInhibitor::runArgument(kOn, ids), kOn);
        QCOMPARE(ShortcutsFocusInhibitor::runArgument(QStringLiteral("-Focus On"), ids),
                 QStringLiteral("9A5ED166-E259-42AE-A9EA-B87D85B90E59"));
        QVERIFY(ShortcutsFocusInhibitor::runArgument(QStringLiteral("-Unknown"), ids).isEmpty());
    }

    void unavailableWithoutTheTool()
    {
        ShortcutsFocusInhibitor missing(QStringLiteral("/nonexistent/shortcuts"));
        QSignalSpy listed(&missing, &ShortcutsFocusInhibitor::shortcutListChanged);
        missing.setShortcutNames(kOn, kOff);
        QVERIFY(!missing.toolFound());
        QVERIFY(!missing.isAvailable());
        missing.inhibit(QStringLiteral("x"));
        QVERIFY(!missing.isInhibited());
    }

    void availableOnlyWhenBothShortcutsExist()
    {
        QVERIFY(!inhibitor->isAvailable()); // nothing read yet
        fake->setList({kOn});
        QSignalSpy available(inhibitor.get(), &NotificationInhibitor::availableChanged);
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->setShortcutNames(kOn, kOff);
        QVERIFY(listed.wait(5000));
        QCOMPARE(fake->calls(), QStringList{QStringLiteral("list|")});
        QVERIFY(!inhibitor->isAvailable());
        QCOMPARE(inhibitor->shortcutList(), QStringList{kOn});

        // The user creates the second one; the list is read again.
        fake->setList({kOn, kOff});
        inhibitor->refreshShortcutList();
        QVERIFY(listed.wait(5000));
        QVERIFY(inhibitor->isAvailable());
        QCOMPARE(available.count(), 1);

        // A name that is not there.
        inhibitor->setShortcutNames(kOn, QStringLiteral("Nope"));
        QVERIFY(!inhibitor->isAvailable());
        QCOMPARE(available.count(), 2);
    }

    void inhibitRunsOnAndReleaseRunsOff()
    {
        QVERIFY(makeReady());
        QSignalSpy changed(inhibitor.get(), &NotificationInhibitor::inhibitedChanged);
        inhibitor->inhibit(QStringLiteral("work"));
        QVERIFY(inhibitor->isInhibited()); // in flight already counts
        QVERIFY(!inhibitor->isReleasing());
        QTest::qWait(300);
        QVERIFY(inhibitor->isInhibited());
        QCOMPARE(fake->runs(), QStringList{kRunOn});

        inhibitor->inhibit(QStringLiteral("again")); // idempotent
        inhibitor->release();
        QVERIFY(inhibitor->isReleasing());
        QVERIFY(waitForInhibited(false));
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff}));
        QCOMPARE(changed.count(), 2); // on, then off

        inhibitor->release(); // nothing held: nothing run
        QTest::qWait(200);
        QCOMPARE(fake->runs().size(), 2);
    }

    void releaseWhileTurningOnStillTurnsOff()
    {
        QVERIFY(makeReady());
        fake->setDelay(QStringLiteral("0.3"));
        inhibitor->inhibit(QStringLiteral("work"));
        inhibitor->release();
        QVERIFY(inhibitor->isInhibited());
        QVERIFY(inhibitor->waitUntilReleased(5000));
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff}));
    }

    void aFailingOnShortcutHoldsNothing()
    {
        QVERIFY(makeReady());
        fake->setFails(kOn, true);
        inhibitor->inhibit(QStringLiteral("work"));
        QVERIFY(waitForInhibited(false));
        inhibitor->release();
        QTest::qWait(200);
        QCOMPARE(fake->runs(), QStringList{kRunOn}); // nothing to turn off
    }

    void aFailingOffShortcutDoesNotBlockTheRelease()
    {
        QVERIFY(makeReady());
        fake->setFails(kOff, true);
        inhibitor->inhibit(QStringLiteral("work"));
        QTest::qWait(300);
        inhibitor->release();
        QVERIFY(inhibitor->waitUntilReleased(5000));
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff}));
    }

    void aHungShortcutTimesOutAndIsTurnedOffAnyway()
    {
        QVERIFY(makeReady());
        inhibitor->setTimeoutsForTesting(300, 2000);
        fake->setHang(true);
        inhibitor->inhibit(QStringLiteral("work"));
        QTest::qWait(600);
        // Unknown outcome: counts as on, so the release runs "off".
        QVERIFY(inhibitor->isInhibited());
        fake->setHang(false);
        inhibitor->release();
        QVERIFY(inhibitor->waitUntilReleased(inhibitor->releaseTimeoutMs()));
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff}));
    }

    void aHungOffShortcutIsRunOnceMore()
    {
        QVERIFY(makeReady());
        inhibitor->setTimeoutsForTesting(300, 2000);
        inhibitor->inhibit(QStringLiteral("work"));
        QTest::qWait(200);
        QCOMPARE(fake->runs(), QStringList{kRunOn});

        fake->setHang(true);
        inhibitor->release();
        QTest::qWait(500);
        // "Off" timed out: the Focus may still be on, so it is not reported as released.
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff}));
        QVERIFY(inhibitor->isInhibited());
        QVERIFY(inhibitor->isReleasing());

        fake->setHang(false);
        QVERIFY(inhibitor->waitUntilReleased(10000));
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff, kRunOff}));
    }

    void aHungOffShortcutIsRetriedOnlyOnce()
    {
        QVERIFY(makeReady());
        inhibitor->setTimeoutsForTesting(300, 2000);
        inhibitor->inhibit(QStringLiteral("work"));
        QTest::qWait(200);

        fake->setHang(true);
        inhibitor->release();
        QVERIFY(inhibitor->waitUntilReleased(10000)); // gives up after the second try
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff, kRunOff}));
        QTest::qWait(1500);
        QCOMPARE(fake->runs().size(), 3); // no retry loop
    }

    void offWaitsAMomentAfterAHungOn()
    {
        QVERIFY(makeReady());
        inhibitor->setTimeoutsForTesting(300, 2000);
        fake->setHang(true);
        inhibitor->inhibit(QStringLiteral("work"));
        inhibitor->release();
        QTest::qWait(500);
        fake->setHang(false);
        // The killed client may not have stopped the shortcut inside Shortcuts: an "off" run at
        // once could land before a late "on".
        QCOMPARE(fake->runs(), QStringList{kRunOn});
        QVERIFY(inhibitor->isInhibited());

        QVERIFY(inhibitor->waitUntilReleased(10000));
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff}));
    }

    void quittingWaitsForTheWholeReleaseAfterAHungOn_data()
    {
        QTest::addColumn<bool>("retryHangs");
        QTest::newRow("the retried off answers") << false;
        QTest::newRow("the retried off hangs too") << true;
    }

    // The longest release: an "on" in flight that times out, the pause, an "off" that times
    // out, the pause, the retried "off". Quitting (SilenceController::shutdown) waits
    // releaseTimeoutMs(), which must cover all of it.
    void quittingWaitsForTheWholeReleaseAfterAHungOn()
    {
        QFETCH(bool, retryHangs);
        QVERIFY(makeReady());
        inhibitor->setTimeoutsForTesting(300, 2000, 1000);
        if (retryHangs) {
            fake->setHang(true);
        } else {
            fake->setHangingRuns(2); // the "on" and the first "off"
        }
        inhibitor->inhibit(QStringLiteral("work"));
        inhibitor->release();
        QVERIFY(inhibitor->waitUntilReleased(inhibitor->releaseTimeoutMs()));
        QCOMPARE(fake->runs(), (QStringList{kRunOn, kRunOff, kRunOff}));
    }

    void wantedBeforeTheShortcutsExistTurnsOnOnceTheyDo()
    {
        fake->setList({});
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->setShortcutNames(kOn, kOff);
        QVERIFY(listed.wait(5000));
        inhibitor->inhibit(QStringLiteral("work"));
        QVERIFY(!inhibitor->isInhibited());
        QVERIFY(fake->runs().isEmpty());

        fake->setList({kOn, kOff});
        inhibitor->refreshShortcutList();
        QVERIFY(waitForInhibited(true));
        QTRY_COMPARE_WITH_TIMEOUT(fake->runs(), QStringList{kRunOn}, 5000);
    }

    void namesChangedWhileOnReleaseWithTheOffThatWasPaired_data()
    {
        QTest::addColumn<QString>("newOn");
        QTest::addColumn<QString>("newOff");
        QTest::addColumn<bool>("whileTurningOn");
        // "Install Shortcuts" switches to names whose "off" does not exist yet.
        QTest::newRow("installed shortcuts") << kOn << kOff << false;
        QTest::newRow("off field cleared") << QStringLiteral("My On") << QString() << false;
        QTest::newRow("off renamed while turning on") << QStringLiteral("My On") << QStringLiteral("Other") << true;
    }

    void namesChangedWhileOnReleaseWithTheOffThatWasPaired()
    {
        QFETCH(QString, newOn);
        QFETCH(QString, newOff);
        QFETCH(bool, whileTurningOn);
        const QString myOn = QStringLiteral("My On");
        const QString myOff = QStringLiteral("My Off");
        fake->setList({QStringLiteral("Other"), myOn, myOff});
        fake->setFails(kOff, true); // as `shortcuts run` does for a shortcut that is not there
        fake->setFails(QString(), true);
        fake->setFails(QStringLiteral("Other"), true);
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->setShortcutNames(myOn, myOff);
        QVERIFY(listed.wait(5000));
        QVERIFY(inhibitor->isAvailable());

        if (whileTurningOn) {
            fake->setDelay(QStringLiteral("0.3"));
        }
        inhibitor->inhibit(QStringLiteral("work"));
        if (!whileTurningOn) {
            QTRY_COMPARE_WITH_TIMEOUT(fake->runs(), QStringList{QStringLiteral("run|My On|")}, 5000);
            QTest::qWait(100);
        }
        inhibitor->setShortcutNames(newOn, newOff);
        QVERIFY(listed.wait(5000));
        QVERIFY(inhibitor->isInhibited());

        inhibitor->release();
        QVERIFY(inhibitor->waitUntilReleased(5000));
        QCOMPARE(fake->runs(), (QStringList{QStringLiteral("run|My On|"), QStringLiteral("run|My Off|")}));
    }

    void aFailingOnShortcutIsNotRetriedOnEveryRefresh()
    {
        QVERIFY(makeReady());
        fake->setFails(kOn, true);
        inhibitor->inhibit(QStringLiteral("work"));
        QVERIFY(waitForInhibited(false));
        QTRY_COMPARE_WITH_TIMEOUT(fake->runs(), QStringList{kRunOn}, 5000);

        // The application becoming active reads the same list again: no new try.
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->refreshShortcutList();
        QVERIFY(listed.wait(5000));
        inhibitor->refreshShortcutList();
        QVERIFY(listed.wait(5000));
        QTest::qWait(300);
        QCOMPARE(fake->runs(), QStringList{kRunOn});

        // A list that changed (the user edited the shortcuts) is worth another try.
        fake->setList({QStringLiteral("Other"), QStringLiteral("My On"), kOn, kOff});
        inhibitor->refreshShortcutList();
        QVERIFY(listed.wait(5000));
        QTRY_COMPARE_WITH_TIMEOUT(fake->runs(), (QStringList{kRunOn, kRunOn}), 5000);
        QVERIFY(waitForInhibited(false));

        // So are new names (with the same list).
        inhibitor->setShortcutNames(QStringLiteral("My On"), kOff);
        QVERIFY(listed.wait(5000));
        QTRY_COMPARE_WITH_TIMEOUT(fake->runs(), (QStringList{kRunOn, kRunOn, QStringLiteral("run|My On|")}), 5000);
    }

    void aShortcutWhoseNameStartsWithADashRunsByItsIdentifier()
    {
        // `shortcuts run -Name` takes the name for an option (and `run -- -Name` does not work
        // either): such a shortcut is run by the identifier the list gives it.
        const QString dashOn = QStringLiteral("-Focus On");
        const QString dashOff = QStringLiteral("--Focus Off");
        fake->setList({QStringLiteral("Other"), dashOn, dashOff});
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->setShortcutNames(dashOn, dashOff);
        QVERIFY(listed.wait(5000));
        QVERIFY(inhibitor->isAvailable());
        QCOMPARE(inhibitor->shortcutList(), (QStringList{dashOff, dashOn, QStringLiteral("Other")}));

        inhibitor->inhibit(QStringLiteral("work"));
        QTRY_COMPARE_WITH_TIMEOUT(fake->runs(), QStringList{QStringLiteral("run|%1|").arg(fake->identifierOf(dashOn))}, 5000);
        QTest::qWait(200);
        QVERIFY(inhibitor->isInhibited());
        inhibitor->release();
        QVERIFY(waitForInhibited(false));
        QCOMPARE(fake->runs(), (QStringList{QStringLiteral("run|%1|").arg(fake->identifierOf(dashOn)),
                                            QStringLiteral("run|%1|").arg(fake->identifierOf(dashOff))}));
    }

    void onlyADashedNameReadsTheIdentifiers()
    {
        // Other names are run by name: one plain list, as before.
        QVERIFY(makeReady());
        QCOMPARE(fake->calls(), QStringList{QStringLiteral("list|")});

        // A dashed name in the list (even one not chosen) reads them too.
        fake->setList({QStringLiteral("-Other"), kOn, kOff});
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->refreshShortcutList();
        QVERIFY(listed.wait(5000));
        QCOMPARE(fake->calls(), (QStringList{QStringLiteral("list|"), QStringLiteral("list|"),
                                             QStringLiteral("list|--show-identifiers|")}));
        QVERIFY(inhibitor->isAvailable());
        inhibitor->inhibit(QStringLiteral("work"));
        QTRY_COMPARE_WITH_TIMEOUT(fake->runs(), QStringList{kRunOn}, 5000);
    }

    void aDashedNameWithoutAnIdentifierIsUnavailable()
    {
        // A tool that cannot list the identifiers: the dashed shortcut cannot be run at all.
        fake->setNoIdentifiers(true);
        const QString dashOn = QStringLiteral("-Focus On");
        fake->setList({dashOn, kOn, kOff});
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->setShortcutNames(dashOn, kOff);
        QVERIFY(listed.wait(5000));
        // Still listed (the picker shows what is there), but not available.
        QCOMPARE(inhibitor->shortcutList(), (QStringList{dashOn, kOff, kOn}));
        QVERIFY(!inhibitor->isAvailable());
        inhibitor->inhibit(QStringLiteral("work"));
        QTest::qWait(300);
        QVERIFY(fake->runs().isEmpty());
        QVERIFY(!inhibitor->isInhibited());

        // Names that need no identifier still work with that tool.
        inhibitor->setShortcutNames(kOn, kOff);
        QVERIFY(listed.wait(5000));
        QVERIFY(inhibitor->isAvailable());
    }

    void aFailingListMakesItUnavailable()
    {
        QVERIFY(makeReady());
        fake->setFails(QStringLiteral("list"), true);
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        inhibitor->refreshShortcutList();
        QVERIFY(listed.wait(5000));
        QVERIFY(!inhibitor->isAvailable());
        QVERIFY(inhibitor->shortcutList().isEmpty());
    }

    void theLogSaysWhyTheListFailed_data()
    {
        QTest::addColumn<QByteArray>("commands");
        QTest::addColumn<QByteArray>("error");
        QTest::newRow("standard error") << QByteArray("echo ' on stderr ' >&2; exit 1") << QByteArray("on stderr");
        QTest::newRow("standard output, not read") << QByteArray("echo on stdout; exit 1") << QByteArray("exit code 1");
        QTest::newRow("both") << QByteArray("echo on stdout; echo on stderr >&2; exit 1") << QByteArray("on stderr");
        QTest::newRow("nothing") << QByteArray("exit 3") << QByteArray("exit code 3");
        QTest::newRow("crash") << QByteArray("kill -9 $$") << QByteArray("crashed");
        QTest::newRow("timeout") << QByteArray("echo on stderr >&2; exec sleep 30") << QByteArray("no answer within 500 ms");
    }

    void theLogSaysWhyTheListFailed()
    {
        QFETCH(QByteArray, commands);
        QFETCH(QByteArray, error);
        fake->setListCommands(commands);
        inhibitor->setTimeoutsForTesting(2000, 500);
        QSignalSpy listed(inhibitor.get(), &ShortcutsFocusInhibitor::shortcutListChanged);
        const QByteArray warning = "Cannot list the shortcuts: \"" + error + "\"";
        QTest::ignoreMessage(QtWarningMsg, warning.constData());
        inhibitor->refreshShortcutList();
        QVERIFY(listed.wait(5000));
        QVERIFY(inhibitor->shortcutList().isEmpty());
    }
};

QTEST_GUILESS_MAIN(ShortcutsFocusInhibitorTest)
#include "tst_shortcutsfocusinhibitor.moc"
