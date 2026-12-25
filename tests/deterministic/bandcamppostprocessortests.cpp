#include "bandcampassembly.h"
#include "bandcamplogcapture.h"
#include "bandcampmodel.h"
#include "bandcampparser.h"
#include "bandcamppostprocessor.h"
#include "bandcamptestpages.h"

#include <QElapsedTimer>
#include <QtTest>

using namespace Qt::StringLiterals;
using namespace Fooyin::Bandcamp;
using namespace BandcampTestPages;

namespace {
const QUrl AlbumUrl{u"https://artist.bandcamp.com/album/release"_s};
const QUrl TrackUrl{u"https://artist.bandcamp.com/track/recording"_s};
const QUrl OtherTrackUrl{u"https://artist.bandcamp.com/track/other"_s};
const QString ChildStream{u"https://cdn.example.com/parent-stream.mp3?sig=child"_s};
const QString PageStream{u"https://cdn.example.com/page-stream.mp3?sig=page"_s};

template <typename T>
CandidateField<T> explicitValue(T value)
{
    return CandidateField<T>::usable(std::move(value), FieldProvenance::Explicit);
}

AlbumCandidate albumCandidate(qint64 id = 40, QString title = u"Album"_s, QList<TrackCandidate> tracks = {})
{
    AlbumCandidate album;
    album.id          = explicitValue(id);
    album.sourceUrl   = explicitValue(AlbumUrl);
    album.title       = explicitValue(std::move(title));
    album.artist      = explicitValue(QStringLiteral("Album artist"));
    album.releaseDate = explicitValue(QDate(2020, 1, 1));
    album.tracks      = std::move(tracks);
    return album;
}

TrackCandidate child(qint64 id, QString title, QString stream = ChildStream)
{
    TrackCandidate candidate;
    candidate.recordState = FieldState::Usable;
    candidate.id          = explicitValue(id);
    candidate.title       = explicitValue(std::move(title));
    candidate.artist      = explicitValue(QStringLiteral("Album artist"));
    candidate.trackNumber = explicitValue(qint64{1});
    candidate.durationMs  = explicitValue(qint64{120000});
    candidate.streamUrl   = explicitValue(std::move(stream));
    return candidate;
}

QList<TrackCandidate> sixChildren()
{
    QList<TrackCandidate> children;
    for(qint64 id = 1; id <= 6; ++id) {
        TrackCandidate candidate = child(id, QString::number(id) + u" Song"_s);
        candidate.declaredIndex  = id - 1;
        children.append(candidate);
    }
    return children;
}

void brokenStream(TrackCandidate& childTrack)
{
    childTrack.streamUrl = CandidateField<QString>::missing();
}

TrackPageCandidate trackPage(qint64 id = 1)
{
    TrackPageCandidate page;
    page.sourceUrl          = explicitValue(TrackUrl);
    page.track.recordState  = FieldState::Usable;
    page.track.id           = explicitValue(id);
    page.track.title        = explicitValue(QStringLiteral("Page title"));
    page.track.artist       = explicitValue(QStringLiteral("Page artist"));
    page.track.trackNumber  = explicitValue(qint64{7});
    page.track.durationMs   = explicitValue(qint64{150000});
    page.track.streamUrl    = explicitValue(PageStream);
    page.matchingRecord     = CandidateField<qsizetype>::usable(0, FieldProvenance::Explicit);
    page.parent.declaration = ParentDeclaration::AlbumBacked;
    page.parent.albumId     = explicitValue(qint64{40});
    page.parent.albumUrl    = explicitValue(AlbumUrl);
    return page;
}

template <typename T>
const ResolutionError* failure(const T& outcome)
{
    const auto* failed = std::get_if<ResolutionFailure>(&outcome);
    return failed ? &failed->error : nullptr;
}

BandcampTrack trackValue(qint64 id, QString title, QString artist = {}, int number = 0)
{
    BandcampTrack track;
    track.id          = id;
    track.title       = std::move(title);
    track.artist      = std::move(artist);
    track.trackNumber = number;
    track.sourceUrl   = AlbumUrl.toString();
    track.streamUrl   = ChildStream;
    return track;
}

void verifyParserNullOptionals()
{
    const auto parsedAlbum = parseReleasePage(
        albumPage(R"({"type":"album","id":40,"title":"Album","artist":null,"release_date":null,"art_id":null})",
                  {streamEntry(R"("id":1,"title":"Song","artist":null,"track_num":null,"duration":null)")}),
        AlbumUrl);
    const auto* albumSuccess = std::get_if<ResolutionSuccess<ReleaseCandidate>>(&parsedAlbum);
    QVERIFY(albumSuccess);
    const auto* album = std::get_if<AlbumCandidate>(&albumSuccess->value);
    QVERIFY(album);
    QCOMPARE(album->artist.state, FieldState::Invalid);
    QCOMPARE(album->releaseDate.state, FieldState::Invalid);
    QCOMPARE(album->tracks.first().artist.state, FieldState::Invalid);
    QCOMPARE(album->tracks.first().trackNumber.state, FieldState::Invalid);
    QCOMPARE(album->tracks.first().durationMs.state, FieldState::Invalid);

    auto admittedAlbum = admitAlbum(*album);
    QVERIFY(isSuccess(admittedAlbum));
    auto albumAdmission = std::get<ResolutionSuccess<AlbumAdmission>>(admittedAlbum).value;
    postProcessAlbum(albumAdmission);
    QVERIFY(albumAdmission.album.metadata.artist.isEmpty());
    QVERIFY(!albumAdmission.album.metadata.releaseDate.isValid());
    QVERIFY(albumAdmission.album.tracks.first().artist.isEmpty());
    QCOMPARE(albumAdmission.album.tracks.first().trackNumber, 1);
    QCOMPARE(albumAdmission.album.tracks.first().durationMs, qint64{0});

    const QUrl standaloneUrl{u"https://artist.bandcamp.com/track/solo"_s};
    const auto parsedTrack = parseReleasePage(
        tralbumPage(
            R"({"current":{"type":"track","id":77,"title":"Solo","artist":null,"track_number":null,"release_date":null,"art_id":null,"album_id":null},"artist":null,"art_id":null,"album_url":null,"trackinfo":[{"id":77,"title":"Solo","artist":null,"track_num":null,"duration":null,"file":{"mp3-128":"https://cdn.example.com/solo.mp3?sig=solo"}}]})"),
        standaloneUrl);
    const auto* trackSuccess = std::get_if<ResolutionSuccess<ReleaseCandidate>>(&parsedTrack);
    QVERIFY(trackSuccess);
    const auto* page = std::get_if<TrackPageCandidate>(&trackSuccess->value);
    QVERIFY(page);
    QCOMPARE(page->track.trackNumber.state, FieldState::Invalid);
    QCOMPARE(page->track.releaseDate.state, FieldState::Invalid);

    auto admittedTrack = admitStandaloneTrack(*page);
    QVERIFY(isSuccess(admittedTrack));
    auto trackAdmission = std::get<ResolutionSuccess<TrackAdmission>>(admittedTrack).value;
    postProcessTrack(trackAdmission);
    QVERIFY(!trackAdmission.result.album.has_value());
    QVERIFY(!trackAdmission.result.track.releaseDate.isValid());
    QCOMPARE(trackAdmission.result.track.trackNumber, 0);
    QCOMPARE(trackAdmission.result.track.streamUrl, u"https://cdn.example.com/solo.mp3?sig=solo"_s);
}

} // namespace

class AdmissionAndProcessorTests : public QObject
{
    Q_OBJECT

private slots:
    void wholeAlbumAdmitsOnlyValidCompleteMembership()
    {
        auto album        = albumCandidate(40, u"Release"_s, {child(1, u"One"_s), child(2, u"Two"_s)});
        const auto result = admitAlbum(album);
        QVERIFY(isSuccess(result));
        const auto& admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        QCOMPARE(admitted.album.metadata.id, qint64{40});
        QCOMPARE(admitted.album.metadata.title, u"Release"_s);
        QCOMPARE(admitted.album.metadata.trackTotal, 2);
        QCOMPARE(admitted.album.tracks.size(), qsizetype{2});
        QCOMPARE(admitted.album.tracks.at(0).streamUrl, ChildStream);
    }

