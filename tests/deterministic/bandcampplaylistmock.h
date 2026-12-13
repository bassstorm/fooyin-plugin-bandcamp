#pragma once

#include "bandcamptrackuri.h"

#include <core/track.h>

#include <QList>
#include <QSet>

namespace Fooyin::Bandcamp::Test {
inline Fooyin::TrackList targetedPlaylistTracks(const Fooyin::TrackList& playlist, const QSet<qint64>& requestedIds)
{
    Fooyin::TrackList matches;
    QSet<qint64> unresolved = requestedIds;
    for(const Fooyin::Track& resident : playlist) {
        const auto id = parseBandcampTrackUri(resident.filepath());
        if(!id || !unresolved.contains(*id)) {
            continue;
        }
        matches.push_back(resident);
        unresolved.remove(*id);
        if(unresolved.isEmpty()) {
            break;
        }
    }
    return matches;
}

inline Fooyin::TrackList targetedPlaylistTracks(const QList<Fooyin::TrackList>& playlists,
                                                const QSet<qint64>& requestedIds)
{
    Fooyin::TrackList matches;
    QSet<qint64> unresolved = requestedIds;
    for(const Fooyin::TrackList& playlist : playlists) {
        for(const Fooyin::Track& resident : playlist) {
            const auto id = parseBandcampTrackUri(resident.filepath());
            if(!id || !unresolved.contains(*id)) {
                continue;
            }
            matches.push_back(resident);
            unresolved.remove(*id);
            if(unresolved.isEmpty()) {
                return matches;
            }
        }
    }
    return matches;
}
} // namespace Fooyin::Bandcamp::Test
