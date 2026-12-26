// SPDX-License-Identifier: GPL-3.0-or-later
#include "SyncAccount.h"

#include "SyncCrypto.h"
#include "SyncSecrets.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QSysInfo>

#include <algorithm>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>

namespace
{
const QLatin1String kGroup("Sync");
const char kDeviceId[] = "DeviceId";
const char kUserId[] = "UserId";
const char kDeviceName[] = "DeviceName";
/// The server knows this device holds K (recovery copy uploaded, proof accepted, or DELETE /v1/key done).
const char kKeyConfirmed[] = "KeyConfirmed";
/// The account's ready verifier is the one this device's K gives: not checked again. It changes only
/// when the account starts over, which disconnects every device (and this group goes with it).
const char kVerifierChecked[] = "ReadyVerifierChecked";
/// updated_at of the recovery copy this device wrote last ("pending" while it writes one).
const char kRecoveryUpdatedAt[] = "RecoveryUpdatedAt";
const QLatin1String kPendingStamp("pending");
/// The keyring kept a pending recovery code the server refused (its removal failed): never sent again.
const char kRecoveryPendingDropped[] = "RecoveryPendingDropped";
/// The name this computer last signed in with, kept after sign-out (outside the group `Sync`,
/// which goes) so that signing in again offers it.
const QLatin1String kLastDeviceName("SyncSignIn/DeviceName");
/// Set when the keyring would not delete the secrets item at sign-out (outside the group `Sync`
/// too): the keys stay in the keyring until a later start deletes them.
const QLatin1String kKeyringWipePending("SyncSignIn/KeyringWipePending");

QString key(const char *name)
{
    return kGroup + QLatin1Char('/') + QLatin1String(name);
}

constexpr int kMaxNameLength = 64;
/// Seconds before a failed step of the key phase is tried again.
constexpr int kRetrySeconds = 30;
/// While waiting for the key, the devices are listed again this often: an approver that signed
/// out (or was disconnected) is replaced by whichever device holds the key now.
constexpr int kKeyRelistSeconds = 60;
/// The waits before the tries of a new recovery copy after an uncertain answer; the last repeats.
constexpr int kRecoveryRetrySeconds[] = {5, 15, 60, 300};
/// The longest wait between two requests, whatever the server asks (interval, Retry-After): more
/// would overflow the timers' milliseconds, and the polling would stop without a word.
constexpr int kMaxWaitSeconds = 3600;

QDateTime parseTime(const QJsonValue &value)
{
    return value.isString() ? QDateTime::fromString(value.toString(), Qt::ISODateWithMs) : QDateTime();
}

/// The `ready_verifier` of GET /v1/key/verifier: empty for null (the account has none), nullopt
/// for an answer that is not one.
std::optional<QByteArray> readVerifier(const QJsonObject &json)
{
    const QJsonValue value = json.value(QLatin1String("ready_verifier"));
    if (value.isNull()) {
        return QByteArray();
    }
    const QByteArray verifier = QByteArray::fromBase64(value.toString().toLatin1());
    if (!value.isString() || verifier.size() != SyncCrypto::ReadyVerifierBytes) {
        return std::nullopt;
    }
    return verifier;
}

SyncError formatError()
{
    SyncError e;
    e.kind = SyncError::Kind::Format;
    return e;
}
} // namespace

SyncAccount::SyncAccount(SyncApi *api, SyncSecrets *secrets, Settings::Ptr settings, QObject *parent)
    : QObject(parent)
    , m_api(api)
    , m_secrets(secrets)
    , m_settings(std::move(settings))
{
    m_pollTimer.setSingleShot(true);
    // The server answers slow_down (and widens the interval by 5 s) to a poll that comes even a
    // little before the interval; a coarse timer may fire up to 5 % early.
    m_pollTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_pollTimer, &QTimer::timeout, this, &SyncAccount::pollToken);
    m_keyTimer.setSingleShot(true);
    connect(&m_keyTimer, &QTimer::timeout, this, [this]() { runKeyStep(m_keyStep); });
    m_recoveryTimer.setSingleShot(true);
    connect(&m_recoveryTimer, &QTimer::timeout, this, &SyncAccount::sendRecovery);
    m_verifierTimer.setSingleShot(true);
    connect(&m_verifierTimer, &QTimer::timeout, this, &SyncAccount::checkReadyVerifier);
    connect(m_api, &SyncApi::signedOutRemotely, this, &SyncAccount::onSignedOutRemotely);
}

SyncAccount::~SyncAccount() = default;

QString SyncAccount::platformName()
{
    return QSysInfo::kernelType() == QLatin1String("darwin") ? QStringLiteral("macos") : QStringLiteral("linux");
}

bool SyncAccount::isLinked() const
{
    return !deviceId().isEmpty();
}

QString SyncAccount::deviceId() const
{
    return m_settings->value(key(kDeviceId)).toString();
}

QString SyncAccount::userId() const
{
    return m_settings->value(key(kUserId)).toString();
}

QString SyncAccount::deviceName() const
{
    return m_settings->value(key(kDeviceName)).toString();
}

QString SyncAccount::lastDeviceName() const
{
    return m_settings->value(kLastDeviceName).toString();
}

QVariantMap SyncAccount::Device::toVariantMap() const
{
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("platform"), platform},
        {QStringLiteral("createdAt"), createdAt},
        {QStringLiteral("lastSeen"), lastSeen},
        {QStringLiteral("pending"), pending},
        {QStringLiteral("current"), current},
    };
}

QVariantList SyncAccount::devicesAsVariantList() const
{
    QVariantList list;
    for (const Device &d : m_devices) {
        list.append(d.toVariantMap());
    }
    return list;
}

QString SyncAccount::recoveryCode() const
{
    return m_recoveryShowable ? SyncCrypto::formatRecoveryCode(m_secrets->values().recoveryCode) : QString();
}

const SecretBytes &SyncAccount::dataKey() const
{
    return m_secrets->values().dataKey;
}

void SyncAccount::writeSetting(const char *name, const QVariant &value)
{
    m_settings->setValue(key(name), value);
}

void SyncAccount::setPhase(Phase phase)
{
    if (m_phase == phase) {
        return;
    }
    m_phase = phase;
    Q_EMIT phaseChanged(phase);
}

void SyncAccount::setKeyringAvailable(bool available)
{
    if (m_keyringAvailable == available) {
        return;
    }
    m_keyringAvailable = available;
    Q_EMIT keyringAvailableChanged(available);
}

