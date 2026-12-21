#include "bandcamptrackwriteplanner_p.h"

#include <QSet>

#include <utility>

namespace Fooyin::Bandcamp::Private {
namespace {
QString trackProperty(const Fooyin::Track& track, const QString& name)
{
    return track.extraProperties().value(name);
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
} // namespace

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

WritePlan planImport(const QList<BandcampImportTrack>& incoming,
                     const std::shared_ptr<Fooyin::TrackMetadataStore>& metadataStore,
                     const QHash<qint64, Fooyin::Track>& residents, bool collectChanges)
{
    WritePlan plan;
    plan.output.reserve(incoming.size());
    plan.writeTargets.reserve(incoming.size());
    QSet<int> writeTargetIds;
    QSet<qint64> newIdentityIds;
    QSet<qint64> recordedTrackIds;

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

        if(collectChanges && resident != residents.cend() && !recordedTrackIds.contains(id)) {
            recordedTrackIds.insert(id);
            plan.changes.append({id, previous, updated});
        }
        plan.output.push_back(std::move(updated));
    }

    plan.newIdentityCount = static_cast<qsizetype>(newIdentityIds.size());
    return plan;
}

WritePlan planRefreshRelease(const QList<BandcampResolvedTransport>& transports,
                             const QHash<qint64, Fooyin::Track>& residents, qint64 commitNowMs, bool collectChanges)
{
    WritePlan plan;
    plan.output.reserve(transports.size());
    plan.writeTargets.reserve(transports.size());
    QSet<int> writeTargetIds;
    RefreshEvaluation evaluation;
    evaluation.evaluated = transports.size();
    QSet<qint64> recordedTrackIds;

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
        if(collectChanges && !recordedTrackIds.contains(transport.trackId)) {
            recordedTrackIds.insert(transport.trackId);
            plan.changes.append({transport.trackId, previous, updated});
        }
    }

    plan.refreshEvaluation = evaluation;
    return plan;
}

std::optional<WritePlan> planStreamProperties(qint64 trackId, const BandcampStreamProperties& properties,
                                              const QHash<qint64, Fooyin::Track>& residents, bool collectChanges)
{
    const auto resident = residents.constFind(trackId);
    if(resident == residents.cend() || resident->id() <= 0) {
        return std::nullopt;
    }

    WritePlan plan;
    const Fooyin::Track previous = resident.value();
    Fooyin::Track updated        = previous;
    applyBandcampStreamProperties(updated, properties);
    if(collectChanges) {
        plan.changes.append({trackId, previous, updated});
    }
    if(!changedStreamProperties(previous, updated).isEmpty()) {
        plan.writeTargets.push_back(updated);
    }
    plan.output.push_back(std::move(updated));
    return plan;
}
} // namespace Fooyin::Bandcamp::Private
