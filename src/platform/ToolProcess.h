// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <functional>

class QObject;

/// How a run of runTool() ended.
struct ToolResult {
    bool ok = false;       ///< It ended by itself with exit code 0.
    bool timedOut = false; ///< It gave no answer in time and was killed.
    QByteArray output;     ///< What it printed; empty if it timed out or did not start.
    QString standardError; ///< Its error output, trimmed; empty if it timed out or did not start.
    QString failure;       ///< Unless ok: why, in our words ("exit code 1", "crashed", ...).
};

/**
 * Runs a command-line tool without blocking, with no input, and calls @p done once: when it
 * ended, could not start, or was killed after @p timeoutMs. @p done may start another run.
 *
 * The run belongs to @p context: destroying it kills the tool, and @p done is not called.
 */
void runTool(QObject *context, const QString &program, const QStringList &arguments, int timeoutMs,
             std::function<void(const ToolResult &result)> done);