void SyncAccount::setDeviceLimitReached(bool reached)
{
    if (m_deviceLimitReached == reached) {
        return;
    }
    m_deviceLimitReached = reached;
    Q_EMIT deviceLimitReachedChanged(reached);
}

// ---------------------------------------------------------------------------------------------
// Restore
// ---------------------------------------------------------------------------------------------

bool SyncAccount::restore()
{
    if (m_phase != Phase::SignedOut || !isLinked()) {
        return false;
    }
    const SyncSecrets::Values &values = m_secrets->values();
    if (m_secrets->refreshToken().isEmpty() || values.deviceKey.isEmpty()) {
        return false;
    }
    m_publicKey = SyncCrypto::publicKeyFor(values.deviceKey);
    setPhase(Phase::WaitingForKey);
    startKeyPhase();
    return true;
}

// ---------------------------------------------------------------------------------------------
// Sign-in
// ---------------------------------------------------------------------------------------------

void SyncAccount::startSignIn(const QString &deviceName)
{
    if (m_phase != Phase::SignedOut) {
        return;
    }
    // Rule S4: no keyring, no sync. Checked before anything goes out.
    if (!m_secrets->probe()) {
        setKeyringAvailable(false);
        Q_EMIT keyringUnavailable();
        return;
    }
    setKeyringAvailable(true);

    SyncCrypto::KeyPair keys = SyncCrypto::generateKeyPair();
    if (keys.publicKey.isEmpty()) {
        SyncError e;
        e.kind = SyncError::Kind::Format;
        Q_EMIT signInFailed(e);
        return;
    }
    SyncSecrets::Values values;
    values.deviceKey = std::move(keys.secretKey);
    if (!m_secrets->replace(std::move(values))) {
        Q_EMIT keyringWriteFailed();
        return;
    }
    m_publicKey = keys.publicKey;
    m_deviceName = deviceName.simplified().left(kMaxNameLength);
    if (m_deviceName.isEmpty()) {
        m_deviceName = QSysInfo::machineHostName().left(kMaxNameLength);
    }
    if (m_deviceName.isEmpty()) {
        m_deviceName = QStringLiteral("Sugo");
    }
    setPhase(Phase::SigningIn);

    m_api->startDevice(m_deviceName, platformName(), m_publicKey, [this](const SyncReply &reply) {
        if (m_phase != Phase::SigningIn) {
            return;
        }
        const QString deviceCode = reply.json.value(QLatin1String("device_code")).toString();
        if (!reply.ok() || deviceCode.isEmpty()) {
            SyncError error = reply.error;
            if (error.ok()) {
                error.kind = SyncError::Kind::Format;
            }
            abandonSignIn();
            Q_EMIT signInFailed(error);
            return;
        }
        m_deviceCode = deviceCode;
        m_userCode = reply.json.value(QLatin1String("user_code")).toString();
        m_verificationUri = QUrl(reply.json.value(QLatin1String("verification_uri")).toString());
        m_verificationUriComplete = QUrl(reply.json.value(QLatin1String("verification_uri_complete")).toString());
        m_interval = std::max(1, reply.json.value(QLatin1String("interval")).toInt(5));
        m_codeExpiresAt = QDateTime::currentDateTimeUtc().addSecs(reply.json.value(QLatin1String("expires_in")).toInt(600));
        Q_EMIT codeReady(m_userCode, m_verificationUri, m_verificationUriComplete, m_codeExpiresAt);
        schedulePoll(m_interval);
    });
}

void SyncAccount::schedulePoll(int seconds)
{
    m_pollTimer.start(std::clamp(seconds, 1, kMaxWaitSeconds) * m_unitMs);
}

void SyncAccount::pollToken()
{
    if (m_phase != Phase::SigningIn || m_deviceCode.isEmpty()) {
        return;
    }
    m_api->pollToken(m_deviceCode, [this](const SyncReply &reply) {
        if (m_phase != Phase::SigningIn) {
            return;
        }
        if (reply.ok()) {
            finishSignIn(reply.json);
            return;
        }
        const SyncError &error = reply.error;
        if (error.kind == SyncError::Kind::AuthorizationPending || error.kind == SyncError::Kind::SlowDown) {
            // The code's life left: an approval extends it (to two minutes at least), so the first
            // expires_in may no longer hold.
            const QJsonValue left = error.extra.value(QLatin1String("expires_in"));
            if (left.isDouble()) {
                m_codeExpiresAt = QDateTime::currentDateTimeUtc().addSecs(std::max<qint64>(0, left.toInteger()));
            }
        }
        switch (error.kind) {
        case SyncError::Kind::AuthorizationPending:
            setDeviceLimitReached(error.reason == QLatin1String("device_limit_reached"));
            break;
        case SyncError::Kind::SlowDown:
            m_interval = error.interval > m_interval ? error.interval : m_interval + 5;
            break;
        case SyncError::Kind::ExpiredToken:
            abandonSignIn();
            Q_EMIT signInExpired();
            return;
        case SyncError::Kind::Network:
        case SyncError::Kind::RateLimited:
        case SyncError::Kind::Server:
            Q_EMIT requestFailed(error);
            break;
        default:
            abandonSignIn();
            Q_EMIT signInFailed(error);
            return;
        }
        if (m_codeExpiresAt.isValid() && QDateTime::currentDateTimeUtc() >= m_codeExpiresAt) {
            abandonSignIn();
            Q_EMIT signInExpired();
            return;
        }
        schedulePoll(std::max(m_interval, error.retryAfter));
    });
}

void SyncAccount::finishSignIn(const QJsonObject &json)
{
    // SyncApi::pollToken() has already written the refresh token (first of all).
    if (m_secrets->hasUnsavedRefreshToken()) {
        Q_EMIT keyringWriteFailed();
    }
    writeSetting(kDeviceId, json.value(QLatin1String("device_id")).toString());
    writeSetting(kUserId, json.value(QLatin1String("user_id")).toString());
    writeSetting(kDeviceName, m_deviceName);
    m_settings->setValue(kLastDeviceName, m_deviceName);
    Settings::sync(*m_settings);
    clearSignInCode();
    setDeviceLimitReached(false);
    setPhase(Phase::WaitingForKey);
    Q_EMIT signedIn();
    if (m_phase == Phase::WaitingForKey) {
        startKeyPhase();
    }
}

