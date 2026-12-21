#pragma once

#include "bandcampfooyintrack.h"

#include <QHash>

#include <memory>
#include <optional>

namespace Fooyin::Bandcamp::Private {
struct RefreshEvaluation
{
    qsizetype evaluated{0};
    qsizetype skippedMissing{0};
    qsizetype skippedExpired{0};
    qsizetype skippedOlder{0};
    qsizetype unchanged{0};
};

struct WritePlanChange
{
    qint64 trackId{0};
    Fooyin::Track previous;
    Fooyin::Track updated;
};

struct WritePlan
{
    Fooyin::TrackList output;
    Fooyin::TrackList writeTargets;
    qsizetype newIdentityCount{0};
    std::optional<RefreshEvaluation> refreshEvaluation;
    // When requested, the first evaluated resident per identity, including no-ops.
    QList<WritePlanChange> changes;
};

[[nodiscard]] QStringList changedTransportProperties(const Fooyin::Track& previous, const Fooyin::Track& updated);
[[nodiscard]] QStringList changedStreamProperties(const Fooyin::Track& previous, const Fooyin::Track& updated);

[[nodiscard]] WritePlan planImport(const QList<BandcampImportTrack>& incoming,
                                   const std::shared_ptr<Fooyin::TrackMetadataStore>& metadataStore,
                                   const QHash<qint64, Fooyin::Track>& residents, bool collectChanges);
[[nodiscard]] WritePlan planRefreshRelease(const QList<BandcampResolvedTransport>& transports,
                                           const QHash<qint64, Fooyin::Track>& residents, qint64 commitNowMs,
                                           bool collectChanges);
// An absent plan means that the selected identity has no writable resident.
[[nodiscard]] std::optional<WritePlan> planStreamProperties(qint64 trackId, const BandcampStreamProperties& properties,
                                                            const QHash<qint64, Fooyin::Track>& residents,
                                                            bool collectChanges);
} // namespace Fooyin::Bandcamp::Private
