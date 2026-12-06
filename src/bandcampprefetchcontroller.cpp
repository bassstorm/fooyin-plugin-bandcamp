#include "bandcampprefetchcontroller.h"

#include "bandcampdiagnostics.h"
#include "bandcamplogging.h"
#include "bandcamptrackuri.h"

#include <core/player/playercontroller.h>

#include <QDateTime>

#include <algorithm>
#include <limits>
#include <utility>

namespace Fooyin::Bandcamp {
BandcampPrefetchController::BandcampPrefetchController(BandcampResolutionService* service,
                                                       BandcampLibraryGateway* gateway,
                                                       std::shared_ptr<BandcampTransportHandoff> transportHandoff,
                                                       Fooyin::PlayerController* player, SettingsLoader settingsLoader,
                                                       OperationRunning operationRunning, QObject* parent,
                                                       int debounceMs, int cooldownMs)
    : QObject{parent}
    , m_service{service}
    , m_gateway{gateway}
    , m_transportHandoff{std::move(transportHandoff)}
    , m_player{player}
    , m_settingsLoader{std::move(settingsLoader)}
    , m_operationRunning{std::move(operationRunning)}
    , m_debounce{this}
    , m_cooldownMs{std::max(0, cooldownMs)}
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(std::max(0, debounceMs));
    connect(&m_debounce, &QTimer::timeout, this, &BandcampPrefetchController::fireDebounce);

    if(m_player) {
        m_playState              = m_player->playState();
        m_autoTransitionsEnabled = m_player->trackEndAutoTransitionsEnabled();
        connect(m_player, &Fooyin::PlayerController::upcomingTrackChanged, this,
                &BandcampPrefetchController::handleUpcomingChanged);
        connect(m_player, &Fooyin::PlayerController::playStateChanged, this,
                &BandcampPrefetchController::handlePlayStateChanged);
        connect(m_player, &Fooyin::PlayerController::trackEndAutoTransitionsEnabledChanged, this,
                &BandcampPrefetchController::handleAutoTransitionsChanged);
    }
    if(m_service) {
        connect(m_service, &BandcampResolutionService::scopeResolved, this, &BandcampPrefetchController::acceptScope);
    }
}

BandcampPrefetchController::~BandcampPrefetchController()
{
    shutdown();
}

void BandcampPrefetchController::shutdown()
{
    if(m_shutdown) {
        return;
    }
    m_shutdown = true;
    m_candidate.reset();
    cancelActiveWork();
    if(m_service) {
        disconnect(m_service, nullptr, this, nullptr);
    }
    if(m_player) {
        disconnect(m_player, nullptr, this, nullptr);
    }
}

void BandcampPrefetchController::handleUpcomingChanged(const Fooyin::Player::UpcomingTrack& upcoming)
{
    if(m_shutdown) {
        return;
    }
    const auto trackId = parseBandcampTrackUri(upcoming.track.track.filepath());
    if(!trackId || !upcoming.itemId) {
        m_candidate.reset();
        cancelActiveWork();
        return;
    }

    const auto persisted = readBandcampPersistedTransport(upcoming.track.track, *trackId);
    AnnouncedCandidate candidate{upcoming.itemId, *trackId, std::nullopt};
    if(const auto* transport = std::get_if<BandcampPersistedTransport>(&persisted)) {
        candidate.transport = *transport;
    }

    const bool sameOccurrence
        = m_candidate && m_candidate->itemId == candidate.itemId && m_candidate->trackId == candidate.trackId;
    m_candidate = std::move(candidate);
    if(sameOccurrence) {
        scheduleCandidate();
        return;
    }

    cancelActiveWork();
    scheduleCandidate();
}

void BandcampPrefetchController::handlePlayStateChanged(Fooyin::Player::PlayState state,
                                                        Fooyin::Player::PlayState previous)
{
    Q_UNUSED(previous)
    if(m_shutdown) {
        return;
    }
    m_playState = state;
    if(state == Fooyin::Player::PlayState::Playing) {
        scheduleCandidate();
    }
    else {
        cancelActiveWork();
    }
}