void SyncAccount::clearSignInCode()
{
    m_pollTimer.stop();
    m_deviceCode.clear();
    m_userCode.clear();
    m_verificationUri.clear();
    m_verificationUriComplete.clear();
    m_codeExpiresAt = QDateTime();
}

void SyncAccount::abandonSignIn()
{
    clearSignInCode();
    m_api->reset();
    m_secrets->clear();
    m_publicKey.clear();
    setDeviceLimitReached(false);
    setPhase(Phase::SignedOut);
}

void SyncAccount::cancelSignIn()
{
    if (m_phase == Phase::SigningIn) {
        abandonSignIn();
    }
}

// ---------------------------------------------------------------------------------------------
// Key
// ---------------------------------------------------------------------------------------------

void SyncAccount::startKeyPhase()
{
    const SyncSecrets::Values &values = m_secrets->values();
    if (values.dataKey.isEmpty()) {
        runKeyStep(KeyStep::List);
    } else if (m_settings->value(key(kKeyConfirmed)).toBool()) {
        becomeReady();
    } else if (!values.recoveryCode.isEmpty()) {
        runKeyStep(KeyStep::UploadRecovery); // created here, upload interrupted
    } else {
        runKeyStep(KeyStep::ConfirmKey); // received, confirmation interrupted
    }
}

void SyncAccount::waitForKey()
{
    if (m_phase == Phase::WaitingForKey) {
        m_keyTimer.stop();
        setApprover(Device()); // a wait started over chooses its approver afresh, and confirms it again
        runKeyStep(KeyStep::List);
    }
}

void SyncAccount::setWindowActive(bool active)
{
    m_windowActive = active;
    if (active && m_phase == Phase::WaitingForKey && m_keyStep == KeyStep::PollKey && m_keyTimer.isActive()
        && m_keyTimer.remainingTime() > keyPollSeconds() * m_unitMs) {
        m_keyTimer.start(keyPollSeconds() * m_unitMs);
    }
}

void SyncAccount::scheduleKeyStep(KeyStep step, int seconds)
{
    m_keyStep = step;
    m_keyTimer.start(std::clamp(seconds, 1, kMaxWaitSeconds) * m_unitMs);
}

void SyncAccount::retryKeyStep(KeyStep step, const SyncError &error)
{
    if (error.transient()) {
        Q_EMIT requestFailed(error);
    }
    scheduleKeyStep(step, std::max(kRetrySeconds, error.retryAfter));
}

void SyncAccount::runKeyStep(KeyStep step)
{
    if (m_phase != Phase::WaitingForKey) {
        return;
    }
    m_keyStep = step;
    switch (step) {
    case KeyStep::List:
        m_keyListTaken.start();
        m_api->listDevices([this](const SyncReply &reply) {
            // An answer that comes after another step began (the recovery code opened K) is late:
            // that step goes on, and this one must not plan a wait of its own beside it.
            if (m_phase != Phase::WaitingForKey || m_keyStep != KeyStep::List) {
                return;
            }
            if (!takeDevices(reply)) {
                retryKeyStep(KeyStep::List, reply.error);
                return;
            }
            chooseApprover();
        });
        break;
    case KeyStep::PollKey:
        pollKey();
        break;
    case KeyStep::CreateKey:
        createDataKey();
        break;
    case KeyStep::UploadRecovery:
        uploadRecovery();
        break;
    case KeyStep::ConfirmKey:
        confirmKey();
        break;
    }
}

bool SyncAccount::takeDevices(const SyncReply &reply)
{
    if (!reply.ok() || !reply.json.value(QLatin1String("devices")).isArray()) {
        return false;
    }
    QList<Device> devices;
    const QJsonArray list = reply.json.value(QLatin1String("devices")).toArray();
    for (const QJsonValue &value : list) {
        const QJsonObject o = value.toObject();
        Device d;
        d.id = o.value(QLatin1String("id")).toString();
        if (d.id.isEmpty()) {
            continue;
        }
        d.name = o.value(QLatin1String("name")).toString();
        d.platform = o.value(QLatin1String("platform")).toString();
        d.createdAt = parseTime(o.value(QLatin1String("created_at")));
        d.lastSeen = parseTime(o.value(QLatin1String("last_seen")));
        d.pending = o.value(QLatin1String("pending")).toBool(true);
        d.current = o.value(QLatin1String("current")).toBool(false);
        d.publicKey = QByteArray::fromBase64(o.value(QLatin1String("public_key")).toString().toLatin1());
        devices.append(d);
    }
    m_devices = devices;
    Q_EMIT devicesChanged();
    return true;
}

void SyncAccount::chooseApprover()
{
    // The device that can send K: another one that holds it. The one already chosen stays while it
    // is still listed as such with the key the shown code covers: the user may be comparing that
    // code, and the key that device sends must still be taken. Else the most recently seen.
    const Device *approver = nullptr;
    for (const Device &d : std::as_const(m_devices)) {
        if (d.current || d.pending || d.publicKey.size() != SyncCrypto::KeyBytes) {
            continue;
        }
        if (!m_approver.id.isEmpty() && d.id == m_approver.id && d.publicKey == m_approver.publicKey) {
            approver = &d;
            break;
        }
        if (!approver || d.lastSeen > approver->lastSeen) {
            approver = &d;
        }
    }
    bool anyReady = false;
    for (const Device &d : std::as_const(m_devices)) {
        anyReady = anyReady || (!d.current && !d.pending);
    }
    setApprover(approver ? *approver : Device());
    const QString code = approver ? SyncCrypto::verificationCode(m_publicKey, approver->publicKey) : QString();
    if (code != m_verificationCode) {
        m_verificationCode = code;
        Q_EMIT verificationCodeChanged(code);
    }
    if (!anyReady) {
        createDataKeyUnlessRecovery();
        return;
    }
    pollKey();
}

void SyncAccount::createDataKeyUnlessRecovery()
{
    // No other device holds K. The first device of the account creates it; but when the account has a
    // recovery copy (its devices signed out or were disconnected), K exists and only the recovery code
    // opens it: the server would refuse a new one, and a new one would not open the synced timers.
    m_api->getRecovery([this](const SyncReply &reply) {
        if (m_phase != Phase::WaitingForKey || m_keyStep != KeyStep::List) {
            return; // late, as in runKeyStep(List)
        }
        if (reply.error.kind == SyncError::Kind::NotFound) {
            createDataKey();
            return;
        }
        if (!reply.ok()) {
            retryKeyStep(KeyStep::List, reply.error);
            return;
        }
        scheduleKeyStep(KeyStep::List, kRetrySeconds); // for the recovery code, or a device that gets K
    });
}

