// SPDX-License-Identifier: GPL-3.0-or-later
#include "ToolProcess.h"

#include <QProcess>
#include <QTimer>

#include <memory>

void runTool(QObject *context, const QString &program, const QStringList &arguments, int timeoutMs,
             std::function<void(const ToolResult &result)> done)
{
    auto *process = new QProcess(context);
    auto *timer = new QTimer(process);
    timer->setSingleShot(true);
    // finished, errorOccurred and the timeout may each fire; only the first one counts.
    auto handled = std::make_shared<bool>(false);
    const auto finish = [context, process, timer, handled, done = std::move(done)](const ToolResult &result) {
        if (*handled) {
            return;
        }
        *handled = true;
        timer->stop();
        QObject::disconnect(process, nullptr, context, nullptr);
        if (process->state() == QProcess::NotRunning) {
            process->deleteLater();
        } else {
            // Killed after a timeout: gone once the system has reaped it.
            QObject::connect(process, &QProcess::finished, process, &QObject::deleteLater);
        }
        done(result);
    };

    QObject::connect(process, &QProcess::finished, context, [process, finish](int exitCode, QProcess::ExitStatus status) {
        ToolResult result;
        result.ok = status == QProcess::NormalExit && exitCode == 0;
        result.output = process->readAllStandardOutput();
        result.standardError = QString::fromUtf8(process->readAllStandardError()).trimmed();
        if (!result.ok) {
            result.failure = status == QProcess::NormalExit ? QStringLiteral("exit code %1").arg(exitCode) : QStringLiteral("crashed");
        }
        finish(result);
    });
    QObject::connect(process, &QProcess::errorOccurred, context, [process, finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            ToolResult result;
            result.failure = process->errorString();
            finish(result);
        }
    });
    QObject::connect(timer, &QTimer::timeout, context, [process, finish, timeoutMs]() {
        process->kill();
        ToolResult result;
        result.timedOut = true;
        result.failure = QStringLiteral("no answer within %1 ms").arg(timeoutMs);
        finish(result);
    });

    process->setProcessChannelMode(QProcess::SeparateChannels);
    process->setStandardInputFile(QProcess::nullDevice());
    timer->start(timeoutMs);
    process->start(program, arguments);
}
