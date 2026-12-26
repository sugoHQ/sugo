// SPDX-License-Identifier: GPL-3.0-or-later
#include "PhaseNotifier.h"

#include "NotificationInhibitor.h"
#include "PresetModel.h"
#include "AppSettings.h"

#include "Localization.h"
#include "Notifier.h"

#include <algorithm>

namespace
{
/// "25 minutes", or "30 seconds" for phases shorter than a minute.
QString durationText(int seconds)
{
    if (seconds < 60) {
        return i18np("%1 second", "%1 seconds", std::max(0, seconds));
    }
    return i18np("%1 minute", "%1 minutes", (seconds + 30) / 60);
}

/// What the notification says when `finished` ends and `next` waits, or has started by itself.
QString endText(const TimerPreset &preset, TimerEngine::Phase finished, TimerEngine::Phase next, bool autoStarted)
{
    if (finished != TimerEngine::Phase::Work) {
        return autoStarted ? i18n("Work session started.") : i18n("Time to get back to work.");
    }
    switch (next) {
    case TimerEngine::Phase::LongBreak:
        return autoStarted ? i18n("Long break started: %1.", durationText(preset.longBreakSeconds))
                           : i18n("Time for a long break: %1.", durationText(preset.longBreakSeconds));
    case TimerEngine::Phase::ShortBreak:
        return autoStarted ? i18n("Short break started: %1.", durationText(preset.shortBreakSeconds))
                           : i18n("Time for a short break: %1.", durationText(preset.shortBreakSeconds));
    case TimerEngine::Phase::Work:
        break; // No break configured.
    }
    return autoStarted ? i18n("The next work session has started.") : i18n("Time to start the next work session.");
}

QString startLabel(TimerEngine::Phase next)
{
    switch (next) {
    case TimerEngine::Phase::LongBreak:
        return i18n("Start Long Break");
    case TimerEngine::Phase::ShortBreak:
        return i18n("Start Short Break");
    case TimerEngine::Phase::Work:
        break;
    }
    return i18n("Start Work");
}
} // namespace

PhaseNotifier::PhaseNotifier(TimerEngine *engine, PresetModel *presets, NotificationInhibitor *inhibitor, Notifier *notifier,
                             AppSettings *settings, QObject *parent)
    : QObject(parent)
    , m_engine(engine)
    , m_presets(presets)
    , m_inhibitor(inhibitor)
    , m_notifier(notifier)
    , m_settings(settings)
{
    connect(engine, &TimerEngine::phaseFinished, this, &PhaseNotifier::onPhaseFinished);
    connect(engine, &TimerEngine::oneMinuteRemaining, this, &PhaseNotifier::onOneMinuteRemaining);
    for (const auto signal : {&TimerEngine::phaseStarted, &TimerEngine::phaseReopened, &TimerEngine::phaseRestored}) {
        connect(engine, signal, this, [this]() {
            ++m_phaseSerial;
        });
    }
}

void PhaseNotifier::setLastWorkSessionIdProvider(std::function<qint64()> provider)
{
    m_lastWorkSessionId = std::move(provider);
}

void PhaseNotifier::onOneMinuteRemaining(TimerEngine::Phase phase)
{
    Q_UNUSED(phase)
    if (m_settings && m_settings->preAlarmEnabled()) {
        m_settings->playSoundPreview(m_settings->preAlarmSound(), m_settings->soundVolume());
    }
}

void PhaseNotifier::onPhaseFinished(TimerEngine::Phase finished, TimerEngine::Phase next)
{
    const TimerPreset preset = m_presets->currentPreset();
    const bool popup = preset.boolOption(PresetOption::NotifyOnEnd);
    const bool sound = preset.boolOption(PresetOption::SoundOnEnd);
    if (!popup && !sound) {
        return;
    }

    // Captured now: phaseFinished() comes after the transition, so this is the real state, and
    // the work session that just ended has been recorded already.
    const bool autoStarted = m_engine->isRunning();
    const quint64 serial = m_phaseSerial;
    const qint64 sessionId = (finished == TimerEngine::Phase::Work && m_lastWorkSessionId) ? m_lastWorkSessionId() : 0;

    // The silencing of a work phase is released the moment the phase ends. Wait until the
    // desktop confirms it, or this notification would be swallowed too.
    // A desktop that never confirms the release cannot hold the announcement back for longer
    // than m_releaseTimeoutMs: whenReleased() runs it then anyway.
    m_inhibitor->whenReleased(this, [this, finished, next, popup, sound, preset, autoStarted, serial, sessionId]() {
        if (sound && m_settings) {
            m_settings->playSoundPreview(m_settings->soundTheme(), m_settings->soundVolume());
        }
        if (!popup || !m_notifier) {
            return;
        }

        const bool toWork = next == TimerEngine::Phase::Work;
        Notifier::Notification notification;
        notification.title = finished == TimerEngine::Phase::Work ? i18n("Work session finished") : i18n("Break is over");
        notification.text = endText(preset, finished, next, autoStarted);
        notification.iconName = QStringLiteral("stream.sugo.app");

        // A session still waiting to be stored has an id below -1: its note waits with it.
        const bool offerNote = finished == TimerEngine::Phase::Work && (sessionId > 0 || sessionId < -1) && m_settings
            && m_settings->promptTaskNote();
        if (offerNote) {
            Notifier::Reply reply;
            reply.label = i18n("Log Task");
            reply.placeholder = i18n("What did you accomplish?");
            reply.submitLabel = i18n("Save");
            reply.submitIconName = QStringLiteral("document-save");
            reply.replied = [this, sessionId](const QString &note) {
                if (!note.trimmed().isEmpty()) {
                    Q_EMIT taskNoteSubmitted(sessionId, note.trimmed());
                }
            };
            reply.fallback = [this, preset, sessionId](const QString &token) {
                Q_EMIT taskNotePromptRequested(preset.name, sessionId, token);
            };
            notification.reply = reply;
        }

        // The timer is still where this notification left it: no phase started since, and the
        // phase that was started (or is pending) is still the current one.
        const auto unchanged = [this, serial, next, autoStarted]() {
            return m_phaseSerial == serial && m_engine->phase() == next
                && (autoStarted ? m_engine->isActive() : m_engine->isIdle());
        };
        const auto addAction = [&notification, unchanged](const QString &label, const std::function<void()> &act) {
            notification.actions.append({label, [unchanged, act](const QString &) {
                                             if (unchanged()) {
                                                 act();
                                             }
                                         }});
        };

        if (autoStarted) {
            addAction(toWork ? i18n("Pause Work") : i18n("Pause Break"), [this]() { m_engine->pause(); });
        } else {
            addAction(startLabel(next), [this]() { m_engine->start(); });
        }
        addAction(toWork ? i18n("Skip") : i18n("Skip Break"), [this]() { m_engine->skip(); });
        // The phase that ended goes on for five more minutes (while TimerEngine still allows it).
        if (m_engine->isContinuable()) {
            addAction(i18n("5 More Minutes"), [this]() {
                m_engine->continueFinished(TimerEngine::kExtendSeconds, TimerEngine::ExtendSource::Notification);
            });
        }

        notification.defaultActionLabel = i18n("View");
        notification.defaultAction = [this, offerNote, preset, sessionId](const QString &token) {
            if (offerNote && m_settings->promptTaskNote()) {
                Q_EMIT taskNotePromptRequested(preset.name, sessionId, token);
            } else {
                Q_EMIT showWindowRequested(token);
            }
        };

        m_notifier->notify(this, notification);
    }, m_releaseTimeoutMs);
}