void SyncAccount::createDataKey()
{
    // The first device of the account: K and the recovery code, stored together in one write.
    SecretBytes dataKey = SyncCrypto::newDataKey();
    SecretBytes code = SyncCrypto::newRecoveryCode();
    const bool saved = m_secrets->update([&](SyncSecrets::Values &v) {
        v.dataKey = std::move(dataKey);
        v.recoveryCode = std::move(code);
    });
    if (!stillIn(Phase::WaitingForKey)) {
        return; // signed out meanwhile: the server must not get a copy whose code nobody will see
    }
    if (!saved) {
        Q_EMIT keyringWriteFailed();
        scheduleKeyStep(KeyStep::List, kRetrySeconds);
        return;
    }
    uploadRecovery();
}

void SyncAccount::uploadRecovery()
{
    const SyncSecrets::Values &values = m_secrets->values();
    const QByteArray sealed = SyncCrypto::sealWithRecovery(values.dataKey, values.recoveryCode);
    // The first device sets the account's ready verifier with K itself: no proof is asked of it.
    m_api->putRecovery(sealed, SyncCrypto::readyVerifier(values.dataKey), [this](const SyncReply &reply) {
        if (m_phase != Phase::WaitingForKey) {
            return;
        }
        if (reply.error.kind == SyncError::Kind::KeyExists) {
            // Another device created K first: drop ours and wait for theirs.
            m_secrets->update([](SyncSecrets::Values &v) {
                v.dataKey = SecretBytes();
                v.recoveryCode = SecretBytes();
            });
            if (!stillIn(Phase::WaitingForKey)) {
                return;
            }
            runKeyStep(KeyStep::List);
            return;
        }
        if (!reply.ok()) {
            retryKeyStep(KeyStep::UploadRecovery, reply.error); // K stays stored
            return;
        }
        writeSetting(kKeyConfirmed, true);
        Settings::sync(*m_settings);
        const QString code = SyncCrypto::formatRecoveryCode(m_secrets->values().recoveryCode);
        becomeReady();
        Q_EMIT recoveryCodeCreated(code);
        recordRecoveryUpload();
    });
}

void SyncAccount::pollKey()
{
    m_keyStep = KeyStep::PollKey;
    m_api->getKey([this](const SyncReply &reply) {
        if (m_phase != Phase::WaitingForKey || m_keyStep != KeyStep::PollKey) {
            return; // late, as in runKeyStep(List)
        }
        if (reply.ok()) {
            receiveKey(reply.json);
            return;
        }
        if (reply.error.kind == SyncError::Kind::NotFound) {
            // Not sent yet. The approver may be gone meanwhile (signed out, disconnected): the
            // devices are listed again after a while, so the code moves to a device that can
            // approve now if its own no longer can.
            if (m_keyListTaken.elapsed() >= kKeyRelistSeconds * m_unitMs) {
                runKeyStep(KeyStep::List);
                return;
            }
            scheduleKeyStep(KeyStep::PollKey, keyPollSeconds()); // not sent yet
            return;
        }
        retryKeyStep(KeyStep::PollKey, reply.error);
    });
}

void SyncAccount::receiveKey(const QJsonObject &json)
{
    // Only from the device whose public key the shown code covers.
    const QString fromId = json.value(QLatin1String("from_device_id")).toString();
    const QByteArray fromKey = QByteArray::fromBase64(json.value(QLatin1String("from_public_key")).toString().toLatin1());
    if (m_approver.id.isEmpty() || fromId != m_approver.id || fromKey != m_approver.publicKey) {
        rejectKey();
        return;
    }
    // ...and only once the user saw the same code there. Until then the box waits here, unopened,
    // and the server is not asked again: the approver cannot change under the code meanwhile.
    if (m_confirmedKey != fromKey) {
        m_keyTimer.stop();
        m_heldKey = json;
        return;
    }
    const QByteArray sealed = QByteArray::fromBase64(json.value(QLatin1String("sealed_key")).toString().toLatin1());
    std::optional<SecretBytes> dataKey = SyncCrypto::openBox(sealed, fromKey, m_secrets->values().deviceKey);
    if (!dataKey || dataKey->size() != SyncCrypto::KeyBytes) {
        rejectKey();
        return;
    }
    // Stored before the server hears of it: K can never be lost in between.
    const bool saved = m_secrets->update([&](SyncSecrets::Values &v) { v.dataKey = std::move(*dataKey); });
    if (!stillIn(Phase::WaitingForKey)) {
        return;
    }
    if (!saved) {
        Q_EMIT keyringWriteFailed();
        scheduleKeyStep(KeyStep::PollKey, kRetrySeconds); // the box can be read again
        return;
    }
    confirmKey();
}

bool SyncAccount::verificationConfirmed() const
{
    return !m_approver.publicKey.isEmpty() && m_confirmedKey == m_approver.publicKey;
}

bool SyncAccount::confirmVerificationCode(const QString &code)
{
    if (m_phase != Phase::WaitingForKey || m_approver.id.isEmpty() || code.isEmpty() || code != m_verificationCode) {
        return false;
    }
    if (!verificationConfirmed()) {
        m_confirmedKey = m_approver.publicKey;
        Q_EMIT verificationConfirmedChanged(true);
    }
    if (m_heldKey) {
        const QJsonObject json = *std::exchange(m_heldKey, std::nullopt);
        receiveKey(json);
    } else if (m_keyStep == KeyStep::PollKey && m_keyTimer.isActive()) {
        m_keyTimer.stop();
        pollKey(); // the key may be there already: no need to wait for the next poll
    }
    return true;
}

void SyncAccount::setApprover(const Device &approver)
{
    if (approver.id != m_approver.id || approver.publicKey != m_approver.publicKey) {
        m_heldKey.reset();
        const bool wasConfirmed = verificationConfirmed();
        m_confirmedKey.clear();
        m_approver = approver;
        if (wasConfirmed) {
            Q_EMIT verificationConfirmedChanged(false);
        }
        return;
    }
    m_approver = approver; // the same device: its name or last seen may be newer
}

void SyncAccount::rejectKey()
{
    m_keyTimer.stop();
    Q_EMIT keyRejected();
}

