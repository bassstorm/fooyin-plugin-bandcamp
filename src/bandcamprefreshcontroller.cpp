#include "bandcamprefreshcontroller.h"

#include "bandcamplogging.h"
#include "bandcamptrackuri.h"

#include <QDateTime>
#include <QUrl>

#include <utility>

namespace Fooyin::Bandcamp {
BandcampRefreshController::BandcampRefreshController(BandcampResolutionService* service, Fooyin::TrackList selected,
                                                     OperationOptions options, FooyinLibraryApi libraryApi,
                                                     QObject* parent, BandcampLibraryGateway* sharedGateway)
    : QObject{parent}
    , m_service{service}
    , m_selected{std::move(selected)}
    , m_options{options}
    , m_libraryApi{std::move(libraryApi)}
    , m_gateway{sharedGateway}
    , m_ownsGateway{!sharedGateway}
{
    if(service) {
        connect(service, &BandcampResolutionService::scopeResolved, this, &BandcampRefreshController::acceptScope);
        connect(service, &BandcampResolutionService::progressChanged, this, [this](const auto& progress) {
            if(!m_stopping && !m_finished && progress.operationId == m_summary.operationId) {
                emit progressChanged(progress);
            }
        });
        connect(service, &BandcampResolutionService::operationFinished, this, [this](const auto& summary) {
            if(summary.operationId != m_summary.operationId || m_finished) {
                return;
            }
            m_sourceFinished = true;
            failPending({BandcampRefreshError::OperationFailed,
                         QStringLiteral("The release operation did not supply every requested result.")});
        });
        connect(service, &QObject::destroyed, this, [this]() {
            if(m_finished) {
                return;
            }
            m_sourceFinished = true;
            failPending(
                {BandcampRefreshError::SourceUnavailable, QStringLiteral("The release service was destroyed.")});
        });
    }
}

BandcampRefreshController::~BandcampRefreshController()
{
    m_finished = true;
    withdrawSource();
    cancelGatewayRequest();
}

void BandcampRefreshController::start(qint64 nowMs)
{
    if(m_started || m_finished) {
        return;
    }
    m_started = true;
    const QPointer<BandcampRefreshController> guard{this};
    QList<BandcampPageUrl> pages;
    QList<QPair<qint64, BandcampRefreshOutcome>> immediate;
    auto selection = std::move(m_selected);
    QList<QPair<qint64, Fooyin::Track>> accepted;
    for(const Fooyin::Track& track : selection) {
        const auto id = parseBandcampTrackUri(track.filepath());
        if(!id || m_unsettled.contains(*id)) {
            continue;
        }
        m_unsettled.insert(*id);
        accepted.append({*id, track});
    }
    for(const auto& [id, track] : accepted) {
        const auto input = readBandcampPersistedTransport(track, id);
        if(const auto* error = std::get_if<BandcampTransportFailure>(&input)) {
            immediate.append({id, BandcampRefreshFailure{BandcampRefreshError::InvalidPersistedState, error->reason}});
        }
        else {
            const auto& state = std::get<BandcampPersistedTransport>(input);
            if(!bandcampRefreshNeeded(state.expiry, nowMs, m_options.prePlaybackRefreshWindowMs)) {
                immediate.append({id, BandcampRefreshSuccess::Unchanged});
            }
            else {
                if(!m_consumers.contains(state.source.url)) {
                    pages.append(state.source);
                }
                m_consumers[state.source.url].append(id);
            }
        }
    }
    for(const auto& [id, outcome] : immediate) {
        settle(id, m_stopping ? BandcampRefreshOutcome{BandcampRefreshCancelled{}} : outcome);
        if(!guard) {
            return;
        }
    }
    if(m_stopping || pages.isEmpty()) {
        m_sourceFinished = true;
        failPending({BandcampRefreshError::OperationFailed,
                     QStringLiteral("The refresh operation stopped before submission.")});
        return;
    }
    if(!m_service) {
        stopWithFailure(
            {BandcampRefreshError::SourceUnavailable, QStringLiteral("The release service is unavailable.")});
        return;
    }
    const BandcampSubmission submission = m_service->submit(pages, m_options);
    if(!guard) {
        return;
    }
    if(const auto* accepted = std::get_if<BandcampOperationAccepted>(&submission)) {
        m_summary.operationId = accepted->id;
        if(m_stopping) {
            m_sourceFinished = false;
            withdrawSource();
            return;
        }
        qCInfo(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
            CorrelationContext{}, QStringLiteral("refresh_started"),
            {DiagnosticField::number(QStringLiteral("consumers"), m_unsettled.size()),
             DiagnosticField::number(QStringLiteral("window_ms"), m_options.prePlaybackRefreshWindowMs)});
    }
    else {
        const auto& error = std::get<BandcampSubmissionRejected>(submission).error;
        stopWithFailure({BandcampRefreshError::SubmissionRejected, error.reason, error});
    }
}

void BandcampRefreshController::acceptScope(const BandcampScopeResult& result)
{
    if(m_finished || result.operationId != m_summary.operationId) {
        return;
    }
    const QPointer<BandcampRefreshController> guard{this};
    const auto ids      = m_consumers.take(result.page.url);
    const auto* success = std::get_if<ResolutionSuccess<BandcampResolvedData>>(&result.outcome);
    BandcampProjectedReleaseTransports projected;
    if(success) {
        projected = projectReleaseTransports(success->value, QDateTime::currentMSecsSinceEpoch());
    }
    QList<qint64> awaiting;
    for(qint64 id : ids) {
        if(m_stopping || std::holds_alternative<ResolutionCancelled>(result.outcome)) {
            settle(id, BandcampRefreshCancelled{});
        }
        else if(!success) {
            const auto& error = std::get<ResolutionFailure>(result.outcome).error;
            settle(id, BandcampRefreshFailure{BandcampRefreshError::ResolutionFailed, error.reason, error}, true);
        }
        else if(!projected.listedTrackIds.contains(id)) {
            settle(id, BandcampRefreshFailure{BandcampRefreshError::MissingSelectedTrack,
                                              QStringLiteral("The release no longer lists the selected track.")});
        }
        else if(!projected.find(id)) {
            settle(id, BandcampRefreshFailure{BandcampRefreshError::UnusableRefreshedExpiry,
                                              QStringLiteral("The refreshed stream has no usable future expiry.")});
        }
        else {
            awaiting.append(id);
        }
        if(!guard) {
            return;
        }
    }
    if(!awaiting.isEmpty()) {
        m_pendingWrites.enqueue({std::move(projected.transports), std::move(awaiting), projected.albumId});
    }
    pump();
}

void BandcampRefreshController::pump()
{
    if(!m_writingConsumers.isEmpty() || m_finished) {
        return;
    }
    if(m_stopping || m_pendingWrites.isEmpty()) {
        finishIfReady();
        return;
    }
    if(!m_gateway && !m_ownsGateway) {
        stopWithFailure(
            {BandcampRefreshError::SourceUnavailable, QStringLiteral("The library service is unavailable.")});
        return;
    }
    if(!m_gateway) {
        m_gateway = new BandcampLibraryGateway{std::move(m_libraryApi), this};
    }
    auto write         = m_pendingWrites.dequeue();
    m_writingConsumers = write.consumers;
    const QPointer<BandcampRefreshController> guard{this};
    const CorrelationContext context{.albumId = write.albumId};
    m_gatewayRequest = m_gateway->refreshReleaseTransport(
        std::move(write.transports), this, context,
        [guard, consumers = std::move(write.consumers)](FooyinTrackCommitOutcome outcome) {
            if(!guard) {
                return;
            }
            guard->m_gatewayRequest = 0;
            guard->m_writingConsumers.clear();
            if(const auto* success = std::get_if<FooyinTrackCommitSuccess>(&outcome)) {
                guard->m_residentsUpdated += success->updatedResidentCount;
                QSet<qint64> written;
                for(const Fooyin::Track& track : success->tracks) {
                    if(const auto id = parseBandcampTrackUri(track.filepath())) {
                        written.insert(*id);
                    }
                }
                for(qint64 id : consumers) {
                    guard->settle(id, written.contains(id) ? BandcampRefreshSuccess::Updated
                                                           : BandcampRefreshSuccess::Unchanged);
                    if(!guard) {
                        return;
                    }
                }
            }
            else if(std::get<FooyinTrackCommitFailure>(outcome).code == FooyinTrackCommitErrorCode::Cancelled) {
                for(qint64 id : consumers) {
                    guard->settle(id, BandcampRefreshCancelled{});
                    if(!guard) {
                        return;
                    }
                }
            }
            else {
                const auto& reason = std::get<FooyinTrackCommitFailure>(outcome).reason;
                for(qint64 id : consumers) {
                    guard->settle(id, BandcampRefreshFailure{BandcampRefreshError::WriteFailed, reason}, true);
                    if(!guard) {
                        return;
                    }
                }
            }
            guard->pump();
        });
}

void BandcampRefreshController::settle(qint64 id, BandcampRefreshOutcome outcome, bool alreadyLogged)
{
    if(!m_unsettled.remove(id)) {
        return;
    }
    if(const auto* success = std::get_if<BandcampRefreshSuccess>(&outcome)) {
        *success == BandcampRefreshSuccess::Updated ? ++m_summary.updated : ++m_summary.unchanged;
    }
    else if(std::holds_alternative<BandcampRefreshCancelled>(outcome)) {
        ++m_summary.cancelled;
    }
    else {
        ++m_summary.failed;
        const auto& error = std::get<BandcampRefreshFailure>(outcome);
        if(!alreadyLogged) {
            qCWarning(BANDCAMP_TRACKS).noquote()
                << formatTraceEvent(CorrelationContext{.trackId = id}, QStringLiteral("refresh_consumer_failed"),
                                    {DiagnosticField::number(QStringLiteral("code"), static_cast<qint64>(error.code)),
                                     DiagnosticField::text(QStringLiteral("reason"), error.reason)});
        }
    }
    emit consumerFinished(id, outcome);
}

void BandcampRefreshController::withdrawSource()
{
    if(m_withdrawalIssued || m_sourceFinished || !m_summary.operationId) {
        return;
    }
    m_withdrawalIssued = true;
    const auto service = m_service;
    const auto id      = m_summary.operationId;
    if(service) {
        service->cancel(id);
    }
}

void BandcampRefreshController::cancelGatewayRequest()
{
    const quint64 token = std::exchange(m_gatewayRequest, 0);
    if(!m_gateway) {
        return;
    }
    if(m_ownsGateway) {
        m_gateway->cancel();
    }
    else {
        m_gateway->cancelRequest(token);
    }
}

void BandcampRefreshController::cancel()
{
    if(m_finished || m_stopping) {
        return;
    }
    m_stopping = true;
    const QPointer<BandcampRefreshController> guard{this};
    withdrawSource();
    if(!guard) {
        return;
    }
    cancelGatewayRequest();
    if(!guard) {
        return;
    }
    const auto pending = std::exchange(m_pendingWrites, {});
    for(const auto& write : pending) {
        for(qint64 id : write.consumers) {
            settle(id, BandcampRefreshCancelled{});
            if(!guard) {
                return;
            }
        }
    }
    if(!m_summary.operationId) {
        m_sourceFinished = true;
        failPending({BandcampRefreshError::OperationFailed,
                     QStringLiteral("The refresh operation was withdrawn before submission.")});
    }
    else {
        finishIfReady();
    }
}

void BandcampRefreshController::failPending(BandcampRefreshFailure error)
{
    const auto consumers = std::exchange(m_consumers, {});
    const QPointer<BandcampRefreshController> guard{this};
    for(const auto& ids : consumers) {
        for(qint64 id : ids) {
            settle(id, m_stopping ? BandcampRefreshOutcome{BandcampRefreshCancelled{}} : BandcampRefreshOutcome{error});
            if(!guard) {
                return;
            }
        }
    }
    pump();
}

void BandcampRefreshController::stopWithFailure(BandcampRefreshFailure error)
{
    qCWarning(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
        CorrelationContext{}, QStringLiteral("refresh_operation_failed"),
        {DiagnosticField::number(QStringLiteral("code"), static_cast<qint64>(error.code)),
         DiagnosticField::text(QStringLiteral("reason"), error.reason)});
    m_stopping = true;
    m_consumers.clear();
    m_pendingWrites.clear();
    const QPointer<BandcampRefreshController> guard{this};
    withdrawSource();
    if(!guard) {
        return;
    }
    cancelGatewayRequest();
    if(!guard) {
        return;
    }
    if(!m_summary.operationId) {
        m_sourceFinished = true;
    }
    const auto unsettled = m_unsettled;
    const auto writing   = m_writingConsumers;
    for(qint64 id : unsettled) {
        if(!writing.contains(id)) {
            settle(id, error, true);
            if(!guard) {
                return;
            }
        }
    }
    finishIfReady();
}

void BandcampRefreshController::finishIfReady()
{
    if(m_finished || !m_started || !m_sourceFinished || !m_writingConsumers.isEmpty() || !m_unsettled.isEmpty()
       || !m_pendingWrites.isEmpty()) {
        return;
    }
    m_finished         = true;
    const auto summary = m_summary;
    qCInfo(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
        CorrelationContext{}, QStringLiteral("refresh_completed"),
        {DiagnosticField::number(QStringLiteral("updated"), summary.updated),
         DiagnosticField::number(QStringLiteral("unchanged"), summary.unchanged),
         DiagnosticField::number(QStringLiteral("failed"), summary.failed),
         DiagnosticField::number(QStringLiteral("cancelled"), summary.cancelled),
         DiagnosticField::number(QStringLiteral("residents_updated"), m_residentsUpdated)});
    emit finished(summary);
}
} // namespace Fooyin::Bandcamp
