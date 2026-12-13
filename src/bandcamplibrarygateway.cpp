#include "bandcamplibrarygateway.h"

#include "bandcamplogging.h"
#include "bandcamptrackuri.h"

#include <core/playlist/playlist.h>
#include <core/playlist/playlisthandler.h>

#include <QDateTime>
#include <QHash>
#include <QMetaObject>
#include <QSet>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include <type_traits>
#include <utility>

using namespace Qt::StringLiterals;

namespace Fooyin::Bandcamp {
namespace {
QString trackProperty(const Fooyin::Track& track, const QString& name)
{
    return track.extraProperties().value(name);
}

QString errorCodeName(FooyinTrackCommitErrorCode code)
{
    switch(code) {
        case FooyinTrackCommitErrorCode::MissingResident:
            return QStringLiteral("missing_resident");
        case FooyinTrackCommitErrorCode::Cancelled:
            return QStringLiteral("cancelled");
        case FooyinTrackCommitErrorCode::InvalidTimeout:
            return QStringLiteral("invalid_timeout");
        case FooyinTrackCommitErrorCode::LibraryUnavailable:
            return QStringLiteral("library_unavailable");
        case FooyinTrackCommitErrorCode::WrongThread:
            return QStringLiteral("wrong_thread");
        case FooyinTrackCommitErrorCode::PersistenceFailed:
            return QStringLiteral("persistence_failed");
        case FooyinTrackCommitErrorCode::HostOperationFailed:
            return QStringLiteral("host_operation_failed");
    }
    return QStringLiteral("unknown");
}

FooyinTrackCommitFailure failure(FooyinTrackCommitErrorCode code, qint64 trackId, QString reason)
{
    return {.code = code, .trackId = trackId, .reason = std::move(reason)};
}

void cancelPhysicalWrite(const std::function<void()>& cancelWrite)
{
    if(cancelWrite) {
        cancelWrite();
    }
}

Fooyin::Track mergeTransport(Fooyin::Track target, const Fooyin::Track& incoming)
{
    for(const QString& property :
        {QString::fromLatin1(StreamProviderProperty), QString::fromLatin1(BandcampSourceUrlProperty),
         QString::fromLatin1(BandcampStreamUrlProperty), QString::fromLatin1(BandcampExpiresAtProperty)}) {
        target.setExtraProperty(property, trackProperty(incoming, property));
    }
    return target;
}

QStringList changedTransportProperties(const Fooyin::Track& previous, const Fooyin::Track& updated)
{
    QStringList changed;
    for(const QString& property :
        {QString::fromLatin1(StreamProviderProperty), QString::fromLatin1(BandcampSourceUrlProperty),
         QString::fromLatin1(BandcampStreamUrlProperty), QString::fromLatin1(BandcampExpiresAtProperty)}) {
        if(trackProperty(previous, property) != trackProperty(updated, property)) {
            changed.append(property);
        }
    }
    return changed;
}

QStringList changedStreamProperties(const Fooyin::Track& previous, const Fooyin::Track& updated)
{
    QStringList changed;
    if(previous.codec() != updated.codec()) {
        changed.append(QStringLiteral("codec"));
    }
    if(previous.encoding() != updated.encoding()) {
        changed.append(QStringLiteral("encoding"));
    }
    if(previous.sampleRate() != updated.sampleRate()) {
        changed.append(QStringLiteral("sample_rate"));
    }
    if(previous.channels() != updated.channels()) {
        changed.append(QStringLiteral("channels"));
    }
    if(previous.bitDepth() != updated.bitDepth()) {
        changed.append(QStringLiteral("bit_depth"));
    }
    if(previous.bitrate() != updated.bitrate()) {
        changed.append(QStringLiteral("bitrate"));
    }
    return changed;
}

void logStreamPropertyChange(const CorrelationContext& context, const Fooyin::Track& previous,
                             const Fooyin::Track& updated)
{
    if(!BANDCAMP_TRACKS().isDebugEnabled()) {
        return;
    }
    const QStringList changed = changedStreamProperties(previous, updated);
    if(changed.isEmpty()) {
        return;
    }
    qCDebug(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
        context, QStringLiteral("stream_properties_updated"),
        {DiagnosticField::text(QStringLiteral("properties"), changed.join(u","_s)),
         DiagnosticField::text(QStringLiteral("old_codec"), previous.codec()),
         DiagnosticField::text(QStringLiteral("new_codec"), updated.codec()),
         DiagnosticField::text(QStringLiteral("old_encoding"), previous.encoding()),
         DiagnosticField::text(QStringLiteral("new_encoding"), updated.encoding()),
         DiagnosticField::number(QStringLiteral("old_sample_rate"), previous.sampleRate()),
         DiagnosticField::number(QStringLiteral("new_sample_rate"), updated.sampleRate()),
         DiagnosticField::number(QStringLiteral("old_channels"), previous.channels()),
         DiagnosticField::number(QStringLiteral("new_channels"), updated.channels()),
         DiagnosticField::number(QStringLiteral("old_bit_depth"), previous.bitDepth()),
         DiagnosticField::number(QStringLiteral("new_bit_depth"), updated.bitDepth()),
         DiagnosticField::number(QStringLiteral("old_bitrate"), previous.bitrate()),
         DiagnosticField::number(QStringLiteral("new_bitrate"), updated.bitrate())});
}

} // namespace

FooyinLibraryApi fooyinLibraryApi(Fooyin::MusicLibrary* library, Fooyin::PlaylistHandler* playlists)
{
    FooyinLibraryApi api;
    api.owner         = library;
    api.playlistOwner = playlists;
    const QPointer<Fooyin::PlaylistHandler> guardedPlaylists{playlists};
    api.playlistTracks = [guardedPlaylists](const QSet<qint64>& requestedIds) -> Fooyin::TrackList {
        if(!guardedPlaylists) {
            return {};
        }
        Fooyin::TrackList snapshot;
        QSet<qint64> unresolved = requestedIds;
        for(const Fooyin::Playlist* playlist : guardedPlaylists->playlists()) {
            const Fooyin::TrackList& tracks = playlist->tracks();
            for(const Fooyin::Track& track : tracks) {
                const auto trackId = parseBandcampTrackUri(track.filepath());
                if(!trackId || !unresolved.contains(*trackId)) {
                    continue;
                }
                snapshot.push_back(track);
                unresolved.remove(*trackId);
                if(unresolved.isEmpty()) {
                    return snapshot;
                }
            }
        }
        return snapshot;
    };
    if(!library) {
        return api;
    }

    const QPointer<Fooyin::MusicLibrary> guardedLibrary{library};
    api.tracks = [guardedLibrary]() -> Fooyin::TrackList {
        if(!guardedLibrary) {
            return {};
        }
        return guardedLibrary->tracks();
    };
    api.trackForId = [guardedLibrary](int fooyinDbId) -> Fooyin::Track {
        if(!guardedLibrary || fooyinDbId <= 0) {
            return {};
        }
        return guardedLibrary->trackForId(fooyinDbId);
    };
    api.metadataStore = [guardedLibrary]() -> std::shared_ptr<Fooyin::TrackMetadataStore> {
        if(!guardedLibrary) {
            return nullptr;
        }
        return guardedLibrary->metadataStore();
    };
    api.writeTrackMetadata = [guardedLibrary](const Fooyin::TrackList& tracks) {
        if(!guardedLibrary) {
            return Fooyin::WriteRequest{};
        }
        return guardedLibrary->writeTrackMetadata(tracks);
    };
    return api;
}

BandcampLibraryGateway::BandcampLibraryGateway(FooyinLibraryApi api, QObject* parent)
    : QObject{parent}
    , m_api{std::move(api)}
{ }

BandcampLibraryGateway::~BandcampLibraryGateway()
{
    cancel();
}

void BandcampLibraryGateway::cancel()
{
    if(m_cancelled) {
        return;
    }
    m_cancelled = true;
    const QPointer<BandcampLibraryGateway> guard{this};
    while(!m_pending.isEmpty()) {
        auto request = m_pending.dequeue();
        QObject::disconnect(request.receiverDestroyed);
        if(request.reportsCancellation() && request.callbackContext) {
            deliver(request.callbackContext, std::move(request.completion),
                    failure(FooyinTrackCommitErrorCode::Cancelled, 0,
                            QStringLiteral("The queued transport update was withdrawn.")),
                    request.correlation);
        }
    }
    if(!m_active) {
        return;
    }

    m_active->withdrawn = true;
    // Refresh counts an already-entered host write after it settles, even on withdrawal.
    if(!m_active->request.reportsCancellation()) {
        m_active->request.callbackContext.clear();
        m_active->request.completion = {};
    }
    cancelPhysicalWrite(m_active->cancelWrite);
    if(!guard || !m_active) {
        return;
    }
    if(!m_active->watcher && !m_active->enteringWrite) {
        if(m_active->request.reportsCancellation()) {
            failActive(failure(FooyinTrackCommitErrorCode::Cancelled, 0,
                               QStringLiteral("The queued library update was withdrawn.")));
        }
        else {
            abandonActive();
        }
    }
}

void BandcampLibraryGateway::cancelRequest(quint64 token)
{
    if(token == 0) {
        return;
    }

    if(m_active && m_active->request.token == token) {
        const QPointer<BandcampLibraryGateway> guard{this};
        m_active->withdrawn = true;
        if(!m_active->request.reportsCancellation()) {
            m_active->request.callbackContext.clear();
            m_active->request.completion = {};
        }
        cancelPhysicalWrite(m_active->cancelWrite);
        if(!guard || !m_active || m_active->request.token != token) {
            return;
        }
        if(!m_active->watcher && !m_active->enteringWrite) {
            if(m_active->request.reportsCancellation()) {
                failActive(failure(FooyinTrackCommitErrorCode::Cancelled, 0,
                                   QStringLiteral("The queued transport update was withdrawn.")));
            }
            else {
                abandonActive();
            }
        }
        return;
    }

    QQueue<CommitRequest> retained;
    bool removed = false;
    while(!m_pending.isEmpty()) {
        CommitRequest request = m_pending.dequeue();
        if(request.token == token) {
            removed = true;
            QObject::disconnect(request.receiverDestroyed);
            if(request.reportsCancellation() && request.callbackContext) {
                deliver(request.callbackContext, std::move(request.completion),
                        failure(FooyinTrackCommitErrorCode::Cancelled, 0,
                                QStringLiteral("The queued transport update was withdrawn.")),
                        request.correlation);
            }
        }
        else {
            retained.enqueue(std::move(request));
        }
    }
    m_pending = std::move(retained);
    if(removed) {
        scheduleNext();
    }
}

quint64 BandcampLibraryGateway::commit(QList<BandcampResolvedTrack> incoming, QObject* callbackContext,
                                       CorrelationContext correlation, Completion completion, int timeoutMs)
{
    QList<BandcampImportTrack> imported;
    imported.reserve(incoming.size());
    for(BandcampResolvedTrack& resolved : incoming) {
        imported.append({std::move(resolved), {}});
    }
    return commitImport(std::move(imported), callbackContext, std::move(correlation), std::move(completion), timeoutMs);
}

quint64 BandcampLibraryGateway::commitImport(QList<BandcampImportTrack> incoming, QObject* callbackContext,
                                             CorrelationContext correlation, Completion completion, int timeoutMs)
{
    return enqueue(ImportWork{std::move(incoming)}, timeoutMs, callbackContext, std::move(correlation),
                   std::move(completion));
}

quint64 BandcampLibraryGateway::updateStreamProperties(qint64 trackId, int fooyinDbId,
                                                       BandcampStreamProperties properties, QObject* callbackContext,
                                                       CorrelationContext correlation, Completion completion,
                                                       int timeoutMs)
{
    return enqueue(StreamPropertiesWork{trackId, fooyinDbId, std::move(properties)}, timeoutMs, callbackContext,
                   std::move(correlation), std::move(completion));
}

quint64 BandcampLibraryGateway::refreshReleaseTransport(QList<BandcampResolvedTransport> releaseTransports,
                                                        QObject* callbackContext, CorrelationContext correlation,
                                                        Completion completion, int timeoutMs)
{
    return enqueue(RefreshReleaseWork{std::move(releaseTransports)}, timeoutMs, callbackContext, std::move(correlation),
                   std::move(completion));
}

quint64 BandcampLibraryGateway::enqueue(CommitWork work, int timeoutMs, QObject* callbackContext,
                                        CorrelationContext correlation, Completion completion)
{
    if(!callbackContext || !completion) {
        return 0;
    }
    if(m_cancelled) {
        const auto error = failure(FooyinTrackCommitErrorCode::Cancelled, 0,
                                   QStringLiteral("The library submission was withdrawn."));
        deliver(callbackContext, std::move(completion), error, correlation);
        return 0;
    }

    if(!m_api.owner || !m_api.playlistOwner) {
        const auto error = failure(FooyinTrackCommitErrorCode::LibraryUnavailable, 0,
                                   QStringLiteral("The music library or playlist handler is unavailable."));
        logFailure(correlation, error);
        deliver(callbackContext, std::move(completion), error, correlation);
        return 0;
    }

    if(QThread::currentThread() != thread() || callbackContext->thread() != thread()) {
        const auto error = failure(FooyinTrackCommitErrorCode::WrongThread, 0,
                                   QStringLiteral("The library submission must run on its owning thread."));
        logFailure(correlation, error);
        deliver(callbackContext, std::move(completion), error, correlation);
        return 0;
    }
    if(timeoutMs <= 0) {
        const auto error = failure(FooyinTrackCommitErrorCode::InvalidTimeout, 0,
                                   QStringLiteral("The active library-write timeout must be positive."));
        logFailure(correlation, error);
        deliver(callbackContext, std::move(completion), error, correlation);
        return 0;
    }

    CommitRequest request{m_nextToken++,          std::move(work),       timeoutMs, callbackContext,
                          std::move(correlation), std::move(completion), {}};
    const quint64 token = request.token;
    request.receiverDestroyed
        = QObject::connect(callbackContext, &QObject::destroyed, this, [this, token]() { withdraw(token); });
    if(m_active || !m_pending.isEmpty() || m_nextScheduled) {
        if(BANDCAMP_TRACE_TRACKS().isDebugEnabled()) {
            const qsizetype occurrenceCount = std::visit(
                [](const auto& work) -> qsizetype {
                    using Work = std::decay_t<decltype(work)>;
                    if constexpr(std::is_same_v<Work, ImportWork>) {
                        return work.incoming.size();
                    }
                    if constexpr(std::is_same_v<Work, RefreshReleaseWork>) {
                        return work.transports.size();
                    }
                    return 1;
                },
                request.work);
            qCDebug(BANDCAMP_TRACE_TRACKS).noquote() << formatTraceEvent(
                request.correlation, QStringLiteral("track_commit_queued"),
                {DiagnosticField::number(QStringLiteral("occurrences"), static_cast<qint64>(occurrenceCount))});
        }
    }
    m_pending.enqueue(std::move(request));
    scheduleNext();
    return token;
}

void BandcampLibraryGateway::scheduleNext()
{
    if(m_nextScheduled || m_active || m_pending.isEmpty()) {
        return;
    }
    m_nextScheduled = true;
    QTimer::singleShot(0, this, [this]() {
        m_nextScheduled = false;
        startNext();
    });
}

void BandcampLibraryGateway::startNext()
{
    if(m_active || m_pending.isEmpty()) {
        return;
    }

    CommitRequest request = m_pending.dequeue();
    if(!request.callbackContext) {
        QObject::disconnect(request.receiverDestroyed);
        scheduleNext();
        return;
    }
    m_active.emplace();
    m_active->request = std::move(request);
    start(m_active->request);
}

void BandcampLibraryGateway::start(const CommitRequest& request)
{
    const quint64 token = request.token;
    if(!request.callbackContext) {
        abandonActive();
        return;
    }
    m_active->deadline.start();
    QTimer::singleShot(request.timeoutMs, this, [this, token]() { onTimeout(token); });
    if(!m_api.owner || !m_api.playlistOwner || !m_api.tracks || !m_api.playlistTracks || !m_api.metadataStore
       || !m_api.writeTrackMetadata) {
        failActive(failure(FooyinTrackCommitErrorCode::LibraryUnavailable, 0,
                           QStringLiteral("The public library or playlist interface is unavailable.")));
        return;
    }
    QSet<qint64> requestedIds;
    std::visit(
        [&requestedIds](const auto& work) {
            using Work = std::decay_t<decltype(work)>;
            if constexpr(std::is_same_v<Work, ImportWork>) {
                for(const BandcampImportTrack& incoming : work.incoming) {
                    requestedIds.insert(incoming.resolved.track.id);
                }
            }
            else if constexpr(std::is_same_v<Work, RefreshReleaseWork>) {
                for(const BandcampResolvedTransport& transport : work.transports) {
                    requestedIds.insert(transport.trackId);
                }
            }
            else {
                requestedIds.insert(work.trackId);
            }
        },
        request.work);

    auto residents = resolveResidents(request, token, requestedIds);
    if(!residents) {
        const QPointer<BandcampLibraryGateway> guard{this};
        if(!guard || !m_active || m_active->request.token != token) {
            return;
        }
        if(m_active && m_active->withdrawn) {
            failActive(failure(FooyinTrackCommitErrorCode::Cancelled, 0,
                               QStringLiteral("The transport update was withdrawn before writing.")));
        }
        return;
    }

    const QPointer<BandcampLibraryGateway> guard{this};
    const auto readMetadataStore                              = m_api.metadataStore;
    std::shared_ptr<Fooyin::TrackMetadataStore> metadataStore = readMetadataStore();
    if(!guard || !m_active || m_active->request.token != token) {
        return;
    }
    if(m_active->withdrawn) {
        failActive(failure(FooyinTrackCommitErrorCode::Cancelled, 0,
                           QStringLiteral("The transport update was withdrawn before writing.")));
        return;
    }

    WritePlanOutcome plan = std::visit(
        [this, &residents, &metadataStore, &request](const auto& work) -> WritePlanOutcome {
            using Work = std::decay_t<decltype(work)>;
            if constexpr(std::is_same_v<Work, ImportWork>) {
                return planImport(work.incoming, metadataStore, *residents, request.correlation);
            }
            if constexpr(std::is_same_v<Work, RefreshReleaseWork>) {
                return planRefreshRelease(work.transports, *residents, request.correlation);
            }
            if constexpr(std::is_same_v<Work, StreamPropertiesWork>) {
                return planStreamProperties(work, *residents, request.correlation);
            }
        },
        request.work);
    if(const auto* error = std::get_if<FooyinTrackCommitFailure>(&plan)) {
        failActive(*error);
        return;
    }

    WritePlan writePlan        = std::get<WritePlan>(std::move(plan));
    m_active->output           = std::move(writePlan.output);
    m_active->writeTargets     = std::move(writePlan.writeTargets);
    m_active->newIdentityCount = writePlan.newIdentityCount;

    if(writePlan.refreshEvaluation && BANDCAMP_TRACE_TRACKS().isDebugEnabled()) {
        const RefreshEvaluation& evaluation = *writePlan.refreshEvaluation;
        qCDebug(BANDCAMP_TRACE_TRACKS).noquote() << formatTraceEvent(
            request.correlation, QStringLiteral("release_transport_batch_evaluated"),
            {DiagnosticField::number(QStringLiteral("evaluated"), static_cast<qint64>(evaluation.evaluated)),
             DiagnosticField::number(QStringLiteral("skipped_missing"), static_cast<qint64>(evaluation.skippedMissing)),
             DiagnosticField::number(QStringLiteral("skipped_expired"), static_cast<qint64>(evaluation.skippedExpired)),
             DiagnosticField::number(QStringLiteral("skipped_older"), static_cast<qint64>(evaluation.skippedOlder)),
             DiagnosticField::number(QStringLiteral("unchanged"), static_cast<qint64>(evaluation.unchanged))});
    }

    if(m_active->deadline.elapsed() >= request.timeoutMs) {
        onTimeout(token);
        return;
    }

    if(BANDCAMP_TRACE_TRACKS().isDebugEnabled()) {
        const qsizetype occurrenceCount = std::visit(
            [](const auto& work) -> qsizetype {
                using Work = std::decay_t<decltype(work)>;
                if constexpr(std::is_same_v<Work, ImportWork>) {
                    return work.incoming.size();
                }
                if constexpr(std::is_same_v<Work, RefreshReleaseWork>) {
                    return work.transports.size();
                }
                return 1;
            },
            request.work);
        qCDebug(BANDCAMP_TRACE_TRACKS).noquote()
            << formatTraceEvent(request.correlation, QStringLiteral("track_commit_started"),
                                {DiagnosticField::number(QStringLiteral("occurrences"), occurrenceCount),
                                 DiagnosticField::number(QStringLiteral("write_targets"),
                                                         static_cast<qint64>(m_active->writeTargets.size()))});
    }

    if(m_active->writeTargets.empty()) {
        FooyinTrackCommitSuccess result{std::move(m_active->output), 0, m_active->newIdentityCount};
        qCDebug(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
            request.correlation, QStringLiteral("track_commit_completed"),
            {DiagnosticField::number(QStringLiteral("occurrences"), static_cast<qint64>(result.tracks.size())),
             DiagnosticField::number(QStringLiteral("updated_residents"), 0),
             DiagnosticField::number(QStringLiteral("new_idless"), static_cast<qint64>(result.newIdentityCount))});
        finishActive(std::move(result));
        return;
    }
    beginWrite(token, request);
}

std::optional<QHash<qint64, Fooyin::Track>>
BandcampLibraryGateway::resolveResidents(const CommitRequest& request, quint64 token, const QSet<qint64>& requestedIds)
{
    const QPointer<BandcampLibraryGateway> guard{this};
    QHash<qint64, Fooyin::Track> residents;
    QSet<qint64> remainingIds = requestedIds;

    if(const auto* streamWork = std::get_if<StreamPropertiesWork>(&request.work);
       streamWork && streamWork->fooyinDbId > 0 && m_api.trackForId) {
        const auto readDirect = m_api.trackForId;
        Fooyin::Track direct  = readDirect(streamWork->fooyinDbId);
        if(!guard || !m_active || m_active->request.token != token) {
            return std::nullopt;
        }
        if(direct.id() > 0) {
            const auto directTrackId = parseBandcampTrackUri(direct.filepath());
            if(directTrackId && *directTrackId == streamWork->trackId) {
                residents.insert(*directTrackId, direct);
                remainingIds.remove(*directTrackId);
            }
        }
    }

    if(!remainingIds.isEmpty()) {
        const auto readLibrary            = m_api.tracks;
        Fooyin::TrackList librarySnapshot = readLibrary();
        if(!guard || !m_active || m_active->request.token != token) {
            return std::nullopt;
        }
        for(const Fooyin::Track& resident : librarySnapshot) {
            const auto id = parseBandcampTrackUri(resident.filepath());
            if(id && remainingIds.contains(*id)) {
                residents.insert(*id, resident);
                remainingIds.remove(*id);
            }
        }
    }

    if(!remainingIds.isEmpty()) {
        const auto readPlaylists           = m_api.playlistTracks;
        Fooyin::TrackList playlistSnapshot = readPlaylists(remainingIds);
        if(!guard || !m_active || m_active->request.token != token) {
            return std::nullopt;
        }
        for(const Fooyin::Track& resident : playlistSnapshot) {
            const auto id = parseBandcampTrackUri(resident.filepath());
            if(id && remainingIds.contains(*id)) {
                residents.insert(*id, resident);
                remainingIds.remove(*id);
            }
        }
    }

    return residents;
}

BandcampLibraryGateway::WritePlanOutcome BandcampLibraryGateway::planImport(
    const QList<BandcampImportTrack>& incoming, const std::shared_ptr<Fooyin::TrackMetadataStore>& metadataStore,
    const QHash<qint64, Fooyin::Track>& residents, const CorrelationContext& correlation) const
{
    WritePlan plan;
    plan.output.reserve(incoming.size());
    plan.writeTargets.reserve(incoming.size());
    QSet<int> writeTargetIds;
    QSet<qint64> newIdentityIds;
    QSet<qint64> loggedTrackIds;

    for(const BandcampImportTrack& imported : incoming) {
        const qint64 id                   = imported.resolved.track.id;
        const Fooyin::Track incomingTrack = makeFooyinImportTrack(imported, metadataStore);
        const auto resident               = residents.constFind(id);
        const Fooyin::Track previous      = resident == residents.cend() ? incomingTrack : resident.value();
        Fooyin::Track updated             = mergeTransport(previous, incomingTrack);
        applyBandcampStreamProperties(updated, imported.streamProperties);

        if(previous.id() <= 0) {
            if(updated.hash().isEmpty()) {
                updated.generateHash();
            }
            newIdentityIds.insert(id);
        }

        if(resident != residents.cend() && previous.id() > 0
           && (!changedTransportProperties(previous, updated).isEmpty()
               || !changedStreamProperties(previous, updated).isEmpty())
           && !writeTargetIds.contains(previous.id())) {
            writeTargetIds.insert(previous.id());
            plan.writeTargets.push_back(updated);
        }

        if(resident != residents.cend() && !loggedTrackIds.contains(id)) {
            loggedTrackIds.insert(id);
            CorrelationContext trackCorrelation = correlation.withTrack(id);
            traceTransportChange(trackCorrelation, previous, updated);
            logStreamPropertyChange(trackCorrelation, previous, updated);
        }
        plan.output.push_back(std::move(updated));
    }

    plan.newIdentityCount = static_cast<qsizetype>(newIdentityIds.size());
    return plan;
}

BandcampLibraryGateway::WritePlanOutcome
BandcampLibraryGateway::planRefreshRelease(const QList<BandcampResolvedTransport>& transports,
                                           const QHash<qint64, Fooyin::Track>& residents,
                                           const CorrelationContext& correlation) const
{
    WritePlan plan;
    plan.output.reserve(transports.size());
    plan.writeTargets.reserve(transports.size());
    QSet<int> writeTargetIds;
    RefreshEvaluation evaluation;
    evaluation.evaluated     = transports.size();
    const qint64 commitNowMs = QDateTime::currentMSecsSinceEpoch();
    QSet<qint64> loggedTrackIds;

    for(const BandcampResolvedTransport& transport : transports) {
        const auto resident = residents.constFind(transport.trackId);
        if(resident == residents.cend() || resident->id() <= 0) {
            ++evaluation.skippedMissing;
            continue;
        }
        if(transport.expiryMs <= commitNowMs) {
            ++evaluation.skippedExpired;
            continue;
        }
        const auto persisted = readBandcampPersistedTransport(resident.value(), transport.trackId);
        if(const auto* current = std::get_if<BandcampPersistedTransport>(&persisted)) {
            if(current->expiry.state == BandcampExpiryState::Valid
               && current->expiry.milliseconds > transport.expiryMs) {
                ++evaluation.skippedOlder;
                continue;
            }
        }

        Fooyin::Track incoming;
        setBandcampTransport(incoming, transport);
        const Fooyin::Track previous = resident.value();
        Fooyin::Track updated        = mergeTransport(previous, incoming);
        if(changedTransportProperties(previous, updated).isEmpty()) {
            ++evaluation.unchanged;
        }
        else if(!writeTargetIds.contains(previous.id())) {
            writeTargetIds.insert(previous.id());
            plan.writeTargets.push_back(updated);
            plan.output.push_back(updated);
        }
        if(!loggedTrackIds.contains(transport.trackId)) {
            loggedTrackIds.insert(transport.trackId);
            traceTransportChange(correlation.withTrack(transport.trackId), previous, updated);
        }
    }

    plan.refreshEvaluation = evaluation;
    return plan;
}

BandcampLibraryGateway::WritePlanOutcome
BandcampLibraryGateway::planStreamProperties(const StreamPropertiesWork& work,
                                             const QHash<qint64, Fooyin::Track>& residents,
                                             const CorrelationContext& correlation) const
{
    const auto resident = residents.constFind(work.trackId);
    if(resident == residents.cend() || resident->id() <= 0) {
        return failure(FooyinTrackCommitErrorCode::MissingResident, work.trackId,
                       QStringLiteral("The selected identity no longer has a resident track."));
    }

    WritePlan plan;
    const Fooyin::Track previous = resident.value();
    Fooyin::Track updated        = previous;
    applyBandcampStreamProperties(updated, work.properties);
    logStreamPropertyChange(correlation.withTrack(work.trackId), previous, updated);
    if(!changedStreamProperties(previous, updated).isEmpty()) {
        plan.writeTargets.push_back(updated);
    }
    plan.output.push_back(std::move(updated));
    return plan;
}

void BandcampLibraryGateway::beginWrite(quint64 token, const CommitRequest& request)
{
    if(!m_active || m_active->request.token != token) {
        return;
    }
    const QPointer<BandcampLibraryGateway> guard{this};
    Fooyin::WriteRequest writeRequest;
    const auto writeTrackMetadata = m_api.writeTrackMetadata;
    const auto writeTargets       = m_active->writeTargets;
    const auto writeContext       = request.correlation;
    m_active->enteringWrite       = true;
    writeRequest                  = writeTrackMetadata(writeTargets);
    if(!guard || !m_active || m_active->request.token != token) {
        cancelPhysicalWrite(writeRequest.cancel);
        return;
    }
    m_active->enteringWrite = false;
    if(!writeRequest.finished.isValid()) {
        failActive(failure(FooyinTrackCommitErrorCode::PersistenceFailed, 0,
                           QStringLiteral("The library returned an invalid write request.")));
        return;
    }

    m_active->cancelWrite = std::move(writeRequest.cancel);
    auto* watcher         = new QFutureWatcher<Fooyin::WriteResult>(this);
    m_active->watcher     = watcher;
    QObject::connect(watcher, &QFutureWatcher<Fooyin::WriteResult>::finished, this,
                     [this, token]() { onWriteFinished(token); });
    watcher->setFuture(writeRequest.finished);
    if(m_active->withdrawn || m_active->timedOut) {
        cancelPhysicalWrite(m_active->cancelWrite);
        if(!guard || !m_active || m_active->request.token != token) {
            return;
        }
    }
    if(BANDCAMP_TRACE_TRACKS().isDebugEnabled()) {
        qCDebug(BANDCAMP_TRACE_TRACKS).noquote() << formatTraceEvent(
            writeContext, QStringLiteral("track_write_started"),
            {DiagnosticField::number(QStringLiteral("targets"), static_cast<qint64>(m_active->writeTargets.size()))});
    }
    if(m_active->deadline.elapsed() >= m_active->request.timeoutMs) {
        onTimeout(token);
    }
}

void BandcampLibraryGateway::onWriteFinished(quint64 token)
{
    if(!m_active || m_active->request.token != token || !m_active->watcher) {
        return;
    }
    const QPointer<BandcampLibraryGateway> guard{this};
    if(!m_active->timedOut && m_active->deadline.elapsed() >= m_active->request.timeoutMs) {
        onTimeout(token);
    }
    if(!guard || !m_active || m_active->request.token != token) {
        return;
    }
    if(m_active->timedOut || (m_active->withdrawn && !m_active->request.reportsCancellation())
       || !m_active->request.callbackContext) {
        abandonActive();
        return;
    }
    if(!m_api.owner || !m_api.playlistOwner) {
        failActive(failure(FooyinTrackCommitErrorCode::LibraryUnavailable, 0,
                           QStringLiteral("The music library or playlist handler was destroyed during persistence.")));
        return;
    }

    const QFuture<Fooyin::WriteResult> future = m_active->watcher->future();
    if(future.isCanceled()) {
        failActive(failure(m_active->withdrawn ? FooyinTrackCommitErrorCode::Cancelled
                                               : FooyinTrackCommitErrorCode::PersistenceFailed,
                           0, QStringLiteral("The library write was cancelled.")));
        return;
    }
    const Fooyin::WriteResult result = future.result();
    const qsizetype expected         = m_active->writeTargets.size();
    if(result.state != Fooyin::WriteState::Completed || result.failed > 0 || result.succeeded <= 0) {
        failActive(failure(m_active->withdrawn && result.state == Fooyin::WriteState::Cancelled
                               ? FooyinTrackCommitErrorCode::Cancelled
                               : FooyinTrackCommitErrorCode::PersistenceFailed,
                           0, QStringLiteral("The library did not complete every requested track write.")));
        return;
    }

    FooyinTrackCommitSuccess success{std::move(m_active->output), expected, m_active->newIdentityCount};
    if(BANDCAMP_TRACE_TRACKS().isDebugEnabled()) {
        qCDebug(BANDCAMP_TRACE_TRACKS).noquote()
            << formatTraceEvent(m_active->request.correlation, QStringLiteral("track_write_completed"),
                                {DiagnosticField::number(QStringLiteral("targets"), expected)});
    }
    qCDebug(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
        m_active->request.correlation, QStringLiteral("track_commit_completed"),
        {DiagnosticField::number(QStringLiteral("occurrences"), static_cast<qint64>(success.tracks.size())),
         DiagnosticField::number(QStringLiteral("updated_residents"), expected),
         DiagnosticField::number(QStringLiteral("new_idless"), static_cast<qint64>(success.newIdentityCount))});
    finishActive(std::move(success));
}

void BandcampLibraryGateway::onTimeout(quint64 token)
{
    if(!m_active || m_active->request.token != token || m_active->timedOut) {
        return;
    }

    m_active->timedOut = true;
    const QPointer<BandcampLibraryGateway> guard{this};
    cancelPhysicalWrite(m_active->cancelWrite);
    if(!guard || !m_active || m_active->request.token != token) {
        return;
    }
    FooyinTrackCommitFailure error = failure(FooyinTrackCommitErrorCode::PersistenceFailed, 0,
                                             QStringLiteral("The active library write timed out."));
    if(!m_active->watcher && !m_active->enteringWrite) {
        failActive(std::move(error));
        return;
    }
    logFailure(m_active->request.correlation, error);
    if(!m_active->callbackDelivered && m_active->request.callbackContext) {
        m_active->callbackDelivered = true;
        deliver(m_active->request.callbackContext, std::move(m_active->request.completion), error,
                m_active->request.correlation);
    }
}

void BandcampLibraryGateway::withdraw(quint64 token)
{
    if(m_active && m_active->request.token == token) {
        m_active->withdrawn = true;
        m_active->request.callbackContext.clear();
        m_active->request.completion = {};
        if(m_active->cancelWrite) {
            const QPointer<BandcampLibraryGateway> guard{this};
            cancelPhysicalWrite(m_active->cancelWrite);
            if(!guard || !m_active || m_active->request.token != token) {
                return;
            }
        }
        if(!m_active->watcher && !m_active->enteringWrite) {
            abandonActive();
        }
        return;
    }

    QQueue<CommitRequest> retained;
    while(!m_pending.isEmpty()) {
        CommitRequest request = m_pending.dequeue();
        if(request.token == token) {
            QObject::disconnect(request.receiverDestroyed);
        }
        else {
            retained.enqueue(std::move(request));
        }
    }
    m_pending = std::move(retained);
}

void BandcampLibraryGateway::finishActive(FooyinTrackCommitOutcome outcome)
{
    if(!m_active) {
        return;
    }

    ActiveCommit active = std::move(*m_active);
    m_active.reset();
    QObject::disconnect(active.request.receiverDestroyed);
    if(active.watcher) {
        active.watcher->disconnect(this);
        active.watcher->deleteLater();
    }
    if(const auto* error = std::get_if<FooyinTrackCommitFailure>(&outcome)) {
        if(error->code != FooyinTrackCommitErrorCode::Cancelled) {
            logFailure(active.request.correlation, *error);
        }
    }
    if(!active.callbackDelivered && (!active.withdrawn || active.request.reportsCancellation())
       && active.request.callbackContext) {
        deliver(active.request.callbackContext, std::move(active.request.completion), std::move(outcome),
                active.request.correlation);
    }
    scheduleNext();
}

void BandcampLibraryGateway::failActive(FooyinTrackCommitFailure error)
{
    if(!m_active) {
        return;
    }
    finishActive(std::move(error));
}

void BandcampLibraryGateway::abandonActive()
{
    if(!m_active) {
        return;
    }
    ActiveCommit active = std::move(*m_active);
    m_active.reset();
    QObject::disconnect(active.request.receiverDestroyed);
    if(active.watcher) {
        active.watcher->disconnect(this);
        active.watcher->deleteLater();
    }
    scheduleNext();
}

void BandcampLibraryGateway::deliver(QObject* context, Completion completion, FooyinTrackCommitOutcome outcome,
                                     const CorrelationContext& correlation) const
{
    QPointer<QObject> receiver{context};
    if(!receiver || !completion) {
        return;
    }

    const bool queued = QMetaObject::invokeMethod(
        receiver,
        [receiver, completion = std::move(completion), outcome = std::move(outcome)]() mutable {
            if(!receiver) {
                return;
            }
            completion(std::move(outcome));
        },
        Qt::QueuedConnection);
    if(!queued) {
        qCWarning(BANDCAMP_TRACKS).noquote()
            << formatTraceEvent(correlation, QStringLiteral("track_completion_dispatch_failed"), {});
    }
}

void BandcampLibraryGateway::traceTransportChange(const CorrelationContext& context, const Fooyin::Track& previous,
                                                  const Fooyin::Track& updated) const
{
    if(!BANDCAMP_TRACE_TRACKS().isDebugEnabled()) {
        return;
    }
    const QStringList changed = changedTransportProperties(previous, updated);
    if(changed.isEmpty()) {
        return;
    }

    qCDebug(BANDCAMP_TRACE_TRACKS).noquote() << formatTraceEvent(
        context, QStringLiteral("transport_updated"),
        {DiagnosticField::text(QStringLiteral("properties"), changed.join(u","_s)),
         DiagnosticField::text(QStringLiteral("reason"), QStringLiteral("transport-only resident snapshot merge")),
         DiagnosticField::url(QStringLiteral("old_source_url"),
                              QUrl{trackProperty(previous, BandcampSourceUrlProperty)}),
         DiagnosticField::url(QStringLiteral("new_source_url"),
                              QUrl{trackProperty(updated, BandcampSourceUrlProperty)}),
         DiagnosticField::text(QStringLiteral("old_expiry_ms"), trackProperty(previous, BandcampExpiresAtProperty)),
         DiagnosticField::text(QStringLiteral("new_expiry_ms"), trackProperty(updated, BandcampExpiresAtProperty))});
}

void BandcampLibraryGateway::logFailure(const CorrelationContext& context, const FooyinTrackCommitFailure& error) const
{
    const CorrelationContext failureContext = error.trackId > 0 ? context.withTrack(error.trackId) : context;
    qCWarning(BANDCAMP_TRACKS).noquote() << formatTraceEvent(
        failureContext, QStringLiteral("track_commit_failed"),
        {DiagnosticField::text(QStringLiteral("code"), errorCodeName(error.code)),
         DiagnosticField::text(QStringLiteral("reason"), error.reason)});
}
} // namespace Fooyin::Bandcamp
