#pragma once

#include "bandcampmodel.h"
#include "bandcampurl.h"

#include <core/constants.h>
#include <core/engine/audioformat.h>
#include <core/track.h>
#include <core/trackmetadatastore.h>

#include <QHash>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <memory>
#include <optional>
#include <variant>

namespace Fooyin::Bandcamp {
inline constexpr auto StreamProviderProperty    = Fooyin::Constants::PlaybackSource::Provider;
inline constexpr auto BandcampSourceUrlProperty = "_BANDCAMP_SOURCE_URL";
inline constexpr auto BandcampStreamUrlProperty = "_BANDCAMP_STREAM_URL";
inline constexpr auto BandcampExpiresAtProperty = "_BANDCAMP_EXPIRES_AT";

enum class BandcampExpiryState : quint8
{
    Valid,
    Unset,
    Invalid,
};

struct BandcampStreamExpiry
{
    BandcampExpiryState state{BandcampExpiryState::Unset};
    qint64 milliseconds{0};
};

struct BandcampPersistedTransport
{
    BandcampPageUrl source;
    QString streamUrl;
    BandcampStreamExpiry expiry;
};

struct BandcampResolvedTransport
{
    qint64 trackId{0};
    QString sourceUrl;
    QString streamUrl;
    qint64 expiryMs{0};
};

struct BandcampStreamProperties
{
    QString codec;
    QString encoding;
    int sampleRate{0};
    int channels{0};
    int bitDepth{0};
    int bitrate{0};

    bool operator==(const BandcampStreamProperties&) const = default;
    [[nodiscard]] bool isEmpty() const;
};

struct BandcampImportTrack
{
    BandcampResolvedTrack resolved;
    BandcampStreamProperties streamProperties;
};

struct BandcampTransportFailure
{
    QString reason;
};

using BandcampPersistedTransportResult = std::variant<BandcampPersistedTransport, BandcampTransportFailure>;

// Reason every consumer reports when the resolved release admits no locator for the track it announced.
inline const QString TrackNotAdmittedReason{QStringLiteral("The track is not available in the resolved release.")};

struct BandcampProjectedReleaseTransports
{
    QList<BandcampResolvedTransport> transports; // Locators with a valid future expiry, in release order.
    // Every admitted track ID, including those whose locator has no usable future expiry.
    QSet<qint64> admittedTrackIds;
    qint64 albumId{0};

    // Returns nullptr when the track was not admitted or its stream is unusable.
    [[nodiscard]] const BandcampResolvedTransport* find(qint64 trackId) const;
};

[[nodiscard]] BandcampProjectedReleaseTransports projectReleaseTransports(const BandcampResolvedData& data,
                                                                          qint64 nowMs);

// Main-thread only: a plain hash table without synchronization.
class BandcampTransportHandoff
{
public:
    void publish(const QList<BandcampResolvedTransport>& transports, qint64 nowMs);
    [[nodiscard]] std::optional<QString> find(qint64 trackId, qint64 nowMs, qint64 refreshWindowMs) const;
    void clear();

private:
    struct Entry
    {
        QString streamUrl;
        qint64 expiryMs{0};
        quint64 generation{0};
    };

    QHash<qint64, Entry> m_entries;
    quint64 m_generation{0};
};

[[nodiscard]] Fooyin::Track makeFooyinTrack(const BandcampResolvedTrack& resolved,
                                            std::shared_ptr<Fooyin::TrackMetadataStore> metadataStore = {});
[[nodiscard]] Fooyin::Track makeFooyinImportTrack(const BandcampImportTrack& imported,
                                                  std::shared_ptr<Fooyin::TrackMetadataStore> metadataStore = {});
[[nodiscard]] BandcampStreamProperties bandcampStreamProperties(const Fooyin::Track& track);
[[nodiscard]] BandcampStreamProperties bandcampDecoderStreamProperties(const Fooyin::Track& track,
                                                                       const Fooyin::AudioFormat& format);
void applyBandcampStreamProperties(Fooyin::Track& track, const BandcampStreamProperties& properties);
void setBandcampTransport(Fooyin::Track& track, const BandcampTrack& source);
void setBandcampTransport(Fooyin::Track& track, const BandcampResolvedTransport& transport);
[[nodiscard]] std::optional<qint64> bandcampStreamExpiryMs(const QString& streamUrl);
[[nodiscard]] BandcampPersistedTransportResult readBandcampPersistedTransport(const Fooyin::Track& track, qint64 id);
[[nodiscard]] bool bandcampRefreshNeeded(BandcampStreamExpiry expiry, qint64 nowMs, qint64 windowMs);
[[nodiscard]] bool isBandcampTrack(const Fooyin::Track& track);
[[nodiscard]] bool containsBandcampTrack(const Fooyin::TrackList& tracks);
[[nodiscard]] QList<QUrl> bandcampReleaseUrls(const Fooyin::TrackList& tracks);
} // namespace Fooyin::Bandcamp