void SyncAccount::confirmKey()
{
    // A wait planned before (a poll whose answer came late) would start a second confirmation beside
    // this one, and two proofs spend each other's nonces: each step of the confirmation stops it.
    m_keyTimer.stop();
    m_keyStep = KeyStep::ConfirmKey;
    m_proofAttempts = 0;
    // The account's verifier says how this device becomes ready (by a proof, or with DELETE /v1/key
    // when it has none), and whether the K it holds is the account's at all.
    m_api->getReadyVerifier([this](const SyncReply &reply) {
        if (m_phase != Phase::WaitingForKey) {
            return;
        }
        if (reply.error.kind == SyncError::Kind::NotFound) {
            confirmKeyWithoutProof(); // a server from before the verifier
            return;
        }
        if (!reply.ok()) {
            retryKeyStep(KeyStep::ConfirmKey, reply.error);
            return;
        }
        const std::optional<QByteArray> verifier = readVerifier(reply.json);
        if (!verifier) {
            retryKeyStep(KeyStep::ConfirmKey, formatError());
            return;
        }
        if (verifier->isEmpty()) {
            confirmKeyWithoutProof();
            return;
        }
        if (*verifier != SyncCrypto::readyVerifier(dataKey())) {
            dropMismatchedKey();
            return;
        }
        proveKey();
    });
}

void SyncAccount::confirmKeyWithoutProof()
{
    m_keyTimer.stop();
    m_keyStep = KeyStep::ConfirmKey;
    m_api->confirmKey([this](const SyncReply &reply) {
        if (m_phase != Phase::WaitingForKey) {
            return;
        }
        // proof_required: the account got a verifier since it was read; the retry reads it again.
        if (!reply.ok()) {
            retryKeyStep(KeyStep::ConfirmKey, reply.error);
            return;
        }
        writeSetting(kKeyConfirmed, true);
        Settings::sync(*m_settings);
        becomeReady();
    });
}

void SyncAccount::proveKey()
{
    m_keyTimer.stop();
    m_keyStep = KeyStep::ConfirmKey;
    m_api->getReadyChallenge([this](const SyncReply &challenge) {
        if (m_phase != Phase::WaitingForKey) {
            return;
        }
        if (!challenge.ok()) {
            retryKeyStep(KeyStep::ConfirmKey, challenge.error);
            return;
        }
        const QByteArray nonce = QByteArray::fromBase64(challenge.json.value(QLatin1String("nonce")).toString().toLatin1());
        const QByteArray signature = SyncCrypto::signReady(dataKey(), nonce, deviceId(), userId());
        if (signature.isEmpty()) {
            retryKeyStep(KeyStep::ConfirmKey, formatError()); // not a nonce this version can sign
            return;
        }
        m_api->proveKey(nonce, signature, [this](const SyncReply &reply) {
            if (m_phase != Phase::WaitingForKey) {
                return;
            }
            if (reply.ok()) {
                writeSetting(kKeyConfirmed, true);
                Settings::sync(*m_settings);
                becomeReady();
                return;
            }
            if (reply.error.kind == SyncError::Kind::NoVerifier) {
                confirmKeyWithoutProof(); // the account has none after all (started over meanwhile)
                return;
            }
            // The verifier matched this K, so a refused proof is a nonce spent or replaced under it
            // (a lost answer, another challenge): one fresh nonce at once, then the usual wait.
            if (reply.error.kind == SyncError::Kind::InvalidProof && ++m_proofAttempts < 2) {
                proveKey();
                return;
            }
            retryKeyStep(KeyStep::ConfirmKey, reply.error);
        });
    });
}

void SyncAccount::dropMismatchedKey()
{
    // The K this device got (from a device it approved, or with the recovery code) is not the one
    // the account's verifier was made from: the account's devices disagree about the key. It is
    // not used, and polling stops until waitForKey(), as for a key refused on arrival.
    m_keyTimer.stop();
    setVerifierMismatch(true);
    const bool removed = m_secrets->update([](SyncSecrets::Values &v) { v.dataKey = SecretBytes(); });
    if (!removed && stillIn(Phase::WaitingForKey)) {
        // Still in the keyring: never used (this device cannot become ready with it), and removed
        // again later, the verifier read once more meanwhile.
        Q_EMIT keyringWriteFailed();
        scheduleKeyStep(KeyStep::ConfirmKey, kRetrySeconds);
    }
}

void SyncAccount::becomeReady()
{
    m_keyTimer.stop();
    setApprover(Device());
    if (!m_verificationCode.isEmpty()) {
        m_verificationCode.clear();
        Q_EMIT verificationCodeChanged(QString());
    }
    setPhase(Phase::Ready);
    Q_EMIT keyReady();
    resumePendingRecovery();
    m_verifierRetries = 0;
    checkReadyVerifier();
}

void SyncAccount::checkReadyVerifier()
{
    m_verifierTimer.stop();
    const QByteArray mine = SyncCrypto::readyVerifier(dataKey());
    if (m_phase != Phase::Ready || mine.isEmpty() || m_settings->value(key(kVerifierChecked)).toBool()) {
        return;
    }
    const auto matched = [this]() {
        m_verifierRetries = 0;
        writeSetting(kVerifierChecked, true);
        Settings::sync(*m_settings);
        setVerifierMismatch(false);
    };
    // Without a certain answer, asked again later: 30 s, then twice as long each time, up to an hour.
    const auto again = [this](const SyncError &error) {
        const int seconds = std::max(kRetrySeconds << std::min(m_verifierRetries, 7), error.retryAfter);
        ++m_verifierRetries;
        m_verifierTimer.start(std::clamp(seconds, 1, kMaxWaitSeconds) * m_unitMs);
    };
    m_api->getReadyVerifier([this, mine, again, matched](const SyncReply &reply) {
        if (m_phase != Phase::Ready || reply.error.kind == SyncError::Kind::NotFound) {
            return; // NotFound: a server from before the verifier
        }
        if (!reply.ok()) {
            again(reply.error);
            return;
        }
        const std::optional<QByteArray> verifier = readVerifier(reply.json);
        if (!verifier) {
            again(formatError());
            return;
        }
        if (*verifier == mine) {
            matched();
            return;
        }
        if (!verifier->isEmpty()) {
            m_verifierRetries = 0;
            setVerifierMismatch(true); // never replaced: only starting over does; asked again at each start
            return;
        }
        // An account from before the verifier: this device holds K, so it sets it (trust on first use).
        m_api->putReadyVerifier(mine, [this, again, matched](const SyncReply &put) {
            if (m_phase != Phase::Ready || put.error.kind == SyncError::Kind::NotFound) {
                return;
            }
            if (put.ok()) {
                matched();
                return;
            }
            if (put.error.kind == SyncError::Kind::VerifierExists) {
                m_verifierRetries = 0;
                setVerifierMismatch(true); // another one was set first
                return;
            }
            again(put.error);
        });
    });
}