void BandcampPrefetchController::handleAutoTransitionsChanged(bool enabled)
{
    if(m_shutdown) {
        return;
    }
    m_autoTransitionsEnabled = enabled;
    if(enabled) {
        scheduleCandidate();
    }
    else {
        cancelActiveWork();
    }
}

void BandcampPrefetchController::fireDebounce()
{
    if(m_shutdown || !m_candidate || !m_autoTransitionsEnabled || m_playState != Fooyin::Player::PlayState::Playing
       || !m_service) {
        return;
    }
    const BandcampSettings settings = m_settingsLoader ? m_settingsLoader() : BandcampSettings{};
    OperationOptions options        = makeOperationOptions(settings);
    options.maxAttempts             = 1;
    if(!gatesAllowStart(settings)) {
        return;
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if(!candidateNeedsRefresh(*m_candidate, nowMs, options.prePlaybackRefreshWindowMs)
       || isCooledDown(*m_candidate, nowMs)) {
        return;
    }

    const AnnouncedCandidate candidate = *m_candidate;
    const auto submission              = m_service->submit({candidate.transport->source}, options);
    if(const auto* accepted = std::get_if<BandcampOperationAccepted>(&submission)) {
        m_operationId              = accepted->id;
        m_operationRefreshWindowMs = options.prePlaybackRefreshWindowMs;
        m_elapsed.restart();
        qCDebug(BANDCAMP_TRACKS).noquote() << formatTraceEvent(CorrelationContext{.trackId = candidate.trackId},
                                                               QStringLiteral("prefetch_started"), {});
        return;
    }
    failPrefetch(candidate, std::get<BandcampSubmissionRejected>(submission).error.reason);
}

void BandcampPrefetchController::acceptScope(const BandcampScopeResult& result)
{
    if(m_shutdown || result.operationId != m_operationId || !m_candidate) {
        return;
    }
    const AnnouncedCandidate candidate = *m_candidate;
    m_operationId                      = 0;
    if(std::holds_alternative<ResolutionCancelled>(result.outcome)) {
        return;
    }
    const auto* success = std::get_if<ResolutionSuccess<BandcampResolvedData>>(&result.outcome);
    if(!success) {
        failPrefetch(candidate, std::get<ResolutionFailure>(result.outcome).error.reason, true);
        return;
    }

    const qint64 nowMs                                 = QDateTime::currentMSecsSinceEpoch();
    const BandcampProjectedReleaseTransports projected = projectReleaseTransports(success->value, nowMs);
    const auto* selected                               = projected.find(candidate.trackId);
    QString triggerFailure;
    if(!projected.listedTrackIds.contains(candidate.trackId)) {
        triggerFailure = QStringLiteral("The resolved release omitted the announced track.");
    }
    else if(!selected) {
        triggerFailure = QStringLiteral("The resolved locator has no usable future expiry.");
    }
    else if(bandcampRefreshNeeded({BandcampExpiryState::Valid, selected->expiryMs}, nowMs,
                                  m_operationRefreshWindowMs)) {
        triggerFailure = QStringLiteral("The resolved locator is still inside the refresh window.");
    }

    if(m_transportHandoff) {
        m_transportHandoff->publish(projected.transports, nowMs);
    }
    if(!triggerFailure.isEmpty()) {
        failPrefetch(candidate, triggerFailure);
    }
    if(projected.transports.isEmpty()) {
        return;
    }

    const CorrelationContext context{.albumId = projected.albumId, .trackId = candidate.trackId};
    const bool triggerFailed       = !triggerFailure.isEmpty();
    const qsizetype eligible       = projected.transports.size();
    const QElapsedTimer fetchTimer = m_elapsed;
    m_gateway->refreshReleaseTransport(
        projected.transports, this, context,
        [context, triggerFailed, eligible, fetchTimer](FooyinTrackCommitOutcome outcome) {
            if(std::holds_alternative<FooyinTrackCommitFailure>(outcome)) {
                return;
            }
            const auto& success = std::get<FooyinTrackCommitSuccess>(outcome);
            qCDebug(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
                context,
                triggerFailed ? QStringLiteral("prefetch_siblings_completed") : QStringLiteral("prefetch_completed"),
                {DiagnosticField::number(QStringLiteral("elapsedMs"), fetchTimer.elapsed()),
                 DiagnosticField::number(QStringLiteral("eligible"), eligible),
                 DiagnosticField::number(QStringLiteral("updated"), success.updatedResidentCount)});
        });
}

void BandcampPrefetchController::cancelActiveWork()
{
    m_debounce.stop();
    const BandcampOperationId operationId = std::exchange(m_operationId, 0);
    if(operationId && m_service) {
        m_service->cancel(operationId);
    }
}

void BandcampPrefetchController::scheduleCandidate()
{
    if(m_shutdown || !m_candidate || m_debounce.isActive() || m_operationId || !m_autoTransitionsEnabled
       || m_playState != Fooyin::Player::PlayState::Playing) {
        return;
    }
    const BandcampSettings settings = m_settingsLoader ? m_settingsLoader() : BandcampSettings{};
    if(!gatesAllowStart(settings)) {
        return;
    }
    const OperationOptions options = makeOperationOptions(settings);
    const qint64 nowMs             = QDateTime::currentMSecsSinceEpoch();
    if(!candidateNeedsRefresh(*m_candidate, nowMs, options.prePlaybackRefreshWindowMs)
       || isCooledDown(*m_candidate, nowMs)) {
        return;
    }
    m_debounce.start();
}

bool BandcampPrefetchController::gatesAllowStart(const BandcampSettings& settings) const
{
    return settings.prefetchUpcomingReleases && (!m_operationRunning || !m_operationRunning());
}

bool BandcampPrefetchController::candidateNeedsRefresh(const AnnouncedCandidate& candidate, qint64 nowMs,
                                                       qint64 refreshWindowMs) const
{
    if(!candidate.transport || !bandcampRefreshNeeded(candidate.transport->expiry, nowMs, refreshWindowMs)) {
        return false;
    }
    return !m_transportHandoff || !m_transportHandoff->find(candidate.trackId, nowMs, refreshWindowMs);
}

bool BandcampPrefetchController::isCooledDown(const AnnouncedCandidate& candidate, qint64 nowMs)
{
    pruneCooldowns(nowMs);
    const auto until = m_cooldowns.constFind(occurrenceKey(candidate));
    return until != m_cooldowns.cend() && *until > nowMs;
}

void BandcampPrefetchController::addCooldown(const AnnouncedCandidate& candidate, qint64 nowMs)
{
    pruneCooldowns(nowMs);
    const QString key = occurrenceKey(candidate);
    if(!m_cooldowns.contains(key) && m_cooldowns.size() >= MaxCooldownEntries) {
        auto oldest = m_cooldowns.begin();
        for(auto current = m_cooldowns.begin(); current != m_cooldowns.end(); ++current) {
            if(current.value() < oldest.value()) {
                oldest = current;
            }
        }
        m_cooldowns.erase(oldest);
    }
    m_cooldowns.insert(key, nowMs + m_cooldownMs);
}

void BandcampPrefetchController::pruneCooldowns(qint64 nowMs)
{
    for(auto current = m_cooldowns.begin(); current != m_cooldowns.end();) {
        if(current.value() <= nowMs) {
            current = m_cooldowns.erase(current);
        }
        else {
            ++current;
        }
    }
}

void BandcampPrefetchController::failPrefetch(const AnnouncedCandidate& candidate, const QString& reason,
                                              bool alreadyLogged)
{
    if(m_shutdown || !m_candidate || m_candidate->itemId != candidate.itemId
       || m_candidate->trackId != candidate.trackId) {
        return;
    }
    addCooldown(candidate, QDateTime::currentMSecsSinceEpoch());
    if(!alreadyLogged) {
        qCWarning(BANDCAMP_TRACKS).noquote()
            << formatTraceEvent(CorrelationContext{.trackId = candidate.trackId}, QStringLiteral("prefetch_failed"),
                                {DiagnosticField::text(QStringLiteral("reason"), reason)});
    }
}

QString BandcampPrefetchController::occurrenceKey(const AnnouncedCandidate& candidate)
{
    return QString::number(candidate.itemId) + QLatin1Char(':') + QString::number(candidate.trackId);
}
} // namespace Fooyin::Bandcamp