    void albumRejectsMissingRequiredMetadata()
    {
        auto album        = albumCandidate();
        album.title       = CandidateField<QString>::missing();
        const auto result = admitAlbum(album);
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->code, ResolutionErrorCode::RequiredFieldMissing);
        QCOMPARE(failure(result)->field, u"album.title"_s);
    }

    void invalidOptionalSourceMetadataBecomesUnknown()
    {
        auto album              = albumCandidate(40, u"Album"_s, {child(1, u"One"_s)});
        album.artist            = CandidateField<QString>::invalid();
        album.releaseDate       = CandidateField<QDate>::invalid();
        auto& sourceTrack       = album.tracks[0];
        sourceTrack.artist      = CandidateField<QString>::invalid();
        sourceTrack.trackNumber = CandidateField<qint64>::invalid();
        sourceTrack.durationMs  = CandidateField<qint64>::invalid();
        sourceTrack.releaseDate = CandidateField<QDate>::invalid();

        const auto result = admitAlbum(album);
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        postProcessAlbum(admitted);
        QVERIFY(admitted.album.metadata.artist.isEmpty());
        QVERIFY(!admitted.album.metadata.releaseDate.isValid());
        QVERIFY(admitted.album.tracks.first().artist.isEmpty());
        QCOMPARE(admitted.album.tracks.first().trackNumber, 1);
        QCOMPARE(admitted.album.tracks.first().durationMs, qint64{0});
        QVERIFY(!admitted.album.tracks.first().releaseDate.isValid());
    }

