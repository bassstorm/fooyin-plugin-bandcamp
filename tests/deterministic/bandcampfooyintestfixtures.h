#pragma once

#include "bandcampfooyintrack.h"

#include <utility>

namespace BandcampFooyinTest {
using namespace Qt::StringLiterals;
using namespace Fooyin::Bandcamp;

inline const QString AlbumSource{u"https://artist.bandcamp.com/album/parent"_s};
inline const QString TrackSource{u"https://artist.bandcamp.com/track/solo"_s};
inline const QString SignedStream{
    u"https://t4.bcbits.com/stream/0123456789abcdef0123456789abcdef?token=one&ts=1793621993"_s};
inline const QString OtherSignedStream{
    u"https://t4.bcbits.com/stream/fedcba9876543210fedcba9876543210?token=two&ts=4102444800"_s};

inline QString signedStream(qint64 expiryMs, const QString& token = u"token"_s)
{
    return u"https://t4.bcbits.com/stream/batch?"_s + token + u"=private&ts="_s + QString::number(expiryMs / 1000);
}

inline BandcampResolvedTrack memberTrack(qint64 id = 42, QString stream = SignedStream)
{
    BandcampTrack track;
    track.id          = id;
    track.title       = u"  Recording title  "_s;
    track.artist      = u"Recording artist"_s;
    track.sourceUrl   = AlbumSource;
    track.streamUrl   = std::move(stream);
    track.releaseDate = QDate{2018, 5, 6};
    track.trackNumber = 4;
    track.durationMs  = 12345;

    BandcampAlbumMetadata album;
    album.id          = 77;
    album.title       = u"Containing album"_s;
    album.artist      = u"Album artist"_s;
    album.sourceUrl   = AlbumSource;
    album.releaseDate = QDate{2010, 1, 2};
    album.trackTotal  = 8;
    return {std::move(track), std::move(album)};
}

inline BandcampResolvedTransport resolvedTransport(BandcampResolvedTrack resolved)
{
    return {resolved.track.id, resolved.track.sourceUrl, resolved.track.streamUrl,
            bandcampStreamExpiryMs(resolved.track.streamUrl).value_or(0)};
}

inline BandcampResolvedTrack standaloneTrack(qint64 id = 43)
{
    BandcampTrack track;
    track.id        = id;
    track.title     = u"Standalone title"_s;
    track.artist    = u"Standalone artist"_s;
    track.sourceUrl = TrackSource;
    track.streamUrl = u"https://cdn.example.com/solo.mp3?sig=private"_s;
    return {std::move(track), std::nullopt};
}

inline Fooyin::Track project(const BandcampResolvedTrack& resolved)
{
    return makeFooyinTrack(resolved);
}

inline Fooyin::Track residentWithUserEdits(int databaseId)
{
    Fooyin::Track track = project(memberTrack(42, u"https://cdn.example.com/old.mp3?sig=old"_s));
    track.setId(databaseId);
    track.setLibraryId(12);
    track.setTitle(u"User-edited title"_s);
    track.setArtists({u"User-edited artist"_s});
    track.setAlbum(u"User-edited album"_s);
    track.setAlbumArtists({u"User-edited album artist"_s});
    track.setDate(u"2023-02-01"_s);
    track.setTrackNumber(u"19"_s);
    track.setTrackTotal(u"21"_s);
    track.setPlayCount(6);
    track.setRating(0.8F);
    track.setLoved(true);
    track.setFirstPlayed(1234);
    track.setLastPlayed(5678);
    track.replaceExtraTag(u"MOOD"_s, u"User mood"_s);
    track.replaceExtraTag(u"COVERART"_s, u"https://covers.example.org/user-art.jpg"_s);
    track.setHash(u"user-stable-hash"_s);
    track.setExtraProperty(u"_USER_PROPERTY"_s, u"retain me"_s);
    track.clearWasModified();
    return track;
}
} // namespace BandcampFooyinTest
