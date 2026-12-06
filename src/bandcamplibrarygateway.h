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
    QPointer<QObject> playlistOwner;
    // Copied in current playlist order, then occurrence order, on the owning thread.
    std::function<Fooyin::TrackList()> playlistTracks;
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

    struct StreamPropertiesUpdate
    {
        qint64 trackId{0};
        BandcampStreamProperties properties;
    };

    explicit BandcampLibraryGateway(FooyinLibraryApi api, QObject* parent = nullptr);
    ~BandcampLibraryGateway() override;

    // Cancels the request with this token without withdrawing other clients' requests.
    void cancelRequest(quint64 token);
    void cancel();
    quint64 commit(QList<BandcampResolvedTrack> incoming, QObject* callbackContext, CorrelationContext correlation,
                   Completion completion, int timeoutMs = LibraryWriteTimeoutMs);
    quint64 commitImport(QList<BandcampImportTrack> incoming, QObject* callbackContext, CorrelationContext correlation,
                         Completion completion, int timeoutMs = LibraryWriteTimeoutMs);
    quint64 updateStreamProperties(qint64 trackId, BandcampStreamProperties properties, QObject* callbackContext,
                                   CorrelationContext correlation, Completion completion,
                                   int timeoutMs = LibraryWriteTimeoutMs);
    // Success `tracks` contains only the residents whose transport was written, in evaluation order. Missing,
    // expired, older, and already-current entries are skipped silently. This differs from commitImport's
    // occurrence-preserving result contract.
    quint64 refreshReleaseTransport(QList<BandcampResolvedTransport> releaseTransports, QObject* callbackContext,
                                    CorrelationContext correlation, Completion completion,
                                    int timeoutMs = LibraryWriteTimeoutMs);

private:
    enum class CommitMode : quint8
    {
        Import,
        RefreshRelease,
        StreamProperties,
    };

    [[nodiscard]] quint64 enqueue(QList<BandcampImportTrack> incoming,
                                  QList<BandcampResolvedTransport> releaseTransports, int timeoutMs,
                                  QObject* callbackContext, CorrelationContext correlation, Completion completion,
                                  CommitMode mode,
                                  std::optional<StreamPropertiesUpdate> propertiesUpdate = std::nullopt);
    struct CommitRequest
    {
        quint64 token{0};
        QList<BandcampImportTrack> incoming;
        QList<BandcampResolvedTransport> releaseTransports;
        int timeoutMs{0};
        QPointer<QObject> callbackContext;
        CorrelationContext correlation;
        Completion completion;
        QMetaObject::Connection receiverDestroyed;
        CommitMode mode{CommitMode::Import};
        std::optional<StreamPropertiesUpdate> propertiesUpdate;

        [[nodiscard]] bool reportsCancellation() const
        {
            return mode != CommitMode::Import;
        }
    };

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
