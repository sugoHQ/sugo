// SPDX-License-Identifier: GPL-3.0-or-later
#include "ShortcutsFocusInstaller.h"

#include "ShortcutsFocusInhibitor.h"
#include "ToolProcess.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QTimer>

Q_LOGGING_CATEGORY(lcShortcutsInstaller, "sugo.platform.inhibitor.shortcuts.install")

namespace
{
QString errorText(const ToolResult &result)
{
    // `shortcuts` prints its errors on either channel.
    QStringList texts{result.standardError, QString::fromUtf8(result.output).trimmed()};
    texts.removeAll(QString());
    return texts.isEmpty() ? result.failure : texts.join(QLatin1Char('\n'));
}
} // namespace

ShortcutsFocusInstaller::ShortcutsFocusInstaller(QObject *parent)
    : ShortcutsFocusInstaller(Programs(), bundledDirectory(), parent)
{
}

ShortcutsFocusInstaller::ShortcutsFocusInstaller(const Programs &programs, const QString &directory, QObject *parent)
    : QObject(parent)
    , m_programs(programs)
    , m_directory(directory)
{
}

ShortcutsFocusInstaller::~ShortcutsFocusInstaller() = default;

QString ShortcutsFocusInstaller::onName()
{
    return QStringLiteral("Sugo Focus On");
}

QString ShortcutsFocusInstaller::offName()
{
    return QStringLiteral("Sugo Focus Off");
}

QString ShortcutsFocusInstaller::bundledDirectory()
{
    // Contents/MacOS/Sugo → Contents/Resources/shortcuts (src/CMakeLists.txt puts them there).
    return QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../Resources/shortcuts"));
}

QString ShortcutsFocusInstaller::filePath(const QString &name) const
{
    return QDir(m_directory).filePath(name + QStringLiteral(".shortcut"));
}

bool ShortcutsFocusInstaller::install()
{
    if (isRunning()) {
        return false;
    }
    m_message.clear();
    m_waitingFor.clear();
    m_pending = {onName(), offName()};
    setState(State::Installing);

    for (const QString &name : std::as_const(m_pending)) {
        if (!QFileInfo(filePath(name)).isFile()) {
            // Asynchronous like every other outcome, so callers see one behaviour.
            const QString path = filePath(name);
            QTimer::singleShot(0, this, [this, path]() { fail(QStringLiteral("missing file ") + path); });
            return true;
        }
    }
    QTimer::singleShot(0, this, &ShortcutsFocusInstaller::installNext);
    return true;
}

void ShortcutsFocusInstaller::installNext()
{
    // Reads the list first: a shortcut the user already has gets no sheet.
    runTool(this, m_programs.shortcuts, {QStringLiteral("list")}, m_toolTimeoutMs, [this](const ToolResult &result) {
        if (!result.ok) {
            fail(QStringLiteral("shortcuts list: ") + errorText(result));
            return;
        }
        const QStringList present = ShortcutsFocusInhibitor::parseShortcutList(result.output);
        while (!m_pending.isEmpty() && present.contains(m_pending.constFirst())) {
            m_pending.removeFirst();
        }
        if (m_pending.isEmpty()) {
            setState(State::Done);
            Q_EMIT finished(true, {});
            return;
        }
        const QString name = m_pending.takeFirst();
        runTool(this, m_programs.open, {filePath(name)}, m_toolTimeoutMs, [this, name](const ToolResult &result) {
            if (!result.ok) {
                fail(QStringLiteral("open: ") + errorText(result));
                return;
            }
            m_waitingFor = name;
            m_waited.start();
            setState(name == onName() ? State::WaitingForOn : State::WaitingForOff);
            QTimer::singleShot(m_pollMs, this, &ShortcutsFocusInstaller::poll);
        });
    });
}

void ShortcutsFocusInstaller::poll()
{
    runTool(this, m_programs.shortcuts, {QStringLiteral("list")}, m_toolTimeoutMs, [this](const ToolResult &result) {
        if (!result.ok) {
            fail(QStringLiteral("shortcuts list: ") + errorText(result));
            return;
        }
        if (ShortcutsFocusInhibitor::parseShortcutList(result.output).contains(m_waitingFor)) {
            m_waitingFor.clear();
            // Back to the list, which also opens the next file.
            installNext();
            return;
        }
        if (m_waited.elapsed() >= m_waitMs) {
            fail(QStringLiteral("\"%1\" was not added within %2 s").arg(m_waitingFor).arg(m_waitMs / 1000));
            return;
        }
        QTimer::singleShot(m_pollMs, this, &ShortcutsFocusInstaller::poll);
    });
}

void ShortcutsFocusInstaller::setState(State state)
{
    if (m_state == state) {
        return;
    }
    m_state = state;
    Q_EMIT stateChanged(state);
}

void ShortcutsFocusInstaller::fail(const QString &message)
{
    qCWarning(lcShortcutsInstaller) << "Cannot install the Focus shortcuts:" << message;
    m_pending.clear();
    m_waitingFor.clear();
    m_message = message;
    setState(State::Failed);
    Q_EMIT finished(false, message);
}