void SyncAccount::setVerifierMismatch(bool mismatch)
{
    if (m_verifierMismatch == mismatch) {
        return;
    }
    m_verifierMismatch = mismatch;
    Q_EMIT readyVerifierMismatchChanged(mismatch);
}

// ---------------------------------------------------------------------------------------------
// Approving other devices
// ---------------------------------------------------------------------------------------------

void SyncAccount::checkPendingDevices(int count)
{
    if (m_phase != Phase::Ready || m_checkingPending) {
        return;
    }
    // None waiting: listed again only if the list still shows one waiting (it got its key
    // since), so the device list stops saying "Waiting for approval".
    if (count <= 0 && std::none_of(m_devices.cbegin(), m_devices.cend(), [](const Device &d) { return d.pending && !d.current; })) {
        return;
    }
    m_checkingPending = true;
    m_api->listDevices([this](const SyncReply &reply) {
        m_checkingPending = false;
        if (m_phase != Phase::Ready) {
            return;
        }
        if (takeDevices(reply)) {
            askAboutPendingDevices();
        } else if (reply.error.transient()) {
            Q_EMIT requestFailed(reply.error);
        }
    });
}

void SyncAccount::askAboutPendingDevices()
{
    for (const Device &d : std::as_const(m_devices)) {
        // A device approved on the site but never collected cannot show a code yet.
        if (!d.pending || d.current || !d.lastSeen.isValid() || m_ignored.contains(d.id) || m_asked.contains(d.id)) {
            continue;
        }
        const QString code = SyncCrypto::verificationCode(m_publicKey, d.publicKey);
        if (code.isEmpty()) {
            continue;
        }
        m_asked.insert(d.id, d.publicKey);
        Q_EMIT approvalRequested(d.id, d.name, d.platform, code);
    }
}

void SyncAccount::approveDevice(const QString &id)
{
    const auto it = std::find_if(m_devices.cbegin(), m_devices.cend(), [&id](const Device &d) { return d.id == id; });
    if (m_phase != Phase::Ready || it == m_devices.cend() || it->current || dataKey().isEmpty()) {
        SyncError e;
        e.kind = SyncError::Kind::NotFound;
        Q_EMIT approvalFailed(id, e);
        return;
    }
    // The user compared the code of the key it was shown for; a server that swaps the key since
    // must not get K boxed for its own.
    const auto shown = m_asked.constFind(id);
    if (shown == m_asked.cend() || shown.value() != it->publicKey) {
        m_asked.remove(id);
        SyncError e;
        e.kind = SyncError::Kind::NotFound;
        Q_EMIT approvalFailed(id, e);
        // Asked again with the new code once the caller is done with this answer.
        QMetaObject::invokeMethod(this, [this]() {
            if (m_phase == Phase::Ready) {
                askAboutPendingDevices();
            }
        }, Qt::QueuedConnection);
        return;
    }
    const QByteArray sealed = SyncCrypto::box(dataKey(), it->publicKey, m_secrets->values().deviceKey);
    if (sealed.isEmpty()) {
        SyncError e;
        e.kind = SyncError::Kind::Format;
        Q_EMIT approvalFailed(id, e);
        return;
    }
    m_api->putDeviceKey(id, sealed, [this, id](const SyncReply &reply) {
        if (m_phase != Phase::Ready) {
            return;
        }
        if (reply.ok() || reply.error.kind == SyncError::Kind::AlreadyReady) {
            Q_EMIT deviceApproved(id);
            return;
        }
        m_asked.remove(id); // ask again when it next shows up
        Q_EMIT approvalFailed(id, reply.error);
    });
}

void SyncAccount::ignoreDevice(const QString &id)
{
    m_ignored.insert(id);
}

void SyncAccount::askAgain(const QString &id)
{
    if (m_phase != Phase::Ready) {
        return;
    }
    m_ignored.remove(id);
    m_asked.remove(id);
    askAboutPendingDevices();
}

// ---------------------------------------------------------------------------------------------
// Recovery code
// ---------------------------------------------------------------------------------------------

void SyncAccount::useRecoveryCode(const QString &text)
{
    if (m_phase != Phase::WaitingForKey || m_usingRecoveryCode) {
        return;
    }
    std::optional<SecretBytes> parsed = SyncCrypto::parseRecoveryCode(text);
    if (!parsed) {
        Q_EMIT recoveryCodeWrong();
        return;
    }
    m_usingRecoveryCode = true;
    auto code = std::make_shared<SecretBytes>(std::move(*parsed));
    m_api->getRecovery([this, code](const SyncReply &reply) {
        m_usingRecoveryCode = false;
        if (m_phase != Phase::WaitingForKey) {
            return;
        }
        if (!reply.ok()) {
            if (reply.error.kind == SyncError::Kind::NotFound) {
                Q_EMIT recoveryCodeWrong(); // the account has no recovery copy
            } else {
                Q_EMIT requestFailed(reply.error);
            }
            return;
        }
        const QByteArray sealed = QByteArray::fromBase64(reply.json.value(QLatin1String("recovery")).toString().toLatin1());
        std::optional<SecretBytes> dataKey = SyncCrypto::openWithRecovery(sealed, *code);
        if (!dataKey || dataKey->size() != SyncCrypto::KeyBytes) {
            Q_EMIT recoveryCodeWrong();
            return;
        }
        m_keyTimer.stop();
        // Stored before the server hears of it, as a key from another device.
        const bool saved = m_secrets->update([&](SyncSecrets::Values &v) { v.dataKey = std::move(*dataKey); });
        if (!stillIn(Phase::WaitingForKey)) {
            return;
        }
        if (!saved) {
            Q_EMIT keyringWriteFailed();
            scheduleKeyStep(KeyStep::PollKey, keyPollSeconds());
            return;
        }
        confirmKey();
    });
}

void SyncAccount::setRecoveryShowable(bool showable)
{
    if (m_recoveryShowable == showable) {
        return;
    }
    m_recoveryShowable = showable;
    Q_EMIT recoveryCodeShowableChanged(showable);
}