    void emptyAlbumFailsExplicitly()
    {
        const auto result = admitAlbum(albumCandidate());
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->code, ResolutionErrorCode::NoResolvableTracks);
        QCOMPARE(failure(result)->field, u"members"_s);
    }

    void albumFailureIsAtomicAndIdentifiesFirstBadChild()
    {
        auto broken       = child(2, u"Two"_s);
        broken.streamUrl  = CandidateField<QString>::missing();
        const auto result = admitAlbum(albumCandidate(40, u"Album"_s, {child(1, u"One"_s), broken}));
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->code, ResolutionErrorCode::RequiredFieldMissing);
        QCOMPARE(failure(result)->trackId, qint64{2});
        QCOMPARE(failure(result)->field, u"track.streamUrl"_s);
    }

    void relaxedAlbumAdmitsOneTrackOfSix()
    {
        auto album = albumCandidate(40, u"Release"_s, sixChildren());
        for(qsizetype i = 1; i < album.tracks.size(); ++i) {
            brokenStream(album.tracks[i]);
        }

        const auto result = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(result));
        const auto& admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        QCOMPARE(admitted.album.tracks.size(), qsizetype{1});
        QCOMPARE(admitted.album.tracks.first().id, qint64{1});
        QCOMPARE(admitted.album.metadata.trackTotal, 6);
        QVERIFY(!admitted.completeSiblingSet);
    }

    void relaxedAlbumFailsWhenNoTrackOfSixSurvives()
    {
        auto album = albumCandidate(40, u"Release"_s, sixChildren());
        for(TrackCandidate& childTrack : album.tracks) {
            brokenStream(childTrack);
        }

        const auto result = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->code, ResolutionErrorCode::NoResolvableTracks);
        QCOMPARE(failure(result)->field, u"album.members"_s);
        QCOMPARE(failure(result)->reason, u"no declared album member could be admitted"_s);
    }

    void relaxedSingleTrackAlbumAcceptsOneOfOneAndRejectsZeroOfOne()
    {
        auto album          = albumCandidate(40, u"Release"_s, {child(1, u"One"_s)});
        const auto accepted = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(accepted));
        QVERIFY(std::get<ResolutionSuccess<AlbumAdmission>>(accepted).value.completeSiblingSet);

        brokenStream(album.tracks[0]);
        const auto rejected = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(!isSuccess(rejected));
        QCOMPARE(failure(rejected)->code, ResolutionErrorCode::NoResolvableTracks);
        QCOMPARE(failure(rejected)->field, u"album.members"_s);
    }

    void relaxedAlbumDiscardsEachInvalidChildCategory()
    {
        auto album                  = albumCandidate(40, u"Release"_s, sixChildren());
        album.tracks[0].recordState = FieldState::Invalid;
        album.tracks[1].id          = CandidateField<qint64>::missing();
        album.tracks[2].title       = CandidateField<QString>::invalid();
        album.tracks[3].streamUrl   = CandidateField<QString>::missing();
        album.tracks[4].streamUrl   = CandidateField<QString>::invalid();

        const auto result = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(result));
        const auto& admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        QCOMPARE(admitted.album.tracks.size(), qsizetype{1});
        QCOMPARE(admitted.album.tracks.first().id, qint64{6});
        QCOMPARE(admitted.album.metadata.trackTotal, 6);
        QVERIFY(!admitted.completeSiblingSet);
    }

    void relaxedAlbumKeepsDeclaredOrderAndAlignedProvenance()
    {
        auto album                             = albumCandidate(40, u"Release"_s, sixChildren());
        album.tracks[2].trackNumber.provenance = FieldProvenance::Derived;
        brokenStream(album.tracks[4]);

        const auto result = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(result));
        const auto& admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        QStringList ids;
        for(const BandcampTrack& track : admitted.album.tracks) {
            ids.append(QString::number(track.id));
        }
        QCOMPARE(ids, (QStringList{u"1"_s, u"2"_s, u"3"_s, u"4"_s, u"6"_s}));
        QCOMPARE(admitted.trackProvenance.size(), admitted.album.tracks.size());
        // Index 2 of the declared set is the third admitted child, and its provenance stayed aligned.
        QCOMPARE(admitted.trackProvenance.at(2).trackNumber, FieldProvenance::Derived);
        QCOMPARE(admitted.trackProvenance.at(4).trackNumber, FieldProvenance::Explicit);
    }

    void relaxedAlbumTreatsDuplicateUsableIdsAsFatalEvenWhenDiscarded()
    {
        auto album = albumCandidate(40, u"Release"_s, sixChildren());
        brokenStream(album.tracks[1]);
        brokenStream(album.tracks[4]);
        album.tracks[4].id = explicitValue(qint64{2});

        const auto result = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->code, ResolutionErrorCode::RelationshipUnresolved);
        QCOMPARE(failure(result)->field, u"track.id"_s);
    }

    void strictAlbumKeepsFirstErrorPrecedenceAmongRelaxedCandidates()
    {
        auto album            = albumCandidate(40, u"Release"_s, sixChildren());
        album.tracks[0].title = CandidateField<QString>::missing();
        brokenStream(album.tracks[2]);

        const auto result = admitAlbum(album);
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->code, ResolutionErrorCode::RequiredFieldMissing);
        QCOMPARE(failure(result)->trackId, qint64{1});
        QCOMPARE(failure(result)->field, u"track.title"_s);
    }

    void emptyAlbumAndAllDiscardedAlbumReportDistinctErrors()
    {
        const auto empty = admitAlbum(albumCandidate());
        QVERIFY(!isSuccess(empty));
        QCOMPARE(failure(empty)->code, ResolutionErrorCode::NoResolvableTracks);
        QCOMPARE(failure(empty)->field, u"members"_s);
        QCOMPARE(failure(empty)->reason, u"album declares no tracks"_s);

        auto album = albumCandidate(40, u"Release"_s, sixChildren());
        for(TrackCandidate& childTrack : album.tracks) {
            brokenStream(childTrack);
        }
        const auto discarded = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(!isSuccess(discarded));
        QCOMPARE(failure(discarded)->field, u"album.members"_s);
        QCOMPARE(failure(discarded)->reason, u"no declared album member could be admitted"_s);
    }

    void relaxedAlbumDiscardsAreLoggedOncePerMember()
    {
        LogCapture capture(u"fy.bandcamp.tracks.debug=true"_s);
        auto album = albumCandidate(40, u"Release"_s, sixChildren());
        for(qsizetype i = 0; i < album.tracks.size(); ++i) {
            album.tracks[i].trackNumber = explicitValue(static_cast<qint64>(i + 1));
        }
        album.tracks[1].id = CandidateField<qint64>::missing();
        brokenStream(album.tracks[3]);

        const auto result = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(result));

        QStringList discarded;
        for(const auto& log : capturedLogs()) {
            if(log.message.contains(u" discarded "_s)) {
                discarded.append(log.message);
            }
        }
        // A discarded member correlates and reads exactly like an admitted one, with its declared number.
        QCOMPARE(discarded, (QStringList{
                                u"album=40 discarded index=1 num=2 field=track.id reason=\"required field is "
                                u"missing\""_s,
                                u"album=40 track=4 discarded num=4 field=track.streamUrl reason=\"required field is "
                                u"missing\""_s,
                            }));
    }

    void relaxedAlbumDiscardFallsBackToDeclaredPositionWhenIndexIsUnknown()
    {
        // Candidates that never came from a parsed row carry no declared index, so the discard record has to
        // identify the member by its position inside the declared set instead of logging -1.
        LogCapture capture(u"fy.bandcamp.tracks.debug=true"_s);
        auto first         = child(1, u"First"_s);
        auto second        = child(2, u"Second"_s);
        second.id          = CandidateField<qint64>::missing();
        second.trackNumber = explicitValue(qint64{2});
        QCOMPARE(first.declaredIndex, qsizetype{-1});

        const auto result
            = admitAlbum(albumCandidate(40, u"Release"_s, {first, second}), {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(result));

        QStringList discarded;
        for(const auto& log : capturedLogs()) {
            if(log.message.contains(u" discarded "_s)) {
                discarded.append(log.message);
            }
        }
        // Without an ID the declared position leads, so the member stays identifiable inside the declared set.
        QCOMPARE(discarded, (QStringList{u"album=40 discarded index=1 num=2 field=track.id reason=\"required field is "
                                         u"missing\""_s}));
    }

    void relaxedAlbumAndTrackPageDisagreeOnMissingChildTitle()
    {
        // The album page declares the selected child without a title, so relaxed album admission discards it...
        auto parentChild        = child(1, u"_"_s);
        parentChild.title       = CandidateField<QString>::missing();
        const auto albumOutcome = admitAlbum(albumCandidate(40, u"Parent"_s, {parentChild, child(2, u"Two"_s)}), {},
                                             BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(albumOutcome));
        const auto& albumAdmission = std::get<ResolutionSuccess<AlbumAdmission>>(albumOutcome).value;
        QCOMPARE(albumAdmission.album.tracks.size(), qsizetype{1});
        QCOMPARE(albumAdmission.album.tracks.first().id, qint64{2});

        // ...while the track page for that same child still admits it from the page title. Album imports never
        // fetch member track pages, so the two decisions legitimately disagree.
        auto page           = trackPage(1);
        page.track.title    = explicitValue(QStringLiteral("Track-page title"));
        const auto selected = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {parentChild, child(2, u"Two"_s)}));
        QVERIFY(isSuccess(selected));
        QCOMPARE(std::get<ResolutionSuccess<TrackAdmission>>(selected).value.result.track.title, u"Track-page title"_s);
    }

    void selectedTrackWithMalformedChildRecordFailsDespiteValidSiblings()
    {
        // Valid siblings never rescue an invalid selection: the selected child record itself is malformed.
        auto selectedChild        = child(1, u"Selected"_s);
        selectedChild.recordState = FieldState::Invalid;
        const auto result
            = admitAlbumTrack(trackPage(1), albumCandidate(40, u"Parent"_s, {selectedChild, child(2, u"Valid"_s)}));
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->code, ResolutionErrorCode::InvalidField);
        QCOMPARE(failure(result)->field, u"track.id"_s);
        QCOMPARE(failure(result)->trackId, qint64{1});
    }

    void selectedTrackIgnoresMalformedUnrelatedSibling()
    {
        auto unrelated        = child(2, u"Unavailable"_s);
        unrelated.recordState = FieldState::Invalid;
        unrelated.id          = CandidateField<qint64>::invalid();
        const auto result
            = admitAlbumTrack(trackPage(1), albumCandidate(40, u"Parent"_s, {unrelated, child(1, u"One"_s)}));
        QVERIFY(isSuccess(result));
        const auto& admitted = std::get<ResolutionSuccess<TrackAdmission>>(result).value;
        QVERIFY(admitted.result.album.has_value());
        QCOMPARE(admitted.result.album->trackTotal, 2);
        QCOMPARE(admitted.result.track.id, qint64{1});
        QVERIFY(!admitted.completeSiblingSet);
        QVERIFY(admitted.siblings.isEmpty());
    }

    void duplicateUnrelatedChildIdsDisableSiblingRules()
    {
        const auto result = admitAlbumTrack(
            trackPage(1),
            albumCandidate(40, u"Parent"_s,
                           {child(1, u"Selected"_s), child(2, u"Other one"_s), child(2, u"Other two"_s)}));
        QVERIFY(isSuccess(result));
        const auto& admitted = std::get<ResolutionSuccess<TrackAdmission>>(result).value;
        QCOMPARE(admitted.result.track.id, qint64{1});
        QVERIFY(!admitted.completeSiblingSet);
        QVERIFY(admitted.siblings.isEmpty());
    }

    void selectedTrackRetainsValidatedParentOnce()
    {
        const auto result = admitAlbumTrack(trackPage(1), albumCandidate(40, u"Parent"_s, {child(1, u"One"_s)}));
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<TrackAdmission>>(result).value;
        postProcessTrack(admitted);
        QVERIFY(admitted.result.album.has_value());
        QCOMPARE(admitted.result.album->id, qint64{40});
        QCOMPARE(admitted.result.album->title, u"Parent"_s);
        QCOMPARE(admitted.result.album->trackTotal, 1);
        QCOMPARE(admitted.result.track.sourceUrl, AlbumUrl.toString());
    }

    void explicitAlbumChildFactsPrecedeTrackPageValues()
    {
        auto page               = trackPage();
        page.track.releaseDate  = explicitValue(QDate(2024, 5, 1));
        auto parentChild        = child(1, u"Album child title"_s);
        parentChild.artist      = explicitValue(QStringLiteral("Child artist"));
        parentChild.trackNumber = explicitValue(qint64{4});
        parentChild.durationMs  = explicitValue(qint64{90000});
        const auto result       = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {parentChild}));
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<TrackAdmission>>(result).value;
        QCOMPARE(admitted.result.track.title, u"Album child title"_s);
        QCOMPARE(admitted.result.track.artist, u"Child artist"_s);
        QCOMPARE(admitted.result.track.trackNumber, 4);
        QCOMPARE(admitted.result.track.durationMs, qint64{90000});
        postProcessTrack(admitted);
        QCOMPARE(admitted.result.track.releaseDate, QDate(2024, 5, 1));
    }

    void missingChildFactsMayUseSelectedPage()
    {
        auto parentChild  = child(1, u"_"_s);
        parentChild.title = CandidateField<QString>::missing();
        auto page         = trackPage(1);
        page.track.title  = explicitValue(QStringLiteral("Track-page title"));
        const auto result = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {parentChild}));
        QVERIFY(isSuccess(result));
        QCOMPARE(std::get<ResolutionSuccess<TrackAdmission>>(result).value.result.track.title, u"Track-page title"_s);
    }

    void reconciliationPrecedesRequiredAndOptionalAdmission()
    {
        auto page               = trackPage();
        page.track.artist       = CandidateField<QString>::invalid();
        page.track.trackNumber  = CandidateField<qint64>::invalid();
        page.track.durationMs   = CandidateField<qint64>::invalid();
        auto parentChild        = child(1, u"_"_s);
        parentChild.title       = CandidateField<QString>::invalid();
        parentChild.artist      = explicitValue(QStringLiteral("Album child artist"));
        parentChild.trackNumber = explicitValue(qint64{4});
        parentChild.durationMs  = explicitValue(qint64{90000});

        const auto result = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {parentChild}));
        QVERIFY(isSuccess(result));
        const auto& track = std::get<ResolutionSuccess<TrackAdmission>>(result).value.result.track;
        QCOMPARE(track.title, u"Page title"_s);
        QCOMPARE(track.artist, u"Album child artist"_s);
        QCOMPARE(track.trackNumber, 4);
        QCOMPARE(track.durationMs, qint64{90000});
    }

    void assemblyLogsCrossPageAuthorityWithoutSignedStreams()
    {
        LogCapture capture(u"fy.bandcamp.resolve.debug=true\n"
                           "fy.trace.bandcamp.resolve.debug=true"_s);
        auto page                    = trackPage(1);
        auto parentChild             = child(1, u"Inferred child title"_s);
        parentChild.title.provenance = FieldProvenance::Derived;
        const auto result            = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {parentChild}));
        QVERIFY(isSuccess(result));
        QCOMPARE(std::get<ResolutionSuccess<TrackAdmission>>(result).value.result.track.title, u"Page title"_s);

        QCOMPARE(capturedLogs().size(), 4);
        QStringList messages;
        for(const auto& log : capturedLogs()) {
            messages.append(log.message);
        }
        QCOMPARE(
            messages,
            (QStringList{
                u"album=40 track=1 conflict field=track.artist chosen=\"Album artist\" ignored=\"Page artist\""_s,
                u"album=40 track=1 conflict field=track.trackNumber chosen=1 ignored=7"_s,
                u"album=40 track=1 conflict field=track.durationMs chosen=120000 ignored=150000"_s,
                u"album=40 track=1 conflict field=track.streamUrl chosen=https://cdn.example.com/parent-stream.mp3 ignored=https://cdn.example.com/page-stream.mp3"_s}));
    }

    void assemblyLogsExplicitConflictOnlyForDeclaredValues()
    {
        LogCapture capture(u"fy.bandcamp.resolve.debug=true"_s);
        const auto result
            = admitAlbumTrack(trackPage(1), albumCandidate(40, u"Parent"_s, {child(1, u"Album \"Child\""_s)}));
        QVERIFY(isSuccess(result));
        QCOMPARE(std::get<ResolutionSuccess<TrackAdmission>>(result).value.result.track.title, u"Album \"Child\""_s);

        bool sawConflict = false;
        for(const auto& log : capturedLogs()) {
            if(log.category == u"fy.bandcamp.resolve"_s && log.message.contains(u" conflict "_s)
               && log.message.contains(u"field=track.title"_s)) {
                sawConflict = true;
                QVERIFY(log.message.startsWith(u"album=40 track=1 conflict "_s));
                // Quotes are escaped exactly once; a double-escaped `\\\"` must never appear.
                QVERIFY(log.message.contains(u"chosen=\"Album \\\"Child\\\"\""_s));
                QVERIFY(!log.message.contains(u"\\\\\\\""_s));
                QVERIFY(log.message.contains(u"ignored=\"Page title\""_s));
            }
        }
        QVERIFY(sawConflict);
    }

    void childStreamCannotBeBypassedByTrackPage()
    {
        auto parentChild      = child(1, u"One"_s);
        parentChild.streamUrl = CandidateField<QString>::missing();
        auto page             = trackPage(1);
        page.track.streamUrl  = explicitValue(PageStream);
        const auto result     = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {parentChild}));
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->field, u"track.streamUrl"_s);
        QCOMPARE(failure(result)->trackId, qint64{1});

        parentChild.streamUrl = CandidateField<QString>::invalid();
        const auto invalid    = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {parentChild}));
        QVERIFY(!isSuccess(invalid));
        QCOMPARE(failure(invalid)->field, u"track.streamUrl"_s);
        QCOMPARE(failure(invalid)->code, ResolutionErrorCode::InvalidField);
    }

    void selectedChildMustMatchUniquelyAndParentIdentityMustAgree()
    {
        auto noMatch = admitAlbumTrack(trackPage(8), albumCandidate(40, u"Album"_s, {child(1, u"One"_s)}));
        QVERIFY(!isSuccess(noMatch));
        QCOMPARE(failure(noMatch)->field, u"parent.membership"_s);

        auto duplicate = admitAlbumTrack(
            trackPage(1), albumCandidate(40, u"Album"_s, {child(1, u"One"_s), child(1, u"Duplicate"_s)}));
        QVERIFY(!isSuccess(duplicate));
        QVERIFY(failure(duplicate)->reason.contains(u"not unique"_s));

        auto page           = trackPage(1);
        page.parent.albumId = explicitValue(qint64{41});
        auto mismatch       = admitAlbumTrack(page, albumCandidate(40, u"Album"_s, {child(1, u"One"_s)}));
        QVERIFY(!isSuccess(mismatch));
        QCOMPARE(failure(mismatch)->code, ResolutionErrorCode::RelationshipUnresolved);
        QCOMPARE(failure(mismatch)->field, u"parent.albumId"_s);
    }

    void parentEvidenceDoesNotGuessStandalone()
    {
        auto page               = trackPage();
        page.parent.declaration = ParentDeclaration::Unknown;
        QCOMPARE(std::get<RequiredAlbumParent>(classifyParentEvidence(page)).url, AlbumUrl);

        page.parent.albumUrl = CandidateField<QUrl>::missing();
        const auto missing   = classifyParentEvidence(page);
        QVERIFY(std::holds_alternative<ResolutionFailure>(missing));

        page.parent.declaration = ParentDeclaration::Invalid;
        const auto invalid      = classifyParentEvidence(page);
        QVERIFY(std::holds_alternative<ResolutionFailure>(invalid));

        page.parent.declaration = ParentDeclaration::AlbumBacked;
        page.parent.albumId     = explicitValue(qint64{40});
        const auto noLocation   = classifyParentEvidence(page);
        QVERIFY(std::holds_alternative<ResolutionFailure>(noLocation));
        QCOMPARE(std::get<ResolutionFailure>(noLocation).error.code, ResolutionErrorCode::ParentUnavailable);
    }

    void parentAdmissionErrorsRetainSelectedIdentity()
    {
        auto page           = trackPage(7);
        auto parent         = albumCandidate(41, u"Parent"_s, {child(7, u"Song"_s)});
        const auto mismatch = admitAlbumTrack(page, parent);
        QVERIFY(failure(mismatch));
        QCOMPARE(failure(mismatch)->trackId, qint64{7});

        parent.id               = explicitValue(qint64{40});
        parent.title            = CandidateField<QString>::missing();
        const auto missingTitle = admitAlbumTrack(page, parent);
        QVERIFY(failure(missingTitle));
        QCOMPARE(failure(missingTitle)->trackId, qint64{7});

        page.parent.albumUrl = CandidateField<QUrl>::invalid();
        const auto location  = classifyParentEvidence(page);
        QVERIFY(std::holds_alternative<ResolutionFailure>(location));
        QCOMPARE(std::get<ResolutionFailure>(location).error.trackId, qint64{7});

        page.parent.declaration = ParentDeclaration::NoParent;
        page.parent.albumId     = CandidateField<qint64>::missing();
        page.parent.albumUrl    = CandidateField<QUrl>::missing();
        page.sourceUrl          = CandidateField<QUrl>::missing();
        const auto standalone   = admitStandaloneTrack(page);
        QVERIFY(failure(standalone));
        QCOMPARE(failure(standalone)->trackId, qint64{7});
    }

    void explicitNoParentWithUsableLocationIsContradictory()
    {
        auto page               = trackPage();
        page.parent.declaration = ParentDeclaration::NoParent;
        page.parent.albumId     = CandidateField<qint64>::invalid();
        const auto result       = classifyParentEvidence(page);
        QVERIFY(std::holds_alternative<ResolutionFailure>(result));
        QCOMPARE(std::get<ResolutionFailure>(result).error.code, ResolutionErrorCode::RelationshipUnresolved);

        page.parent.albumUrl = CandidateField<QUrl>::invalid();
        QVERIFY(std::holds_alternative<StandaloneParentEvidence>(classifyParentEvidence(page)));

        page.parent.albumId      = explicitValue(qint64{40});
        const auto conflictingId = classifyParentEvidence(page);
        QVERIFY(std::holds_alternative<ResolutionFailure>(conflictingId));
        QCOMPARE(std::get<ResolutionFailure>(conflictingId).error.field, u"parent.albumId"_s);
    }

    void standaloneTrackHasNoFabricatedAlbumOrNumber()
    {
        auto page               = trackPage();
        page.sourceUrl          = explicitValue(OtherTrackUrl);
        page.track.trackNumber  = CandidateField<qint64>::missing();
        page.parent.declaration = ParentDeclaration::NoParent;
        page.parent.albumId     = CandidateField<qint64>::invalid();
        page.parent.albumUrl    = CandidateField<QUrl>::missing();
        const auto result       = admitStandaloneTrack(page);
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<TrackAdmission>>(result).value;
        postProcessTrack(admitted);
        QVERIFY(!admitted.result.album.has_value());
        QCOMPARE(admitted.result.track.sourceUrl, OtherTrackUrl.toString());
        QCOMPARE(admitted.result.track.trackNumber, 0);
    }

    void standaloneRejectsUnresolvedStream()
    {
        auto page               = trackPage();
        page.parent.declaration = ParentDeclaration::NoParent;
        page.parent.albumId     = CandidateField<qint64>::invalid();
        page.parent.albumUrl    = CandidateField<QUrl>::missing();
        page.track.streamUrl    = CandidateField<QString>::invalid();
        const auto result       = admitStandaloneTrack(page);
        QVERIFY(!isSuccess(result));
        QCOMPARE(failure(result)->field, u"track.streamUrl"_s);
        QCOMPARE(failure(result)->code, ResolutionErrorCode::InvalidField);
    }

    void albumAndTrackPassesRespectFullSiblingRequirements()
    {
        QList<BandcampTrack> siblings{trackValue(1, u"Artist - One"_s), trackValue(2, u"Artist - Two"_s)};
        BandcampAlbumMetadata album;
        album.id    = 4;
        album.title = u"Album"_s;
        AlbumMetadataProvenance albumProvenance;
        AlbumProcessorContext incomplete{siblings, false, {}, albumProvenance};
        AlbumArtistInferenceProcessor{}.process(album, incomplete);
        QVERIFY(album.artist.isEmpty());

        TrackMetadataProvenance trackProvenance;
        TrackProcessorContext trackContext{nullptr, siblings, false, 0, {}, {}, trackProvenance};
        auto track = siblings.first();
        TrackArtistInferenceProcessor{}.process(track, trackContext);
        QVERIFY(track.artist.isEmpty());
        QCOMPARE(TrackNumberRepairProcessor{}.process(track, trackContext), 0);
    }

    void isolatedProcessorsApplyOneRule()
    {
        QList<BandcampTrack> explicitSiblings{trackValue(1, u"One"_s, u"Artist"_s),
                                              trackValue(2, u"Two"_s, u"artist"_s)};
        BandcampAlbumMetadata album;
        AlbumMetadataProvenance albumProvenance;
        AlbumProcessorContext albumContext{explicitSiblings, true, {}, albumProvenance};
        QCOMPARE(AlbumArtistInferenceProcessor{}.process(album, albumContext), 1);
        QCOMPARE(album.artist, u"Artist"_s);
        QCOMPARE(albumProvenance.artist, FieldProvenance::Derived);

        QList<BandcampTrack> siblings{trackValue(1, u"Artist - One"_s), trackValue(2, u"Artist - Two"_s)};
        TrackMetadataProvenance provenance;
        TrackProcessorContext context{nullptr, siblings, true, 0, {}, {}, provenance};
        context.facts.inferredArtist = QStringLiteral("Artist");
        auto track                   = siblings.first();
        QCOMPARE(TrackArtistInferenceProcessor{}.process(track, context), 1);
        QCOMPARE(track.artist, u"Artist"_s);
        QCOMPARE(provenance.artist, FieldProvenance::Derived);
        QCOMPARE(TrackTitlePrefixProcessor{}.process(track, context), 1);
        QCOMPARE(track.title, u"One"_s);
    }

    void everyRuleMutatesOnlyItsOwnedField()
    {
        AlbumMetadataProvenance albumProvenance;
        QList<BandcampTrack> siblings;
        AlbumProcessorContext albumContext{siblings, false, {}, albumProvenance};
        BandcampAlbumMetadata album;
        album.title  = u"Artist - Release"_s;
        album.artist = u"Artist"_s;
        QCOMPARE(AlbumTitlePrefixProcessor{}.process(album, albumContext), 1);
        QCOMPARE(album.title, u"Release"_s);
        QCOMPARE(album.artist, u"Artist"_s);

        BandcampAlbumMetadata parent;
        parent.artist      = u"Album artist"_s;
        parent.releaseDate = QDate(2023, 4, 5);
        TrackMetadataProvenance provenance;
        TrackProcessorContext context{&parent, siblings, false, -1, {}, {}, provenance};
        auto track = trackValue(4, u"Song"_s);

        QCOMPARE(TrackArtistFallbackProcessor{}.process(track, context), 1);
        QCOMPARE(track.artist, u"Album artist"_s);
        QVERIFY(!track.releaseDate.isValid());
        QCOMPARE(provenance.artist, FieldProvenance::Inherited);

        QCOMPARE(TrackDateInheritanceProcessor{}.process(track, context), 1);
        QCOMPARE(track.releaseDate, QDate(2023, 4, 5));
    }

    void sharedArtistInferenceAndCleanupComposeInOrder()
    {
        auto first         = child(1, u"Artist - One"_s);
        auto second        = child(2, u"Artist - Two"_s);
        first.artist       = CandidateField<QString>::missing();
        second.artist      = CandidateField<QString>::missing();
        second.trackNumber = explicitValue(qint64{2});
        auto source        = albumCandidate(40, u"Album"_s, {first, second});
        source.artist      = CandidateField<QString>::missing();
        auto result        = admitAlbum(source);
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        postProcessAlbum(admitted);
        QVERIFY(admitted.album.metadata.artist.isEmpty());
        QCOMPARE(admitted.album.tracks.at(0).artist, u"Artist"_s);
        QCOMPARE(admitted.album.tracks.at(0).title, u"One"_s);
        QCOMPARE(admitted.album.tracks.at(1).title, u"Two"_s);
    }

    void trackArtistInferenceSupportsDifferentArtistsAcrossCompleteSet()
    {
        auto first    = child(1, u"Artist One - Song A"_s);
        auto second   = child(2, u"Artist Two - Song B"_s);
        first.artist  = CandidateField<QString>::missing();
        second.artist = CandidateField<QString>::missing();
        first.artist  = CandidateField<QString>::missing();
        second.artist = CandidateField<QString>::missing();
        auto result   = admitAlbum(albumCandidate(40, u"Various Artists"_s, {first, second}));
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        postProcessAlbum(admitted);
        QCOMPARE(admitted.album.tracks.at(0).artist, u"Artist One"_s);
        QCOMPARE(admitted.album.tracks.at(0).title, u"Song A"_s);
        QCOMPARE(admitted.album.tracks.at(1).artist, u"Artist Two"_s);
        QCOMPARE(admitted.album.tracks.at(1).title, u"Song B"_s);
    }

    void trackArtistInferenceRequiresAllShapedAndNoExplicitArtists()
    {
        auto first            = child(1, u"Artist One - Song A"_s);
        auto second           = child(2, u"Artist Two - Song B"_s);
        first.artist          = CandidateField<QString>::missing();
        second.artist         = CandidateField<QString>::missing();
        second.title          = explicitValue(QStringLiteral("Unshaped title"));
        auto unshapedSource   = albumCandidate(40, u"Album"_s, {first, second});
        unshapedSource.artist = CandidateField<QString>::missing();
        auto unshaped         = admitAlbum(unshapedSource);
        QVERIFY(isSuccess(unshaped));
        auto unshapedAdmission = std::get<ResolutionSuccess<AlbumAdmission>>(unshaped).value;
        postProcessAlbum(unshapedAdmission);
        QVERIFY(unshapedAdmission.album.tracks.at(0).artist.isEmpty());

        second.title          = explicitValue(QStringLiteral("Artist Two - Song B"));
        second.artist         = explicitValue(QStringLiteral("Owned artist"));
        auto explicitSource   = albumCandidate(40, u"Album"_s, {first, second});
        explicitSource.artist = CandidateField<QString>::missing();
        auto explicitArtist   = admitAlbum(explicitSource);
        QVERIFY(isSuccess(explicitArtist));
        auto explicitAdmission = std::get<ResolutionSuccess<AlbumAdmission>>(explicitArtist).value;
        postProcessAlbum(explicitAdmission);
        QVERIFY(explicitAdmission.album.tracks.at(0).artist.isEmpty());
        QCOMPARE(explicitAdmission.album.tracks.at(1).artist, u"Owned artist"_s);
    }

    void trackArtistMatchingParentIsInheritedNotInferred()
    {
        LogCapture capture(u"fy.bandcamp.tracks.debug=true"_s);
        auto first    = child(1, u"Album artist - One"_s);
        auto second   = child(2, u"Album artist - Two"_s);
        first.artist  = CandidateField<QString>::missing();
        second.artist = CandidateField<QString>::missing();
        auto result   = admitAlbum(albumCandidate(40, u"Album"_s, {first, second}));
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        postProcessAlbum(admitted);

        QCOMPARE(admitted.album.tracks.at(0).artist, u"Album artist"_s);
        QCOMPARE(admitted.album.tracks.at(0).title, u"One"_s);
        QCOMPARE(admitted.album.tracks.at(1).artist, u"Album artist"_s);
        QCOMPARE(admitted.album.tracks.at(1).title, u"Two"_s);
        QCOMPARE(admitted.trackProvenance.at(0).artist, FieldProvenance::Inherited);
        QCOMPARE(admitted.trackProvenance.at(1).artist, FieldProvenance::Inherited);

        QStringList trackMessages;
        for(const auto& log : capturedLogs()) {
            if(log.category == u"fy.bandcamp.tracks"_s) {
                trackMessages.append(log.message);
            }
        }
        QCOMPARE(trackMessages,
                 (QStringList{
                     u"album=40 track=1 mutated processor=track-title-prefix old=\"Album artist - One\" new=One"_s,
                     u"album=40 track=2 mutated processor=track-title-prefix old=\"Album artist - Two\" new=Two"_s,
                 }));
    }

    void maximumAlbumMembershipUsesPreparedSiblingFacts()
    {
        QList<TrackCandidate> children;
        children.reserve(MaxDeclaredTracks);
        for(qint64 id = 1; id <= MaxDeclaredTracks; ++id) {
            auto track        = child(id, QStringLiteral("Artist %1 - Song %1").arg(id));
            track.artist      = CandidateField<QString>::missing();
            track.trackNumber = CandidateField<qint64>::missing();
            children.append(std::move(track));
        }

        auto outcome = admitAlbum(albumCandidate(40, u"Large release"_s, std::move(children)));
        QVERIFY(isSuccess(outcome));
        auto admission = std::get<ResolutionSuccess<AlbumAdmission>>(outcome).value;
        QElapsedTimer timer;
        timer.start();
        postProcessAlbum(admission);
        QVERIFY2(timer.elapsed() < 10000, "10,000-member processing exceeded the generous regression bound");
        QCOMPARE(admission.album.tracks.size(), MaxDeclaredTracks);
        QCOMPARE(admission.album.tracks.first().artist, u"Artist 1"_s);
        QCOMPARE(admission.album.tracks.first().trackNumber, 1);
        QCOMPARE(admission.album.tracks.last().artist, u"Artist 10000"_s);
        QCOMPARE(admission.album.tracks.last().trackNumber, 10000);
    }

    void maximumNumberRepairHandlesRepeatedExplicitNumbers()
    {
        QList<TrackCandidate> children;
        children.reserve(MaxDeclaredTracks);
        for(qint64 id = 1; id <= MaxDeclaredTracks; ++id) {
            auto track        = child(id, u"Song"_s);
            track.trackNumber = id % 2 == 1 ? explicitValue(qint64{1}) : CandidateField<qint64>::missing();
            children.append(std::move(track));
        }
        auto outcome = admitAlbum(albumCandidate(40, u"Large release"_s, std::move(children)));
        QVERIFY(isSuccess(outcome));
        auto admission = std::get<ResolutionSuccess<AlbumAdmission>>(outcome).value;
        QElapsedTimer timer;
        timer.start();
        postProcessAlbum(admission);
        QVERIFY2(timer.elapsed() < 10000, "Repeated explicit numbers caused excessive repair work");
        for(qsizetype i = 0; i < admission.album.tracks.size(); ++i) {
            QCOMPARE(admission.album.tracks.at(i).trackNumber, i % 2 == 0 ? 1 : static_cast<int>(i / 2 + 2));
        }
    }

    void incompleteSiblingSetLeavesMissingNumbersUnrepaired()
    {
        auto album = albumCandidate(40, u"Release"_s, sixChildren());
        for(qsizetype i = 0; i < album.tracks.size(); ++i) {
            album.tracks[i].trackNumber = explicitValue(qint64{static_cast<int>(i) + 1});
        }
        album.tracks[1].trackNumber = CandidateField<qint64>::missing();
        album.tracks[3].trackNumber = CandidateField<qint64>::missing();
        brokenStream(album.tracks[5]);

        const auto outcome = admitAlbum(album, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(isSuccess(outcome));
        auto admission = std::get<ResolutionSuccess<AlbumAdmission>>(outcome).value;
        postProcessAlbum(admission);

        QCOMPARE(admission.album.tracks.size(), qsizetype{5});
        QCOMPARE(admission.album.metadata.trackTotal, 6);
        // Declared numbers are preserved and the two gaps are left alone instead of being renumbered.
        QList<int> numbers;
        for(const BandcampTrack& track : admission.album.tracks) {
            numbers.append(track.trackNumber);
        }
        QCOMPARE(numbers, (QList<int>{1, 0, 3, 0, 5}));
        QVERIFY(!admission.completeSiblingSet);
    }

    void trackDateStaysOwnedWhenParentDiffers()
    {
        auto page              = trackPage();
        page.track.releaseDate = explicitValue(QDate(2024, 2, 3));
        auto album             = albumCandidate(40, u"Parent"_s, {child(1, u"One"_s)});
        album.releaseDate      = explicitValue(QDate(2019, 1, 1));
        auto result            = admitAlbumTrack(page, album);
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<TrackAdmission>>(result).value;
        postProcessTrack(admitted);
        QCOMPARE(admitted.result.track.releaseDate, QDate(2024, 2, 3));
    }

    void missingTrackDateInheritsFromParent()
    {
        auto page              = trackPage();
        page.track.releaseDate = CandidateField<QDate>::missing();
        auto result            = admitAlbumTrack(page, albumCandidate(40, u"Parent"_s, {child(1, u"One"_s)}));
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<TrackAdmission>>(result).value;
        postProcessTrack(admitted);
        QCOMPARE(admitted.result.track.releaseDate, QDate(2020, 1, 1));
        QCOMPARE(admitted.trackProvenance.releaseDate, FieldProvenance::Inherited);
    }

    void trackNumberRepairReservesEveryExplicitNumber()
    {
        QList<BandcampTrack> siblings{trackValue(1, u"One"_s, {}, 1), trackValue(2, u"Missing"_s),
                                      trackValue(3, u"Two"_s, {}, 2)};
        TrackMetadataProvenance provenance;
        TrackProcessorContext context{nullptr, siblings, true, 1, {}, {}, provenance};
        context.facts.repairedTrackNumber = 3;
        auto missing                      = siblings.at(1);
        QCOMPARE(TrackNumberRepairProcessor{}.process(missing, context), 1);
        QCOMPARE(missing.trackNumber, 3);
        QCOMPARE(provenance.trackNumber, FieldProvenance::Derived);
        QCOMPARE(siblings.at(2).trackNumber, 2);
    }

    void trackNumberRepairFillsUnreservedGap()
    {
        QList<BandcampTrack> siblings{trackValue(1, u"One"_s, {}, 1), trackValue(2, u"Two"_s, {}, 2),
                                      trackValue(3, u"Missing"_s), trackValue(4, u"Four"_s, {}, 4)};
        TrackMetadataProvenance provenance;
        TrackProcessorContext context{nullptr, siblings, true, 2, {}, {}, provenance};
        context.facts.repairedTrackNumber = 3;
        auto missing                      = siblings.at(2);
        QCOMPARE(TrackNumberRepairProcessor{}.process(missing, context), 1);
        QCOMPARE(missing.trackNumber, 3);
    }

    void trackNumberRepairPreservesRepeatedExplicitNumbers()
    {
        QList<BandcampTrack> siblings{trackValue(1, u"One"_s, {}, 2), trackValue(2, u"Two"_s, {}, 2),
                                      trackValue(3, u"Missing"_s)};
        TrackMetadataProvenance provenance;
        TrackProcessorContext context{nullptr, siblings, true, 1, {}, {}, provenance};
        auto repeated = siblings.at(1);
        QCOMPARE(TrackNumberRepairProcessor{}.process(repeated, context), 0);
        QCOMPARE(repeated.trackNumber, 2);

        context.siblingIndex              = 2;
        context.facts.repairedTrackNumber = 3;
        auto missing                      = siblings.at(2);
        QCOMPARE(TrackNumberRepairProcessor{}.process(missing, context), 1);
        QCOMPARE(missing.trackNumber, 3);
    }

    void composedNumberRepairReservesAllExplicitNumbers()
    {
        auto first          = child(1, u"One"_s);
        first.trackNumber   = explicitValue(qint64{1});
        auto missing        = child(2, u"Missing"_s);
        missing.trackNumber = CandidateField<qint64>::missing();
        auto later          = child(3, u"Later explicit"_s);
        later.trackNumber   = explicitValue(qint64{2});
        auto result         = admitAlbum(albumCandidate(40, u"Album"_s, {first, missing, later}));
        QVERIFY(isSuccess(result));
        auto admitted = std::get<ResolutionSuccess<AlbumAdmission>>(result).value;
        postProcessAlbum(admitted);
        QCOMPARE(admitted.album.tracks.at(0).trackNumber, 1);
        QCOMPARE(admitted.album.tracks.at(1).trackNumber, 3);
        QCOMPARE(admitted.album.tracks.at(2).trackNumber, 2);
    }

    void processorsEmitOldNewProvenanceAndNoNoopEvents()
    {
        LogCapture capture(u"fy.bandcamp.tracks.debug=true"_s);
        TrackAdmission admission;
        admission.result.track = trackValue(77, u"Artist - Song"_s, u"Artist"_s);
        admission.correlation  = {.albumId = 5, .trackId = 77};
        postProcessTrack(admission);
        QCOMPARE(admission.result.track.title, u"Song"_s);
        bool sawMutation = false;
        for(const auto& log : capturedLogs()) {
            if(log.category != u"fy.bandcamp.tracks"_s || !log.message.contains(u"mutated"_s)) {
                continue;
            }
            sawMutation = true;
            QVERIFY(log.message.startsWith(u"album=5 track=77 mutated"_s));
            QVERIFY(log.message.contains(u"processor=track-title-prefix"_s));
            QVERIFY(log.message.contains(u"old=\"Artist - Song\""_s));
            QVERIFY(log.message.contains(u"new=Song"_s));
        }
        QVERIFY(sawMutation);

        capturedLogs().clear();
        TrackAdmission noop;
        noop.result.track = trackValue(78, u"Song"_s, u"Artist"_s);
        noop.correlation  = {.albumId = 5, .trackId = 78};
        postProcessTrack(noop);
        for(const auto& log : capturedLogs()) {
            QVERIFY(!log.message.contains(u"mutated"_s));
        }
    }

    void parserCandidatesFeedAdmissionWithoutLegacyProjection()
    {
        const auto parsed = parseReleasePage(albumPage(R"({"type":"album","id":40,"title":"Album","artist":"Artist"})",
                                                       {streamEntry(R"("id":1,"title":"Song","track_num":1)")}),
                                             AlbumUrl);
        const auto* success = std::get_if<ResolutionSuccess<ReleaseCandidate>>(&parsed);
        QVERIFY(success);
        const auto* album = std::get_if<AlbumCandidate>(&success->value);
        QVERIFY(album);
        const auto admitted = admitAlbum(*album);
        QVERIFY(isSuccess(admitted));
        const auto& result = std::get<ResolutionSuccess<AlbumAdmission>>(admitted).value;
        QCOMPARE(result.album.tracks.first().streamUrl, QStringLiteral("https://cdn.example.com/track.mp3"));
    }

    void parserNullOptionalValuesRemainUnknownAfterResolution()
    {
        verifyParserNullOptionals();
    }
};

int runPostProcessorTests(int argc, char** argv)
{
    AdmissionAndProcessorTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "bandcamppostprocessortests.moc"
