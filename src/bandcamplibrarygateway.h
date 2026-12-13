#pragma once

#include "bandcampdiagnostics.h"
#include "bandcampfooyintrack.h"

#include <core/library/musiclibrary.h>

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QQueue>
#include <QSet>

#include <functional>
#include <memory>
#include <optional>
#include <variant>

namespace Fooyin {
class PlaylistHandler;
}

namespace Fooyin::Bandcamp {
inline constexpr int LibraryWriteTimeoutMs = 10'000;

struct FooyinLibraryApi
{
    QPointer<QObject> owner;
    std::function<Fooyin::TrackList()> tracks;
    std::function<Fooyin::Track(int)> trackForId;
    QPointer<QObject> playlistOwner;
    // Returns only the first occurrence found for each requested track ID, in playlist evaluation order.
    std::function<Fooyin::TrackList(const QSet<qint64>&)> playlistTracks;
    std::function<std::shared_ptr<Fooyin::TrackMetadataStore>()> metadataStore;
    std::function<Fooyin::WriteRequest(const Fooyin::TrackList&)> writeTrackMetadata;
};

[[nodiscard]] FooyinLibraryApi fooyinLibraryApi(Fooyin::MusicLibrary* library, Fooyin::PlaylistHandler* playlists);

struct FooyinTrackCommitSuccess
{
    // Occurrence count/order is identical to the incoming list. New tracks remain ID-less
    // for the normal playlist insertion path.
    Fooyin::TrackList tracks;
    qsizetype updatedResidentCount{0};
    qsizetype newIdentityCount{0};
};

enum class FooyinTrackCommitErrorCode : quint8
{
    Cancelled,
    MissingResident,
    InvalidTimeout,
    LibraryUnavailable,
    WrongThread,
    PersistenceFailed,
    HostOperationFailed,
};

struct FooyinTrackCommitFailure
{
    FooyinTrackCommitErrorCode code{FooyinTrackCommitErrorCode::HostOperationFailed};
    qint64 trackId{0};
    QString reason;
};

using FooyinTrackCommitOutcome = std::variant<FooyinTrackCommitSuccess, FooyinTrackCommitFailure>;

class BandcampLibraryGateway final : public QObject
{
public:
    using Completion = std::function<void(FooyinTrackCommitOutcome)>;

    explicit BandcampLibraryGateway(FooyinLibraryApi api, QObject* parent = nullptr);
    ~BandcampLibraryGateway() override;

    // Cancels the request with this token without withdrawing other clients' requests.
    void cancelRequest(quint64 token);
    void cancel();
    quint64 commit(QList<BandcampResolvedTrack> incoming, QObject* callbackContext, CorrelationContext correlation,
                   Completion completion, int timeoutMs = LibraryWriteTimeoutMs);
    quint64 commitImport(QList<BandcampImportTrack> incoming, QObject* callbackContext, CorrelationContext correlation,
                         Completion completion, int timeoutMs = LibraryWriteTimeoutMs);
    quint64 updateStreamProperties(qint64 trackId, int fooyinDbId, BandcampStreamProperties properties,
                                   QObject* callbackContext, CorrelationContext correlation, Completion completion,
                                   int timeoutMs = LibraryWriteTimeoutMs);
    // Success `tracks` contains only the residents whose transport was written, in evaluation order. Missing,
    // expired, older, and already-current entries are skipped silently. This differs from commitImport's
    // occurrence-preserving result contract.
    quint64 refreshReleaseTransport(QList<BandcampResolvedTransport> releaseTransports, QObject* callbackContext,
                                    CorrelationContext correlation, Completion completion,
                                    int timeoutMs = LibraryWriteTimeoutMs);

private:
    struct ImportWork
    {
        QList<BandcampImportTrack> incoming;
    };
    struct RefreshReleaseWork
    {
        QList<BandcampResolvedTransport> transports;
    };
    struct StreamPropertiesWork
    {
        qint64 trackId{0};
        int fooyinDbId{0};
        BandcampStreamProperties properties;
    };
    using CommitWork = std::variant<ImportWork, RefreshReleaseWork, StreamPropertiesWork>;

