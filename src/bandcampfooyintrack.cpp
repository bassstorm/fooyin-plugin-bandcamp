#include "bandcampfooyintrack.h"

#include "bandcampdiagnostics.h"
#include "bandcamplogging.h"
#include "bandcamptrackuri.h"

#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <limits>
#include <utility>

using namespace Qt::StringLiterals;

namespace Fooyin::Bandcamp {
namespace {
int sourceBitDepth(const QString& encoding, int depth)
{
    // Lossy decoders report PCM precision, not a source bit depth.
    return encoding == u"Lossy"_s ? -1 : depth;
}

std::optional<BandcampPageUrl> canonicalReleaseSource(const QString& text)
{
    auto source = parseBandcampPageUrl(text);
    if(!source.isValid() || source.kind == BandcampPageKind::Discography || source.url != text) {
        return std::nullopt;
    }
    return source;
}
} // namespace

const BandcampResolvedTransport* BandcampProjectedReleaseTransports::find(qint64 trackId) const
{
    const auto transport = std::ranges::find(transports, trackId, &BandcampResolvedTransport::trackId);
    return transport == transports.cend() ? nullptr : &*transport;
}

BandcampProjectedReleaseTransports projectReleaseTransports(const BandcampResolvedData& data, qint64 nowMs)
{
    BandcampProjectedReleaseTransports projected;
    const auto append = [&projected, nowMs](const BandcampTrack& track) {
        projected.admittedTrackIds.insert(track.id);
        const auto expiry = bandcampStreamExpiryMs(track.streamUrl);
        if(!expiry || *expiry <= nowMs) {
            return;
        }
        projected.transports.append({track.id, track.sourceUrl, track.streamUrl, *expiry});
    };

    if(const auto* album = std::get_if<BandcampAlbum>(&data)) {
        projected.albumId = album->metadata.id;
        projected.transports.reserve(album->tracks.size());
        for(const BandcampTrack& track : album->tracks) {
            append(track);
        }
    }
    else {
        const auto& resolved = std::get<BandcampResolvedTrack>(data);
        if(resolved.album) {
            projected.albumId = resolved.album->id;
        }
        append(resolved.track);
    }
    return projected;
}

void BandcampTransportHandoff::publish(const QList<BandcampResolvedTransport>& transports, qint64 nowMs)
{
    if(std::none_of(transports.cbegin(), transports.cend(),
                    [nowMs](const BandcampResolvedTransport& transport) { return transport.expiryMs > nowMs; })) {
        return;
    }

    ++m_generation;
    for(const BandcampResolvedTransport& transport : transports) {
        if(transport.expiryMs <= nowMs) {
            continue;
        }

        auto existing = m_entries.find(transport.trackId);
        if(existing != m_entries.end() && existing->expiryMs >= transport.expiryMs) {
            existing->generation = m_generation;
            continue;
        }
        m_entries.insert(transport.trackId, {transport.streamUrl, transport.expiryMs, m_generation});
    }

    for(auto entry = m_entries.begin(); entry != m_entries.end();) {
        if(entry->expiryMs <= nowMs || (m_generation > 1 && entry->generation + 1 < m_generation)) {
            entry = m_entries.erase(entry);
        }
        else {
            ++entry;
        }
    }
}

std::optional<QString> BandcampTransportHandoff::find(qint64 trackId, qint64 nowMs, qint64 refreshWindowMs) const
{
    const auto entry = m_entries.constFind(trackId);
    if(entry == m_entries.cend()
       || bandcampRefreshNeeded({BandcampExpiryState::Valid, entry->expiryMs}, nowMs, refreshWindowMs)) {
        return std::nullopt;
    }
    return entry->streamUrl;
}

void BandcampTransportHandoff::clear()
{
    m_entries.clear();
    m_generation = 0;
}

Fooyin::Track makeFooyinTrack(const BandcampResolvedTrack& resolved,
                              std::shared_ptr<Fooyin::TrackMetadataStore> metadataStore)
{
    const BandcampTrack& source = resolved.track;
    Fooyin::Track track{bandcampTrackUri(source.id), std::move(metadataStore)};
    track.setTitle(source.title);
    if(!source.artist.isEmpty()) {
        track.setArtists({source.artist});
    }
    if(resolved.album) {
        track.setAlbum(resolved.album->title);
        if(!resolved.album->artist.isEmpty()) {
            track.setAlbumArtists({resolved.album->artist});
        }
        track.setTrackTotal(QString::number(resolved.album->trackTotal));
    }
    if(source.releaseDate.isValid()) {
        track.setDate(source.releaseDate.toString(Qt::ISODate));
    }
    if(source.trackNumber != 0) {
        track.setTrackNumber(QString::number(source.trackNumber));
    }
    if(source.durationMs != 0) {
        track.setDuration(static_cast<uint64_t>(source.durationMs));
    }
    track.setMetadataWasRead(true);
    setBandcampTransport(track, source);
    track.generateHash();
    track.clearWasModified();
    return track;
}

Fooyin::Track makeFooyinImportTrack(const BandcampImportTrack& imported,
                                    std::shared_ptr<Fooyin::TrackMetadataStore> metadataStore)
{
    Fooyin::Track track = makeFooyinTrack(imported.resolved, std::move(metadataStore));
    applyBandcampStreamProperties(track, imported.streamProperties);
    track.generateHash();
    track.clearWasModified();
    return track;
}

bool BandcampStreamProperties::isEmpty() const
{
    return codec.isEmpty() && encoding.isEmpty() && sampleRate <= 0 && channels <= 0 && bitDepth <= 0 && bitrate <= 0;
}

BandcampStreamProperties bandcampStreamProperties(const Fooyin::Track& track)
{
    return {
        .codec      = track.codec(),
        .encoding   = track.encoding(),
        .sampleRate = track.sampleRate(),
        .channels   = track.channels(),
        .bitDepth   = track.bitDepth(),
        .bitrate    = track.bitrate(),
    };
}

BandcampStreamProperties bandcampDecoderStreamProperties(const Fooyin::Track& track, const Fooyin::AudioFormat& format)
{
    return {
        .codec      = track.codec(),
        .encoding   = track.encoding(),
        .sampleRate = format.sampleRate(),
        .channels   = format.channelCount(),
        .bitDepth   = sourceBitDepth(track.encoding(), format.bitdepth()),
        .bitrate    = track.bitrate(),
    };
}

void applyBandcampStreamProperties(Fooyin::Track& track, const BandcampStreamProperties& properties)
{
    if(!properties.codec.isEmpty()) {
        track.setCodec(properties.codec);
    }
    if(!properties.encoding.isEmpty()) {
        track.setEncoding(properties.encoding);
    }
    if(properties.sampleRate > 0) {
        track.setSampleRate(properties.sampleRate);
    }
    if(properties.channels > 0) {
        track.setChannels(properties.channels);
    }
    if(properties.bitDepth > 0) {
        track.setBitDepth(properties.bitDepth);
    }
    track.setBitDepth(sourceBitDepth(track.encoding(), track.bitDepth()));
    if(properties.bitrate > 0) {
        track.setBitrate(properties.bitrate);
    }
}

namespace {
void setBandcampTransportProperties(Fooyin::Track& track, const QString& sourceUrl, const QString& streamUrl,
                                    std::optional<qint64> expiryMs)
{
    track.setExtraProperty(StreamProviderProperty, u"bandcamp"_s);
    track.setExtraProperty(BandcampSourceUrlProperty, sourceUrl);
    track.setExtraProperty(BandcampStreamUrlProperty, streamUrl);
    if(expiryMs) {
        track.setExtraProperty(BandcampExpiresAtProperty, QString::number(*expiryMs));
    }
}
} // namespace

void setBandcampTransport(Fooyin::Track& track, const BandcampTrack& source)
{
    setBandcampTransportProperties(track, source.sourceUrl, source.streamUrl, bandcampStreamExpiryMs(source.streamUrl));
}

void setBandcampTransport(Fooyin::Track& track, const BandcampResolvedTransport& transport)
{
    setBandcampTransportProperties(track, transport.sourceUrl, transport.streamUrl, transport.expiryMs);
}

std::optional<qint64> bandcampStreamExpiryMs(const QString& streamUrl)
{
    const QUrl url{streamUrl, QUrl::StrictMode};
    static const QRegularExpression bandcampStreamHost{u"^t[0-9]+\\.bcbits\\.com$"_s};
    const QString path = url.path(QUrl::FullyDecoded);
    if(!url.host().contains(bandcampStreamHost) || !path.startsWith(u"/stream/"_s) || path.size() <= qsizetype{8}
       || path.at(8) == u'/') {
        return std::nullopt;
    }

    const QUrlQuery query{url};
    std::optional<QString> timestamp;
    for(const auto& [key, value] : query.queryItems(QUrl::FullyDecoded)) {
        if(key != u"ts"_s) {
            continue;
        }
        if(timestamp) {
            return std::nullopt;
        }
        timestamp = value;
    }
    if(!timestamp || timestamp->isEmpty()) {
        return std::nullopt;
    }
    for(const QChar ch : *timestamp) {
        if(ch < u'0' || ch > u'9') {
            return std::nullopt;
        }
    }

    bool ok                     = false;
    const qint64 seconds        = timestamp->toLongLong(&ok);
    constexpr qint64 MaxSeconds = std::numeric_limits<qint64>::max() / 1000;
    if(!ok || seconds <= 0 || seconds > MaxSeconds) {
        return std::nullopt;
    }
    return seconds * 1000;
}

BandcampPersistedTransportResult readBandcampPersistedTransport(const Fooyin::Track& track, qint64 id)
{
    const auto properties = track.extraProperties();
    if(!id || properties.value(StreamProviderProperty) != u"bandcamp"_s) {
        return BandcampTransportFailure{
            QStringLiteral("The selected track has inconsistent Bandcamp identity or provider state.")};
    }
    const auto source = canonicalReleaseSource(properties.value(BandcampSourceUrlProperty));
    if(!source) {
        return BandcampTransportFailure{QStringLiteral("The selected track has no canonical release source.")};
    }
    const QString streamText = properties.value(BandcampStreamUrlProperty);
    if(!isSupportedBandcampStreamUrl(streamText)) {
        return BandcampTransportFailure{QStringLiteral("The selected track has an invalid HTTPS stream locator.")};
    }
    BandcampStreamExpiry expiry;
    const QString expiryText = properties.value(BandcampExpiresAtProperty);
    if(!expiryText.isEmpty()) {
        bool ok                   = false;
        const qint64 milliseconds = expiryText.size() <= 19 ? expiryText.toLongLong(&ok) : 0;
        const auto observed       = bandcampStreamExpiryMs(streamText);
        if(ok && milliseconds > 0 && QString::number(milliseconds) == expiryText && observed
           && *observed == milliseconds) {
            expiry = {BandcampExpiryState::Valid, milliseconds};
        }
        else {
            expiry.state = BandcampExpiryState::Invalid;
        }
    }
    return BandcampPersistedTransport{*source, streamText, expiry};
}

bool bandcampRefreshNeeded(BandcampStreamExpiry expiry, qint64 nowMs, qint64 windowMs)
{
    return expiry.state != BandcampExpiryState::Valid || expiry.milliseconds <= nowMs
        || expiry.milliseconds - nowMs < windowMs;
}

bool isBandcampTrack(const Fooyin::Track& track)
{
    return parseBandcampTrackUri(track.filepath()).has_value();
}

bool containsBandcampTrack(const Fooyin::TrackList& tracks)
{
    for(const Fooyin::Track& track : tracks) {
        if(isBandcampTrack(track)) {
            return true;
        }
    }
    return false;
}

QList<QUrl> bandcampReleaseUrls(const Fooyin::TrackList& tracks)
{
    QList<QUrl> urls;
    QSet<QString> seen;
    for(const Fooyin::Track& track : tracks) {
        const auto id = parseBandcampTrackUri(track.filepath());
        if(!id) {
            continue;
        }
        const QString source = track.extraProperties().value(BandcampSourceUrlProperty);
        if(source.isEmpty()) {
            continue;
        }
        if(seen.contains(source)) {
            continue;
        }
        seen.insert(source);
        const QUrl url{source};
        if(url.scheme() != u"http"_s && url.scheme() != u"https"_s) {
            qCWarning(BANDCAMP_UI).noquote() << formatTraceEvent(
                CorrelationContext{.trackId = *id}, QStringLiteral("open_release_skipped_non_web_url"), {});
            continue;
        }
        urls.append(url);
    }
    return urls;
}
} // namespace Fooyin::Bandcamp