void SyncAccount::recordRecoveryUpload()
{
    m_api->getRecovery([this](const SyncReply &reply) {
        if (m_phase != Phase::Ready || !reply.ok()) {
            return;
        }
        if (reply.json.value(QLatin1String("updated_by")).toString() == deviceId()) {
            writeSetting(kRecoveryUpdatedAt, reply.json.value(QLatin1String("updated_at")).toString());
            Settings::sync(*m_settings);
            setRecoveryShowable(!m_secrets->values().recoveryCode.isEmpty());
        }
    });
}

void SyncAccount::refreshRecoveryStatus()
{
    if (m_phase != Phase::Ready) {
        return;
    }
    m_api->getRecovery([this](const SyncReply &reply) {
        if (m_phase != Phase::Ready) {
            return;
        }
        if (reply.error.kind == SyncError::Kind::NotFound) {
            setRecoveryShowable(false);
            return;
        }
        if (!reply.ok()) {
            return;
        }
        const QString updatedBy = reply.json.value(QLatin1String("updated_by")).toString();
        const QString updatedAt = reply.json.value(QLatin1String("updated_at")).toString();
        const QString mine = m_settings->value(key(kRecoveryUpdatedAt)).toString();
        const bool hasCode = !m_secrets->values().recoveryCode.isEmpty();
        if (hasCode && updatedBy == deviceId() && mine.isEmpty()) {
            // Uploaded at creation, but its time never arrived: no other device writes as this one.
            writeSetting(kRecoveryUpdatedAt, updatedAt);
            Settings::sync(*m_settings);
            setRecoveryShowable(true);
            return;
        }
        setRecoveryShowable(hasCode && updatedBy == deviceId() && updatedAt == mine);
    });
}

struct SyncAccount::PendingRecovery {
    SecretBytes code;
    QByteArray sealed;
    QVariant previousStamp; ///< RecoveryUpdatedAt before, back if the server surely kept its copy.
    int attempt = 0;
    bool mayHaveArrived = false; ///< A try got no answer or a server error.
};

void SyncAccount::regenerateRecoveryCode()
{
    if (m_phase != Phase::Ready || m_regenerating || dataKey().isEmpty()) {
        return;
    }
    m_regenerating = true;
    auto pending = std::make_shared<PendingRecovery>();
    pending->code = SyncCrypto::newRecoveryCode();
    pending->sealed = SyncCrypto::sealWithRecovery(dataKey(), pending->code);
    // In the keyring before it is sent: a quit before the answer would lose a code the server may
    // hold. If the keyring refuses, it is kept in memory only, as before — unless it still holds
    // an older pending code: sending this one would let the next start send that older code again
    // (resumePendingRecovery()) and make this one stop working.
    const bool olderKept = !m_secrets->values().pendingRecoveryCode.isEmpty();
    const SecretBytes kept = pending->code.copy();
    const bool saved = m_secrets->update([&](SyncSecrets::Values &v) { v.pendingRecoveryCode = kept.copy(); });
    if (!stillIn(Phase::Ready)) {
        return; // signed out meanwhile: the code was never sent, so nothing is lost with it
    }
    if (!saved) {
        if (olderKept) {
            m_regenerating = false;
            Q_EMIT keyringWriteFailed();
            return;
        }
    } else {
        m_settings->remove(key(kRecoveryPendingDropped)); // this one is new: it may be sent again
    }
    // Until the new code is stored, the code in the keyring may not be the server's.
    pending->previousStamp = m_settings->value(key(kRecoveryUpdatedAt));
    writeSetting(kRecoveryUpdatedAt, kPendingStamp);
    Settings::sync(*m_settings);
    setRecoveryShowable(false);
    m_pendingRecovery = pending;
    sendRecovery();
}

bool SyncAccount::newRecoveryCodeUnsettled() const
{
    // Between two tries the timer runs; otherwise a try is out, with no answer yet.
    return m_pendingRecovery && (m_pendingRecovery->mayHaveArrived || !m_recoveryTimer.isActive());
}

void SyncAccount::resumePendingRecovery()
{
    if (m_phase != Phase::Ready || m_regenerating || dataKey().isEmpty()) {
        return;
    }
    const SecretBytes &code = m_secrets->values().pendingRecoveryCode;
    if (code.isEmpty()) {
        return;
    }
    if (m_settings->value(key(kRecoveryPendingDropped)).toBool()) {
        // Refused by the server before: only its removal from the keyring is left to do.
        dropPendingRecovery();
        return;
    }
    // An earlier run created this code and quit before a certain answer: the server may hold its
    // copy, so the same code goes again (sealed anew: any copy opens with it).
    m_regenerating = true;
    auto pending = std::make_shared<PendingRecovery>();
    pending->code = code.copy();
    pending->sealed = SyncCrypto::sealWithRecovery(dataKey(), pending->code);
    pending->previousStamp = m_settings->value(key(kRecoveryUpdatedAt));
    pending->mayHaveArrived = true;
    writeSetting(kRecoveryUpdatedAt, kPendingStamp);
    Settings::sync(*m_settings);
    setRecoveryShowable(false);
    m_pendingRecovery = pending;
    sendRecovery();
}

void SyncAccount::dropPendingRecovery()
{
    const bool removed = m_secrets->update([](SyncSecrets::Values &v) { v.pendingRecoveryCode = SecretBytes(); });
    if (!stillIn(Phase::Ready)) {
        return; // the sign-out removes the code with everything else
    }
    // A refused removal is remembered outside the keyring, so the next start does not send it.
    if (removed) {
        m_settings->remove(key(kRecoveryPendingDropped));
    } else {
        writeSetting(kRecoveryPendingDropped, true);
    }
    Settings::sync(*m_settings);
}