    [[nodiscard]] quint64 enqueue(CommitWork work, int timeoutMs, QObject* callbackContext,
                                  CorrelationContext correlation, Completion completion);
    struct CommitRequest
    {
        quint64 token{0};
        CommitWork work;
        int timeoutMs{0};
        QPointer<QObject> callbackContext;
        CorrelationContext correlation;
        Completion completion;
        QMetaObject::Connection receiverDestroyed;

        [[nodiscard]] bool reportsCancellation() const
        {
            return !std::holds_alternative<ImportWork>(work);
        }
    };

    struct RefreshEvaluation
    {
        qsizetype evaluated{0};
        qsizetype skippedMissing{0};
        qsizetype skippedExpired{0};
        qsizetype skippedOlder{0};
        qsizetype unchanged{0};
    };
    struct WritePlan
    {
        Fooyin::TrackList output;
        Fooyin::TrackList writeTargets;
        qsizetype newIdentityCount{0};
        std::optional<RefreshEvaluation> refreshEvaluation;
    };
    using WritePlanOutcome = std::variant<WritePlan, FooyinTrackCommitFailure>;

    struct ActiveCommit
    {
        CommitRequest request;
        Fooyin::TrackList output;
        Fooyin::TrackList writeTargets;
        qsizetype newIdentityCount{0};
        QPointer<QFutureWatcher<Fooyin::WriteResult>> watcher;
        std::function<void()> cancelWrite;
        QElapsedTimer deadline;
        bool timedOut{false};
        bool callbackDelivered{false};
        bool withdrawn{false};
        bool enteringWrite{false};
    };

    void scheduleNext();
    void startNext();
    void start(const CommitRequest& request);
    [[nodiscard]] std::optional<QHash<qint64, Fooyin::Track>>
    resolveResidents(const CommitRequest& request, quint64 token, const QSet<qint64>& requestedIds);
    [[nodiscard]] WritePlanOutcome planImport(const QList<BandcampImportTrack>& incoming,
                                              const std::shared_ptr<Fooyin::TrackMetadataStore>& metadataStore,
                                              const QHash<qint64, Fooyin::Track>& residents,
                                              const CorrelationContext& correlation) const;
    [[nodiscard]] WritePlanOutcome planRefreshRelease(const QList<BandcampResolvedTransport>& transports,
                                                      const QHash<qint64, Fooyin::Track>& residents,
                                                      const CorrelationContext& correlation) const;
    [[nodiscard]] WritePlanOutcome planStreamProperties(const StreamPropertiesWork& work,
                                                        const QHash<qint64, Fooyin::Track>& residents,
                                                        const CorrelationContext& correlation) const;
    void beginWrite(quint64 token, const CommitRequest& request);
    void onWriteFinished(quint64 token);
    void onTimeout(quint64 token);
    void withdraw(quint64 token);
    void failActive(FooyinTrackCommitFailure error);
    void finishActive(FooyinTrackCommitOutcome outcome);
    void abandonActive();
    void deliver(QObject* context, Completion completion, FooyinTrackCommitOutcome outcome,
                 const CorrelationContext& correlation) const;
    void traceTransportChange(const CorrelationContext& context, const Fooyin::Track& previous,
                              const Fooyin::Track& updated) const;
    void logFailure(const CorrelationContext& context, const FooyinTrackCommitFailure& failure) const;

    FooyinLibraryApi m_api;
    QQueue<CommitRequest> m_pending;
    std::optional<ActiveCommit> m_active;
    quint64 m_nextToken{1};
    bool m_nextScheduled{false};
    bool m_cancelled{false};
};
} // namespace Fooyin::Bandcamp