void SyncAccount::sendRecovery()
{
    const std::shared_ptr<PendingRecovery> pending = m_pendingRecovery;
    if (!pending || m_phase != Phase::Ready || m_signingOut) {
        return;
    }
    // No verifier: the server ignores it for a ready device (checkReadyVerifier() sets it).
    m_api->putRecovery(pending->sealed, QByteArray(), [this, pending](const SyncReply &reply) {
        if (m_phase != Phase::Ready || pending != m_pendingRecovery) {
            return;
        }
        // An unreadable success (Format: a proxy's page, a cut body) is no certain answer either.
        if (!reply.ok() && (reply.error.transient() || reply.error.kind == SyncError::Kind::Format)) {
            // No certain answer: the copy may be on the server already. The same copy goes again,
            // never a new code, until the server says yes or no.
            if (reply.error.kind != SyncError::Kind::RateLimited) {
                pending->mayHaveArrived = true;
            }
            if (pending->attempt == 0) {
                Q_EMIT recoveryCodeRetrying(reply.error);
            }
            constexpr int steps = int(std::size(kRecoveryRetrySeconds));
            const int wait = std::max(kRecoveryRetrySeconds[std::min(pending->attempt, steps - 1)], reply.error.retryAfter);
            ++pending->attempt;
            m_recoveryTimer.start(std::clamp(wait, 1, kMaxWaitSeconds) * m_unitMs);
            return;
        }
        if (!reply.ok()) {
            m_pendingRecovery.reset();
            m_regenerating = false;
            dropPendingRecovery();
            if (!stillIn(Phase::Ready)) {
                return;
            }
            if (!pending->mayHaveArrived) {
                writeSetting(kRecoveryUpdatedAt, pending->previousStamp); // the server kept the old copy
                Settings::sync(*m_settings);
            }
            Q_EMIT recoveryCodeFailed(reply.error, !pending->mayHaveArrived);
            refreshRecoveryStatus();
            return;
        }
        // Pending until it is saved and shown: during the keyring's prompt the user's sign-out waits
        // for it (newRecoveryCodeUnsettled()).
        const QString text = SyncCrypto::formatRecoveryCode(pending->code);
        const bool saved = m_secrets->update([&](SyncSecrets::Values &v) {
            v.recoveryCode = std::move(pending->code);
            v.pendingRecoveryCode = SecretBytes();
        });
        if (pending == m_pendingRecovery) {
            m_pendingRecovery.reset();
            m_regenerating = false;
        }
        if (!saved && stillIn(Phase::Ready)) {
            Q_EMIT keyringWriteFailed();
        }
        // The old code no longer works: the new one must be seen even if it was not stored, and even
        // if this device was signed out meanwhile.
        Q_EMIT recoveryCodeCreated(text);
        if (saved) {
            recordRecoveryUpload();
        }
    });
}

// ---------------------------------------------------------------------------------------------
// Devices
// ---------------------------------------------------------------------------------------------

void SyncAccount::refreshDevices()
{
    if (m_phase != Phase::Ready && m_phase != Phase::WaitingForKey) {
        return;
    }
    m_api->listDevices([this](const SyncReply &reply) {
        if (m_phase != Phase::Ready && m_phase != Phase::WaitingForKey) {
            return;
        }
        if (!takeDevices(reply)) {
            if (reply.error.transient()) {
                Q_EMIT requestFailed(reply.error);
            }
            return;
        }
        if (m_phase == Phase::Ready) {
            askAboutPendingDevices();
        }
    });
}

void SyncAccount::disconnectDevice(const QString &id)
{
    if ((m_phase != Phase::Ready && m_phase != Phase::WaitingForKey) || id.isEmpty() || id == deviceId()) {
        return;
    }
    m_api->disconnectDevice(id, [this, id](const SyncReply &reply) {
        if (m_phase != Phase::Ready && m_phase != Phase::WaitingForKey) {
            return;
        }
        if (!reply.ok() && reply.error.kind != SyncError::Kind::NotFound) {
            Q_EMIT disconnectFailed(id, reply.error);
            return;
        }
        m_devices.removeIf([&id](const Device &d) { return d.id == id; });
        Q_EMIT devicesChanged();
        Q_EMIT deviceDisconnected(id);
    });
}

// ---------------------------------------------------------------------------------------------
// Sign out
// ---------------------------------------------------------------------------------------------

void SyncAccount::signOut()
{
    if (m_signingOut) {
        return; // already on its way: a second reset would drop the first request
    }
    if (m_phase == Phase::SigningIn) {
        abandonSignIn();
        Q_EMIT signedOut(true);
        return;
    }
    if (m_phase == Phase::SignedOut || m_secrets->refreshToken().isEmpty()) {
        signOutLocally();
        Q_EMIT signedOut(false);
        return;
    }
    // Nothing else may run meanwhile; then, success or not, everything here goes.
    m_keyTimer.stop();
    m_recoveryTimer.stop(); // a new recovery copy must not replace the server's during the sign-out
    m_pendingRecovery.reset();
    m_regenerating = false;
    m_api->reset();
    m_signingOut = true;
    m_api->disconnectDevice(deviceId(), [this](const SyncReply &reply) {
        m_signingOut = false;
        const bool remoteDone = reply.ok() || reply.error.kind == SyncError::Kind::NotFound;
        signOutLocally();
        Q_EMIT signedOut(remoteDone);
    });
}

void SyncAccount::signOutLocally()
{
    m_signingOut = false;
    m_usingRecoveryCode = false;
    m_regenerating = false;
    m_recoveryTimer.stop();
    m_pendingRecovery.reset();
    m_checkingPending = false;
    m_verifierTimer.stop();
    m_verifierRetries = 0;
    m_proofAttempts = 0;
    setVerifierMismatch(false);
    setRecoveryShowable(false);
    clearSignInCode();
    m_keyTimer.stop();
    m_devices.clear();
    const bool wasConfirmed = verificationConfirmed();
    m_approver = Device();
    m_verificationCode.clear();
    m_confirmedKey.clear();
    m_heldKey.reset();
    if (wasConfirmed) {
        Q_EMIT verificationConfirmedChanged(false); // else the next sign-in would start confirmed
    }
    m_asked.clear();
    m_ignored.clear();
    m_api->reset();
    // A keyring that refuses to delete would keep the keys of a device shown as signed out.
    if (m_secrets->clear()) {
        m_settings->remove(kKeyringWipePending);
    } else {
        m_settings->setValue(kKeyringWipePending, true);
    }
    m_settings->remove(kGroup);
    Settings::sync(*m_settings);
    m_publicKey.clear();
    setDeviceLimitReached(false);
    setPhase(Phase::SignedOut);
}

bool SyncAccount::keyringWipePending() const
{
    return m_settings->value(kKeyringWipePending, false).toBool();
}

void SyncAccount::retryKeyringWipe()
{
    if (!keyringWipePending() || isLinked() || m_phase != Phase::SignedOut) {
        return;
    }
    if (m_secrets->clear()) {
        m_settings->remove(kKeyringWipePending);
        Settings::sync(*m_settings);
    }
}

void SyncAccount::onSignedOutRemotely()
{
    if (m_phase == Phase::SignedOut || m_phase == Phase::SigningIn || m_signingOut) {
        return;
    }
    signOutLocally();
    Q_EMIT signedOutRemotely();
}
